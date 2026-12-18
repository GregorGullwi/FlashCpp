#include "Parser.h"
#include "AggregateInitialization.h"
#include "ConstExprEvaluator.h"
#include "NameMangling.h"
#include "OverloadResolution.h"
#include "StringLiteralTokenUtils.h"
#include "TypeTraitEvaluator.h"
#include "CanonicalShapeTelemetry.h"

// Tokens that can ONLY follow an expression after Type(args), never a declaration.
// Used by the Type(args) disambiguation in parse_statement_or_declaration() for both
// known struct/enum/typedef types and template type parameters.
//
// Per C++20 [stmt.ambig] / [dcl.ambig.res]:
//   '.' '->'          → member access, unambiguously expression
//   '++' '--'         → postfix operators, unambiguously expression
//   binary/ternary/compound-assignment operators → unambiguously expression
//
// EXCLUDED (valid in declarations, so ambiguous → declaration per the standard):
//   '[' → _Tp(x)[N] is a declaration (array declarator)
//   '(' → _Tp(x)(args) is a declaration (function declarator)
//   '=' → _Tp(x) = expr is a declaration (parenthesized declarator with copy-init)
static const std::unordered_set<std::string_view> kExpressionOnlyAfterParen = {
	".", "->",
	"?", "++", "--",
	"+", "-", "*", "/", "%",
	"&", "|", "^",
	"<<", ">>", "&&", "||",
	"==", "!=",
	"<", ">", "<=", ">=", "<=>",
	"+=", "-=", "*=", "/=",
	"%=", "&=", "|=", "^=",
	"<<=", ">>="};

// Tokens that can ONLY continue an expression after a leading identifier in a
// statement. If one of these follows immediately, the statement cannot be a
// declaration that starts with a type-name.
// In particular, Type{...} is a value construction, not a declaration.
//
// Excluded on purpose:
//   '(' '[' '<' '*' '&' '&&' identifiers/keywords
// because those can still begin declarations or remain genuinely ambiguous.
// In particular, '*' is intentionally omitted even though `a * b` is a valid
// expression, because `T *p;` is a common declaration form and [stmt.ambig]
// prefers the declaration path unless the following token rules it out.
static const std::unordered_set<std::string_view> kExpressionOnlyAfterLeadingIdentifier = {
	";", ",", "{",
	".", "->",
	"?", "++", "--",
	"+", "-", "/", "%",
	"|", "^",
	"<<", ">>", "||",
	"==", "!=",
	">", "<=", ">=", "<=>",
	"=", "+=", "-=", "*=", "/=",
	"%=", "&=", "|=", "^=",
	"<<=", ">>="};

static bool isClassOrAliasTemplate(StringHandle name) {
	return gTemplateRegistry.isClassTemplate(name) ||
		   gTemplateRegistry.lookup_alias_template(name).has_value();
}

ParseResult Parser::parse_block() {
#if WITH_PARSER_RUNTIME_STATS
	FLASHCPP_PARSER_RUNTIME_PHASE(Block);
#endif
	if (!consume("{"_tok)) {
		return ParseResult::error("Expected '{' for block", current_token_);
	}

	// Enter a new scope for this block (C++ standard: each block creates a scope)
	FlashCpp::SymbolTableScope block_scope(ScopeType::Block);

	FLASH_LOG_FORMAT(Parser, Debug, "parse_block: Entered block. peek={}",
					 std::string(peek_info().value()));

	auto [block_node, block_ref] = create_node_ref(BlockNode());

	while (!consume("}"_tok)) {
		// Parse statements or declarations
		FLASH_LOG_FORMAT(Parser, Debug, "parse_block: About to parse_statement_or_declaration. peek={}",
						 std::string(peek_info().value()));
		ParseResult parse_result = parse_statement_or_declaration();
		FLASH_LOG_FORMAT(Parser, Debug, "parse_block: parse_statement_or_declaration returned. is_error={}, peek={}",
						 parse_result.is_error(),
						 std::string(peek_info().value()));
		if (parse_result.is_error())
			return parse_result;

		if (auto node = parse_result.node()) {
			block_ref.add_statement_node(*node); // Unwrap optional before passing
		}

		// Add any pending variable declarations from struct definitions
		for (auto& var_node : pending_struct_variables_) {
			block_ref.add_statement_node(var_node);
		}
		pending_struct_variables_.clear();

		consume(";"_tok);
	}

	return ParseResult::success(block_node);
}

// Disambiguate elaborated type specifier variable declarations from struct/class/union definitions.
// Called when peek() is 'struct', 'class', or 'union'.
// Returns true if the pattern looks like a variable declaration using an elaborated type specifier:
//   struct Foo f = { 1, 2 };    → true (variable declaration)
//   struct Foo *ptr;             → true (variable declaration)
//   struct Foo &ref = obj;       → true (variable declaration)
//   struct ::Foo f;              → true (variable declaration with global scope)
//   struct Foo { ... };          → false (struct definition)
//   struct Foo;                  → false (forward declaration)
//   struct Foo : Base { ... };   → false (struct definition with base)
//   struct { ... };              → false (anonymous struct)
//   struct Foo f(args);          → true (variable with direct-init)
//   struct Foo final { ... };    → false (struct definition with final)
bool Parser::looks_like_elaborated_type_variable_declaration() {
	SaveHandle saved = save_token_position();
	ScopeGuard restore_guard([&]() { restore_token_position(saved); });

	// Skip struct/class/union keyword
	advance();

	// Skip any C++11 attributes [[...]] or GCC __attribute__((...)) or __declspec(...)
	// that can appear between keyword and name.
	// Note: skip_cpp_attributes() internally calls skip_gcc_attributes().
	skip_cpp_attributes();
	parse_declspec_attributes();

	// Skip leading :: for globally qualified types (e.g., struct ::timespec ts;)
	if (peek() == "::"_tok) {
		advance();
	}

	// Must have an identifier (the type name)
	if (!peek().is_identifier()) {
		return false; // anonymous struct: struct { ... }
	}
	advance(); // consume the type name

	// Skip template arguments and scope resolution: struct ns::Foo<T>::Bar
	for (;;) {
		if (peek() == "<"_tok) {
			skip_template_arguments();
		} else if (peek() == "::"_tok) {
			advance(); // consume ::
			if (peek().is_identifier()) {
				advance(); // consume the next name component
			} else {
				break;
			}
		} else {
			break;
		}
	}

	// Skip any attributes that can appear after the type name but before the
	// definition body or variable name (e.g., struct Foo [[gnu::aligned(16)]] f;)
	skip_cpp_attributes();
	parse_declspec_attributes();

	// Now check what follows struct Name [<...>] [::Name]* [attributes]*
	// If it's one of the tokens that indicate a struct definition/forward declaration, return false.
	// Otherwise, it's an elaborated type specifier used in a variable declaration.
	auto next = peek();
	if (next == "{"_tok || next == ";"_tok || next == ":"_tok || next == "final"_tok) {
		return false; // struct definition, forward declaration, base class list, or final specifier
	}
	if (next.is_eof()) {
		return false;
	}

	// Anything else (identifier, *, &, &&, const, volatile, etc.) means this is
	// an elaborated type specifier used in a variable/parameter declaration
	return true;
}

ParseResult Parser::parse_statement_or_declaration() {
#if WITH_PARSER_RUNTIME_STATS
	FLASHCPP_PARSER_RUNTIME_PHASE(StatementOrDeclaration);
#endif
	// Clear any leaked pending template arguments from previous expression parsing.
	// This prevents template args from one expression leaking into unrelated function calls.
	pending_explicit_template_args_.reset();

	// Define a function pointer type for parsing functions
	using ParsingFunction = ParseResult (Parser::*)();

	if (peek().is_eof()) {
		return ParseResult::error("Expected a statement or declaration",
								  current_token_);
	}

	auto canStartQualifiedNamePart = [&](const Token& token) -> bool {
		return token.type() == Token::Type::Identifier || token.type() == Token::Type::Keyword;
	};

	auto canStartDeclarator = [&](const Token& token) -> bool {
		return token.type() == Token::Type::Identifier || token.type() == Token::Type::Keyword ||
			   token.value() == "*"sv || token.value() == "&"sv || token.value() == "&&"sv;
	};

	auto lookupDeclarationStartTypeInfo = [&](StringHandle type_name_handle) -> const TypeInfo* {
		const TypeInfo* type_info_ctx = lookupTypeInCurrentContext(type_name_handle);
		if (type_info_ctx) {
			return type_info_ctx;
		}

		std::string_view type_name = StringTable::getStringView(type_name_handle);
		if (type_name.find("::") != std::string_view::npos) {
			return nullptr;
		}

		auto tryScopeIncludingInherited = [&](StringHandle struct_name_handle) -> const TypeInfo* {
			if (!struct_name_handle.isValid()) {
				return nullptr;
			}
			return lookup_inherited_type_alias(struct_name_handle, type_name_handle);
		};

		for (auto it = member_function_context_stack_.rbegin(); it != member_function_context_stack_.rend(); ++it) {
			if (const TypeInfo* found = tryScopeIncludingInherited(it->struct_name)) {
				return found;
			}
		}
		for (auto it = struct_parsing_context_stack_.rbegin(); it != struct_parsing_context_stack_.rend(); ++it) {
			if (it->struct_name.empty()) {
				continue;
			}
			StringHandle struct_name_handle = StringTable::getOrInternStringHandle(it->struct_name);
			if (const TypeInfo* found = tryScopeIncludingInherited(struct_name_handle)) {
				return found;
			}
		}

		return nullptr;
	};

	auto looksLikeQualifiedTemplateDeclaration = [&]() -> bool {
		[[maybe_unused]] SpeculativeParseRegion speculative_region;
		SaveHandle saved_pos = save_token_position();
		ScopeGuard restore_guard([&]() { restore_token_position(saved_pos); });

		if (peek() == "::"_tok) {
			if (!canStartQualifiedNamePart(peek_info(1))) {
				return false;
			}
			advance(); // consume leading global-scope qualifier
		}

		if (!canStartQualifiedNamePart(peek_info())) {
			return false;
		}

		advance(); // consume first identifier
		while (peek() == "::"_tok && canStartQualifiedNamePart(peek_info(1))) {
			advance(); // consume '::'
			advance(); // consume qualified name part
		}

		if (peek() != "<"_tok) {
			return false;
		}
		skip_template_arguments();

		while (peek() == "::"_tok && canStartQualifiedNamePart(peek_info(1))) {
			advance(); // consume '::'
			advance(); // consume nested type/member name
			if (peek() == "<"_tok) {
				skip_template_arguments();
			}
			if (peek() == "("_tok) {
				return false;
			}
		}

		return canStartDeclarator(peek_info());
	};

	// Positioned after a known type-name and its template arguments. Braced
	// construction cannot be a declarator; parentheses still prefer declarations
	// unless their continuation rules that out ([stmt.ambig]).
	auto typeConstructionContinuesExpression = [&]() -> bool {
		[[maybe_unused]] SpeculativeParseRegion speculative_region;
		if (peek() == "{"_tok) {
			return true;
		}
		if (peek() != "("_tok && peek() != "::"_tok) {
			return false;
		}
		SaveHandle saved_pos = save_token_position();
		ScopeGuard restore_guard([&]() { restore_token_position(saved_pos); });
		while (peek() == "::"_tok) {
			advance();
			if (peek() == "template"_tok) {
				advance();
			}
			if (!canStartQualifiedNamePart(peek_info())) {
				return false;
			}
			advance();
			if (peek() == "<"_tok) {
				skip_template_arguments();
			}
		}
		if (peek() == "{"_tok) {
			return true;
		}
		if (peek() != "("_tok) {
			return false;
		}
		skip_balanced_parens();
		return !peek().is_eof() && kExpressionOnlyAfterParen.count(peek_info().value());
	};

	auto looksLikeIdentifierDeclarationStart = [&]() -> bool {
		[[maybe_unused]] SpeculativeParseRegion speculative_region;
		if (!peek().is_identifier()) {
			return false;
		}

		const Token& identifier_token = peek_info();

		SaveHandle saved_pos = save_token_position();
		advance(); // consume the identifier
		if (!peek().is_eof() && kExpressionOnlyAfterLeadingIdentifier.count(peek_info().value())) {
			restore_token_position(saved_pos);
			return false;
		}
		restore_token_position(saved_pos);

		std::string_view base_type_name = identifier_token.value();
		saved_pos = save_token_position();
		advance(); // consume first identifier
		std::string_view qualified_type_name =
			consume_qualified_name_suffix(base_type_name);
		restore_token_position(saved_pos);

		auto type_name_handle = StringTable::getOrInternStringHandle(qualified_type_name);
		auto type_info_ctx = lookupDeclarationStartTypeInfo(type_name_handle);
		if (type_info_ctx) {
			bool is_typedef = type_info_ctx->isTypeAlias() ||
							  (type_info_ctx->fallback_size_bits_ > 0 && !type_info_ctx->isStruct() && !type_info_ctx->isEnum());
			if (type_info_ctx->isStruct() || type_info_ctx->isEnum() || is_typedef) {
				SaveHandle check_pos = save_token_position();
				advance(); // consume type name

				while (peek() == "::"_tok) {
					advance(); // consume '::'
					if (peek().is_identifier()) {
						advance(); // consume next identifier
					} else if (peek() == "operator"_tok) {
						restore_token_position(check_pos);
						return false;
					} else {
						break;
					}
				}

				if (peek() == "<"_tok) {
					int angle_depth = 1;
					advance(); // consume '<'
					while (angle_depth > 0 && !peek().is_eof()) {
						if (peek() == "<"_tok) {
							advance();
							angle_depth++;
						} else if (peek() == ">"_tok) {
							advance();
							angle_depth--;
						} else if (peek() == ">>"_tok) {
							split_right_shift_token();
							advance();
							angle_depth--;
						} else {
							advance();
						}
					}
				}

				if (peek() == "::"_tok) {
					SaveHandle scope_check = save_token_position();
					advance(); // consume '::'
					if (peek() == "operator"_tok) {
						restore_token_position(scope_check);
						restore_token_position(check_pos);
						return false;
					}
					if (peek().is_identifier()) {
						advance(); // consume member name
						skip_qualified_name_parts();
						if (peek() == "("_tok) {
							restore_token_position(scope_check);
							restore_token_position(check_pos);
							return false;
						}
					}
					restore_token_position(scope_check);
				}

				if (typeConstructionContinuesExpression()) {
					restore_token_position(check_pos);
					return false;
				}
				restore_token_position(check_pos);
				return true;
			}
		}

		if (isClassOrAliasTemplate(type_name_handle)) {
			advance(); // consume the first identifier
			skip_qualified_name_parts();
			if (!peek().is_eof()) {
				if (peek() == "("_tok) {
					restore_token_position(saved_pos);
					return false;
				}
				if (peek() == "<"_tok) {
					SaveHandle template_check = save_token_position();
					skip_template_arguments();
					if (typeConstructionContinuesExpression()) {
						restore_token_position(saved_pos);
						return false;
					}
					if (peek() == "("_tok) {
						auto tmpl_opt = gTemplateRegistry.lookupTemplate(type_name_handle);
						if (tmpl_opt && is_function_or_template_function(*tmpl_opt)) {
							restore_token_position(template_check);
							restore_token_position(saved_pos);
							return false;
						}
					}
					if (peek() == "::"_tok) {
						advance(); // consume '::'
						if (peek().is_identifier()) {
							advance(); // consume member name
							skip_qualified_name_parts();
							if (peek() == "("_tok) {
								restore_token_position(template_check);
								restore_token_position(saved_pos);
								return false;
							}
						}
					}
					restore_token_position(template_check);
				}
			}
			restore_token_position(saved_pos);
			return true;
		}

		if (hasActiveTemplateParameters()) {
			for (const auto& param_name : currentTemplateParamNames()) {
				if (param_name == type_name_handle) {
					if (peek(1) == "("_tok) {
						SaveHandle tparam_check = save_token_position();
						advance(); // consume type name
						skip_balanced_parens();
						if (!peek().is_eof() && kExpressionOnlyAfterParen.count(peek_info().value())) {
							restore_token_position(tparam_check);
							return false;
						}
						restore_token_position(tparam_check);
					}
					return true;
				}
			}
		}

		{
			auto check_struct_type_alias = [&](auto* struct_node) -> bool {
				if (!struct_node)
					return false;
				for (const auto& alias : struct_node->type_aliases()) {
					if (alias.alias_name == type_name_handle) {
						return true;
					}
				}
				return false;
			};

			bool found_as_member_type_alias = false;
			for (auto it = member_function_context_stack_.rbegin(); it != member_function_context_stack_.rend(); ++it) {
				if (check_struct_type_alias(it->struct_node)) {
					found_as_member_type_alias = true;
					break;
				}
			}
			if (!found_as_member_type_alias) {
				for (auto it = struct_parsing_context_stack_.rbegin(); it != struct_parsing_context_stack_.rend(); ++it) {
					if (check_struct_type_alias(it->struct_node)) {
						found_as_member_type_alias = true;
						break;
					}
				}
			}
			if (found_as_member_type_alias) {
				SaveHandle alias_check = save_token_position();
				advance(); // consume the type alias name
				if (peek() == "::"_tok) {
					advance(); // consume '::'
					if (peek() == "operator"_tok) {
						restore_token_position(alias_check);
						return false;
					}
				}
				restore_token_position(alias_check);
				return true;
			}
		}

		if (looksLikeQualifiedTemplateDeclaration()) {
			return true;
		}

		return false;
	};

	auto preservedAttributedDeclarationHandler = [&]() -> std::optional<ParsingFunction> {
		if (peek().is_keyword()) {
			static const std::unordered_set<std::string_view> declaration_or_function_keywords = {
				"struct", "class", "union",
				"static", "extern", "register", "mutable",
				"constexpr", "constinit", "consteval",
				"int", "float", "double", "char", "wchar_t",
				"char8_t", "char16_t", "char32_t", "bool", "void",
				"short", "long", "signed", "unsigned",
				"const", "volatile", "alignas", "auto", "decltype",
				"typename",
				"__int8", "__int16", "__int32", "__int64"
			};
			if (declaration_or_function_keywords.count(peek_info().value())) {
				return &Parser::parse_declaration_or_function_definition;
			}
			return std::nullopt;
		}

		if (looksLikeIdentifierDeclarationStart()) {
			return &Parser::parse_variable_declaration;
		}

		return std::nullopt;
	};

	bool has_statement_attribute_prefix =
		(peek() == "["_tok && peek(1) == "["_tok) ||
		peek() == "__declspec"_tok ||
		peek_info().value() == "__attribute__";
	if (has_statement_attribute_prefix) {
		SaveHandle saved = save_token_position();
		parse_attributes();
		if (peek().is_eof()) {
			restore_token_position(saved);
			return ParseResult::error("Expected a statement or declaration after attributes",
									  current_token_);
		}
		auto declaration_handler = preservedAttributedDeclarationHandler();
		restore_token_position(saved);
		if (declaration_handler.has_value()) {
			return (this->*declaration_handler.value())();
		}

		parse_attributes();
		if (peek().is_eof()) {
			return ParseResult::error("Expected a statement or declaration after attributes",
									  current_token_);
		}
	}

	const Token& current_token = peek_info();

	FLASH_LOG_FORMAT(Parser, Debug, "parse_statement_or_declaration: current_token={}, type={}",
					 std::string(current_token.value()),
					 current_token.type() == Token::Type::Keyword ? "Keyword" : current_token.type() == Token::Type::Identifier ? "Identifier"
																																: "Other");

	// Handle nested blocks
	if (peek() == "{"_tok) {
		// parse_block() creates its own scope, so no need to create one here
		return parse_block();
	}

	// Handle ::new, ::delete, and ::operator new/delete expressions at statement level
	if (peek() == "::"_tok) {
		auto next_kind = peek(1);
		if (next_kind == "new"_tok || next_kind == "delete"_tok || next_kind == "operator"_tok) {
			// This is a globally qualified new/delete/operator expression
			return parse_expression_statement();
		}
		if (looksLikeQualifiedTemplateDeclaration()) {
			return parse_variable_declaration();
		}
	}

	if (current_token.type() == Token::Type::Keyword) {
		if (current_token.value() == "case") {
			if (switch_statement_depth_ == 0) {
				advance();
				return ParseResult::error("case label not within a switch statement", current_token);
			}
			return parse_case_label_statement();
		}

		if (current_token.value() == "default") {
			if (switch_statement_depth_ == 0) {
				advance();
				return ParseResult::error("default label not within a switch statement", current_token);
			}
			return parse_default_label_statement();
		}

		// Disambiguate elaborated type specifiers used as variable declarations
		// from struct/class/union definitions/forward declarations.
		// Examples of elaborated type specifier variable declarations:
		//   struct Foo f = { 1, 2 };
		//   struct Foo *ptr;
		//   class Bar &ref = obj;
		// These should go through parse_declaration_or_function_definition which calls
		// parse_type_and_name() -> parse_type_specifier() for the elaborated type specifier,
		// NOT through parse_struct_declaration which expects a definition or forward decl.
		if (current_token.value() == "struct" || current_token.value() == "class" || current_token.value() == "union") {
			if (looks_like_elaborated_type_variable_declaration()) {
				return parse_declaration_or_function_definition();
			}
		}

		// Keyword parsing function map - initialized once on first call
		static const std::unordered_map<std::string_view, ParsingFunction> keyword_parsing_functions = {
			{"if", &Parser::parse_if_statement},
			{"for", &Parser::parse_for_loop},
			{"while", &Parser::parse_while_loop},
			{"do", &Parser::parse_do_while_loop},
			{"switch", &Parser::parse_switch_statement},
			{"return", &Parser::parse_return_statement},
			{"break", &Parser::parse_break_statement},
			{"continue", &Parser::parse_continue_statement},
			{"goto", &Parser::parse_goto_statement},
			{"try", &Parser::parse_try_statement},
			{"throw", &Parser::parse_throw_statement},
			{"__try", &Parser::parse_seh_try_statement},
			{"__leave", &Parser::parse_seh_leave_statement},
			{"using", &Parser::parse_using_directive_or_declaration},
			{"namespace", &Parser::parse_namespace},
			{"typedef", &Parser::parse_typedef_declaration},
			{"template", &Parser::parse_template_declaration},
			{"struct", &Parser::parse_struct_declaration},
			{"class", &Parser::parse_struct_declaration},
			{"union", &Parser::parse_struct_declaration},
			{"enum", &Parser::parse_enum_declaration},
			{"static", &Parser::parse_declaration_or_function_definition},
			{"extern", &Parser::parse_declaration_or_function_definition},
			{"register", &Parser::parse_declaration_or_function_definition},
			{"mutable", &Parser::parse_declaration_or_function_definition},
			{"constexpr", &Parser::parse_declaration_or_function_definition},
			{"constinit", &Parser::parse_declaration_or_function_definition},
			{"consteval", &Parser::parse_declaration_or_function_definition},
			{"int", &Parser::parse_declaration_or_function_definition},
			{"float", &Parser::parse_declaration_or_function_definition},
			{"double", &Parser::parse_declaration_or_function_definition},
			{"char", &Parser::parse_declaration_or_function_definition},
			{"wchar_t", &Parser::parse_declaration_or_function_definition},
			{"char8_t", &Parser::parse_declaration_or_function_definition},
			{"char16_t", &Parser::parse_declaration_or_function_definition},
			{"char32_t", &Parser::parse_declaration_or_function_definition},
			{"bool", &Parser::parse_declaration_or_function_definition},
			{"void", &Parser::parse_declaration_or_function_definition},
			{"short", &Parser::parse_declaration_or_function_definition},
			{"long", &Parser::parse_declaration_or_function_definition},
			{"signed", &Parser::parse_declaration_or_function_definition},
			{"unsigned", &Parser::parse_declaration_or_function_definition},
			{"const", &Parser::parse_declaration_or_function_definition},
			{"volatile", &Parser::parse_declaration_or_function_definition},
			{"alignas", &Parser::parse_declaration_or_function_definition},
			{"auto", &Parser::parse_declaration_or_function_definition},
			{"decltype", &Parser::parse_declaration_or_function_definition}, // C++11 decltype type specifier
			// Microsoft-specific type keywords
			{"__int8", &Parser::parse_declaration_or_function_definition},
			{"__int16", &Parser::parse_declaration_or_function_definition},
			{"__int32", &Parser::parse_declaration_or_function_definition},
			{"__int64", &Parser::parse_declaration_or_function_definition},
			{"new", &Parser::parse_expression_statement},
			{"delete", &Parser::parse_expression_statement},
			{"this", &Parser::parse_expression_statement},
			{"static_cast", &Parser::parse_expression_statement},
			{"dynamic_cast", &Parser::parse_expression_statement},
			{"const_cast", &Parser::parse_expression_statement},
			{"reinterpret_cast", &Parser::parse_expression_statement},
			{"typeid", &Parser::parse_expression_statement},
			{"typename", &Parser::parse_declaration_or_function_definition},
			{"static_assert", &Parser::parse_static_assert},
		};

		auto keyword_iter = keyword_parsing_functions.find(current_token.value());
		if (keyword_iter != keyword_parsing_functions.end()) {
			// Call the appropriate parsing function
			FLASH_LOG_FORMAT(Parser, Debug, "parse_statement_or_declaration: Found keyword '{}', calling handler",
							 std::string(current_token.value()));
			return (this->*(keyword_iter->second))();
		}

		// Unknown keyword - consume token to avoid infinite loop and return error
		advance();
		return ParseResult::error("Unknown keyword: " + std::string(current_token.value()),
								  current_token);
	} else if (current_token.type() == Token::Type::Identifier) {
		// Check if this is a label (identifier followed by ':')
		// We need to look ahead to see if there's a colon
		SaveHandle saved_pos = save_token_position();
		advance(); // consume the identifier
		if (peek() == ":"_tok) {
			// This is a label statement
			restore_token_position(saved_pos);
			return parse_label_statement();
		}
		// Not a label, restore position and continue
		restore_token_position(saved_pos);

		// Per [stmt.ambig], only keep the declaration path when the next token can
		// actually continue a declaration. If the identifier is followed
		// immediately by an expression-only token, parse it as an expression even
		// if some outer-scope type with the same name also exists.
		saved_pos = save_token_position();
		advance(); // consume the identifier
		if (!peek().is_eof() && kExpressionOnlyAfterLeadingIdentifier.count(peek_info().value())) {
			restore_token_position(saved_pos);
			return parse_expression_statement();
		}
		restore_token_position(saved_pos);

		// Check if this identifier is a registered struct/class/enum/typedef type
		std::string_view base_type_name = current_token.value();
		saved_pos = save_token_position();
		advance(); // consume first identifier
		std::string_view qualified_type_name =
			consume_qualified_name_suffix(base_type_name);
		restore_token_position(saved_pos);

		auto type_name_handle = StringTable::getOrInternStringHandle(qualified_type_name);
		auto type_info_ctx = lookupDeclarationStartTypeInfo(type_name_handle);
		if (type_info_ctx) {
			// Check if it's a struct, enum, or typedef
			// A typedef can be detected either by fallback_size_bits_ > 0 (for primitive typedefs) or by isTypeAlias() flag
			// The isTypeAlias() flag is set during template instantiation for typedefs like 'typedef T value_type'
			bool is_typedef = type_info_ctx->isTypeAlias() ||
							  (type_info_ctx->fallback_size_bits_ > 0 && !type_info_ctx->isStruct() && !type_info_ctx->isEnum());
			if (type_info_ctx->isStruct() || type_info_ctx->isEnum() || is_typedef) {
				// Need to check if this is a functional cast / temporary construction
				// followed by a member access, like: TypeName(args).member()
				// vs a variable declaration: TypeName varname(args);
				SaveHandle check_pos = save_token_position();
				advance(); // consume type name

				// Handle qualified names and template args
				while (peek() == "::"_tok) {
					advance(); // consume '::'
					if (peek().is_identifier()) {
						advance(); // consume next identifier
					} else if (peek() == "operator"_tok) {
						// Type::operator=(...) - qualified operator call, parse as expression
						restore_token_position(check_pos);
						return parse_expression_statement();
					} else {
						break;
					}
				}
				// Handle template arguments if any
				if (peek() == "<"_tok) {
					int angle_depth = 1;
					advance(); // consume '<'
					while (angle_depth > 0 && !peek().is_eof()) {
						if (peek() == "<"_tok) {
							advance();
							angle_depth++;
						} else if (peek() == ">"_tok) {
							advance();
							angle_depth--;
						} else if (peek() == ">>"_tok) {
							// Split >> into two > tokens for nested templates
							split_right_shift_token();
							advance(); // consume first >
							angle_depth--;
						} else {
							// Some other token inside template args, just consume it
							advance();
						}
					}
				}

				// If followed by '::member(' after type/template args, this is a qualified member function call
				// e.g., Base<T>::deallocate(args) is a static member function call
				// But Type<T>::type is a type alias used in a variable declaration
				if (peek() == "::"_tok) {
					SaveHandle scope_check = save_token_position();
					advance(); // consume '::'
					if (peek() == "operator"_tok) {
						// Type::operator=(...) - qualified operator call, parse as expression
						restore_token_position(scope_check);
						restore_token_position(check_pos);
						return parse_expression_statement();
					}
					if (peek().is_identifier()) {
						const Token member_token = peek_info();
						advance(); // consume member name
						// Handle deeper nesting: Type::Inner::func(
						skip_qualified_name_parts();
						if (peek() == "("_tok) {
							// This is Type<T>::member(...) - a function call expression
							restore_token_position(scope_check);
							restore_token_position(check_pos);
							return parse_expression_statement();
						}
						// `S<int>::data = ...` and `S<int>::data[0] = ...` name a
						// static data member, so the statement is an expression even
						// though the leading qualified template-id is a type.
						const StructTypeInfo* pattern_struct = type_info_ctx->getStructInfo();
						const bool names_static_data_member = pattern_struct != nullptr && pattern_struct->findStaticMemberRecursive(member_token.handle()).first != nullptr;
						const bool expression_only_follows = !peek().is_eof() && kExpressionOnlyAfterLeadingIdentifier.count(peek_info().value());
						if (names_static_data_member && (peek() == "["_tok || expression_only_follows)) {
							restore_token_position(scope_check);
							restore_token_position(check_pos);
							return parse_expression_statement();
						}
					}
					restore_token_position(scope_check);
				}

				if (typeConstructionContinuesExpression()) {
					restore_token_position(check_pos);
					return parse_expression_statement();
				}
				restore_token_position(check_pos);

				// This is a struct/enum/typedef type declaration
				return parse_variable_declaration();
			}
		}

		// Check if this is a template identifier (e.g., Container<int>::Iterator)
		// Templates need to be parsed as variable declarations
		// UNLESS the next token is '(' (which indicates a function template call)
		if (isClassOrAliasTemplate(type_name_handle)) {
			// We need to consume the full qualified name to peek at what comes after
			advance(); // consume the first identifier
			// If the template name is qualified (e.g., ns::myfunc), consume all :: and identifiers
			skip_qualified_name_parts();
			// Peek ahead to see if this is a function call (template_name(...))
			// or a variable declaration (template_name<...> var)
			if (!peek().is_eof()) {
				if (peek() == "("_tok) {
					// Restore position before the identifier so parse_expression can handle it
					restore_token_position(saved_pos);
					// This is a function call, parse as expression
					return parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
				}
				// Check for template<args>::member( pattern (e.g., Base<T>::deallocate(args))
				// This is a qualified member function call expression, not a variable declaration
				// But template<args>::type is a type alias - only treat as expression if followed by '('
				if (peek() == "<"_tok) {
					// Lookahead: skip template args to check what follows
					SaveHandle template_check = save_token_position();
					skip_template_arguments();
					if (typeConstructionContinuesExpression()) {
						restore_token_position(saved_pos);
						return parse_expression_statement();
					}
					if (peek() == "("_tok) {
						// template<args>(...) - could be function call or functional cast
						// Check if the template is a function template
						auto tmpl_opt = gTemplateRegistry.lookupTemplate(type_name_handle);
						if (tmpl_opt && is_function_or_template_function(*tmpl_opt)) {
							// This is a function template call: func<Args>(...)
							restore_token_position(template_check);
							restore_token_position(saved_pos);
							return parse_expression_statement();
						}
					}
					if (peek() == "::"_tok) {
						advance(); // consume '::'
						if (peek().is_identifier()) {
							const Token member_token = peek_info();
							advance(); // consume member name
							// Handle deeper nesting: Base<T>::Inner::func(
							skip_qualified_name_parts();
							if (peek() == "("_tok) {
								// This is Base<T>::member(...) - a function call expression
								restore_token_position(template_check);
								restore_token_position(saved_pos);
								return parse_expression_statement();
							}
							// `S<int>::data = ...` and `S<int>::data[0] = ...` name a
							// static data member of the pattern, so the statement is an
							// expression even though the leading template-id is a type.
							bool names_static_data_member = false;
							if (const TypeInfo* pattern_type = lookupTypeInCurrentContext(type_name_handle)) {
								if (const StructTypeInfo* pattern_struct = pattern_type->getStructInfo()) {
									names_static_data_member = pattern_struct->findStaticMemberRecursive(member_token.handle()).first != nullptr;
								}
							}
							const bool expression_only_follows = !peek().is_eof() && kExpressionOnlyAfterLeadingIdentifier.count(peek_info().value());
							if (names_static_data_member && (peek() == "["_tok || expression_only_follows)) {
								restore_token_position(template_check);
								restore_token_position(saved_pos);
								return parse_expression_statement();
							}
						}
					}
					restore_token_position(template_check);
				}
			}
			// Restore position before the identifier so parse_variable_declaration can handle it
			restore_token_position(saved_pos);
			// Otherwise, it's a variable declaration with a template type
			return parse_variable_declaration();
		}

		if (looksLikeQualifiedTemplateDeclaration()) {
			return parse_variable_declaration();
		}

		// Check if this identifier is a template parameter name (e.g., T in template<typename T>)
		// Template parameters can be used as types in variable declarations like "T result = value;"
		// OR as functional-style casts like "_Tp(args...).swap(c)" (temporary construction)
		if (hasActiveTemplateParameters()) {
			for (const auto& param_name : currentTemplateParamNames()) {
				if (param_name == type_name_handle) {
					// This is a template parameter being used as a type.
					// Disambiguate per C++20 [stmt.ambig]: when a statement is ambiguous
					// between a declaration and an expression, it is a declaration.
					// _Tp(x); is a declaration. But _Tp(x).m(), _Tp(x)->m(), _Tp(x)+y, etc.
					// are unambiguously expressions.
					if (peek(1) == "("_tok) {
						SaveHandle tparam_check = save_token_position();
						advance(); // consume type name (_Tp)
						// skip_balanced_parens expects peek() == '('
						skip_balanced_parens();
						// After skip_balanced_parens, peek() is the token after ')'
						if (!peek().is_eof() && kExpressionOnlyAfterParen.count(peek_info().value())) {
							restore_token_position(tparam_check);
							return parse_expression_statement();
						}
						restore_token_position(tparam_check);
					}
					// Parse as variable declaration (including the _Tp(x); case per [stmt.ambig])
					return parse_variable_declaration();
				}
			}
		}

		// Check if this identifier is a member type alias in the current struct context
		// e.g., "using const_iterator = const T*;" defined in a template struct body
		// When parsing member function bodies, these type aliases need to be recognized
		{
			auto check_struct_type_alias = [&](auto* struct_node) -> bool {
				if (!struct_node)
					return false;
				for (const auto& alias : struct_node->type_aliases()) {
					if (alias.alias_name == type_name_handle) {
						return true;
					}
				}
				return false;
			};
			bool found_as_member_type_alias = false;
			for (auto it = member_function_context_stack_.rbegin(); it != member_function_context_stack_.rend(); ++it) {
				if (check_struct_type_alias(it->struct_node)) {
					found_as_member_type_alias = true;
					break;
				}
			}
			if (!found_as_member_type_alias) {
				for (auto it = struct_parsing_context_stack_.rbegin(); it != struct_parsing_context_stack_.rend(); ++it) {
					if (check_struct_type_alias(it->struct_node)) {
						found_as_member_type_alias = true;
						break;
					}
				}
			}
			if (found_as_member_type_alias) {
				// Check for Type::operator=() pattern - this is a qualified operator call, not a declaration
				SaveHandle alias_check = save_token_position();
				advance(); // consume the type alias name
				if (peek() == "::"_tok) {
					advance(); // consume '::'
					if (peek() == "operator"_tok) {
						restore_token_position(alias_check);
						return parse_expression_statement();
					}
				}
				restore_token_position(alias_check);
				return parse_variable_declaration();
			}
		}

		// If it starts with an identifier, it could be an assignment, expression,
		// or function call statement
		return parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
	} else if (current_token.type() == Token::Type::Operator) {
		// Handle prefix operators as expression statements
		// e.g., ++i; or --i; or *p = 42; or +[](){}; or -x;
		std::string_view op = current_token.value();
		if (op == "++" || op == "--" || op == "*" || op == "&" || op == "+" || op == "-" || op == "!" || op == "~") {
			return parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		}
		// Unknown operator - consume token to avoid infinite loop and return error
		advance();
		return ParseResult::error("Unexpected operator: " + std::string(current_token.value()),
								  current_token);
	} else if (current_token.type() == Token::Type::Punctuator) {
		// Handle lambda expressions and other expression statements starting with punctuators
		std::string_view punct = current_token.value();
		if (punct == ";") {
			// Empty statement (null statement) - just consume the semicolon
			Token semi_token = current_token;
			advance();

			// Warning: Check if this empty statement comes after a loop and is followed by a block
			// This is a common mistake: for(...); { ... } where the block is not part of the loop
			if (peek() == "{"_tok) {
				// Check if we just parsed a loop by looking at recent context
				// This is heuristic: if the semicolon is on the same line or very close,
				// it's likely an accidental empty statement after a loop
				FLASH_LOG(General, Warning, "Empty statement followed by a block. "
											"Did you mean to include the block in the loop/if statement? "
											"Location: line ",
						  semi_token.line(), ", column ", semi_token.column());
			}

			return ParseResult::success();
		} else if (punct == "[") {
			// Lambda expression
			return parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		} else if (punct == "(") {
			// Parenthesized expression
			return parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		} else if (punct == "::") {
			// Global-scope qualified expression statements like ::std::terminate();
			return parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		}
		// Unknown punctuator - consume token to avoid infinite loop and return error
		advance();
		return ParseResult::error("Unexpected punctuator: " + std::string(current_token.value()),
								  current_token);
	} else if (current_token.type() == Token::Type::Literal) {
		// Handle literal expression statements (e.g., "42;")
		return parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
	} else {
		// Unknown token type - consume token to avoid infinite loop and return error
		advance();
		return ParseResult::error("Expected a statement or declaration",
								  current_token);
	}
}

ParseResult Parser::parse_variable_declaration() {
	// Phase 1 Consolidation: Use shared specifier parsing helper
	FlashCpp::DeclarationSpecifiers specs = parse_declaration_specifiers();

	// Extract values for backward compatibility (will be removed in later phases)
	bool is_constexpr = specs.is_constexpr();
	bool is_constinit = specs.is_constinit();
	StorageClass storage_class = specs.storage_class;
	Linkage linkage = current_linkage_ != Linkage::None ? current_linkage_ : specs.linkage;

	// Parse the type specifier and identifier (name)
	ParseResult type_and_name_result = parse_type_and_name(specs.cv_qualifier);
	if (type_and_name_result.is_error()) {
		return type_and_name_result;
	}

	// Check if this is a structured binding declaration
	if (type_and_name_result.node().has_value() && type_and_name_result.node()->is<StructuredBindingNode>()) {
		// Structured bindings have their own handling
		// They already include the initializer, so we just return the node
		// Note: Structured bindings don't support storage class specifiers or constexpr/constinit

		// Validate: structured bindings cannot have storage class specifiers
		if (storage_class != StorageClass::None || specs.is_thread_local) {
			context_.diagnostics().report(
				DiagnosticId::StructuredBindingStorageClass,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(current_token_),
				"Structured bindings cannot have storage class specifiers (static, extern, etc.)",
				{});
			return ParseResult::error("Structured bindings cannot have storage class specifiers (static, extern, etc.)", current_token_);
		}

		// Validate: structured bindings cannot be constexpr
		if (is_constexpr) {
			return ParseResult::error("Structured bindings cannot be constexpr", current_token_);
		}

		// Validate: structured bindings cannot be constinit
		if (is_constinit) {
			return ParseResult::error("Structured bindings cannot be constinit", current_token_);
		}

		FLASH_LOG(Parser, Debug, "parse_variable_declaration: Handling structured binding");

		// For now, just return the structured binding node directly
		// The code generation will handle decomposing it
		return type_and_name_result;
	}

	// Get the type specifier for potential additional declarations
	DeclarationNode& first_decl = type_and_name_result.node()->as<DeclarationNode>();
	TypeSpecifierNode& type_specifier = first_decl.type_specifier_node();

	// C++20 [basic.scope.pdecl]: the variable name is visible from the point immediately
	// after its declarator, before the initializer.  We create and register the
	// VariableDeclarationNode before parsing the initializer so that unevaluated
	// operands such as sizeof(x) in the initializer can find the variable's type.
	// Helper lambda to create and register a variable declaration before parsing its initializer.
	auto create_var_decl = [&](ASTNode decl_node) -> ParseResult {
		DeclarationNode& decl = decl_node.as<DeclarationNode>();

		auto [var_decl_node, var_decl] = emplace_node_ref<VariableDeclarationNode>(
			decl_node,
			std::nullopt,
			storage_class);

		// Set constexpr/constinit flags and linkage
		var_decl.set_is_thread_local(specs.is_thread_local);
		var_decl.set_is_constexpr(is_constexpr);
		var_decl.set_is_constinit(is_constinit);
		var_decl.set_linkage(linkage);
		var_decl.set_is_selectany(specs.is_selectany);

		// Validate: constexpr/constinit are incompatible with dllimport
		if (linkage == Linkage::DllImport && (is_constexpr || is_constinit)) {
			context_.diagnostics().report(
				DiagnosticId::DllImportConstexprConflict,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(decl.identifier_token()),
				"'constexpr' and '__declspec(dllimport)' are incompatible",
				{});
			return ParseResult::error("'constexpr' and '__declspec(dllimport)' are incompatible", decl.identifier_token());
		}

		// Add the VariableDeclarationNode to the symbol table
		// This preserves the is_constexpr flag and initializer for constant expression evaluation
		const Token& identifier_token = decl.identifier_token();
		if (!gSymbolTable.insert(identifier_token.value(), var_decl_node)) {
			return duplicateVariableDeclarationError(identifier_token);
		}

		return ParseResult::success(var_decl_node);
	};

	// Process the first declaration
	std::optional<ASTNode> first_init_expr;

	// Check if this looks like a function declaration
	// before trying to parse as direct initialization
	// e.g., `static int func() { return 0; }` in block scope should be parsed as function
	if (peek() == "("_tok) {
		if (looks_like_function_parameters()) {
			// This is a function declaration, delegate to parse_function_declaration
			FLASH_LOG(Parser, Debug, "parse_variable_declaration: Detected function declaration, delegating to parse_function_declaration");

			// Create AttributeInfo for calling convention
			AttributeInfo attr_info;
			attr_info.linkage = specs.linkage;
			attr_info.calling_convention = specs.calling_convention;

			// Try to parse as function
			ParseResult function_result = parse_function_declaration(first_decl, attr_info.calling_convention);
			if (!function_result.is_error()) {
				// Successfully parsed as function
				if (auto func_node_ptr = function_result.node()) {
					FunctionDeclarationNode& func_node = func_node_ptr->as<FunctionDeclarationNode>();
					if ((attr_info.linkage == Linkage::DllImport || attr_info.linkage == Linkage::DllExport) &&
						func_node.linkage() == Linkage::None) {
						func_node.set_linkage(attr_info.linkage);
					}
					func_node.set_is_constexpr(is_constexpr);
					func_node.set_is_constinit(is_constinit);
				}

				// Parse trailing specifiers
				FlashCpp::MemberQualifiers member_quals;
				FlashCpp::FunctionSpecifiers func_specs;
				std::span<const ASTNode> function_params;
				if (auto func_node_ptr = function_result.node()) {
					function_params = func_node_ptr->as<FunctionDeclarationNode>().parameter_nodes();
				}
				auto specs_result = parse_function_trailing_specifiers(
					member_quals,
					func_specs,
					function_params);
				if (specs_result.is_error()) {
					return specs_result;
				}

				// Apply noexcept specifier
				if (auto func_node_ptr = function_result.node()) {
					FunctionDeclarationNode& func_node = func_node_ptr->as<FunctionDeclarationNode>();
					applyParsedNoexcept(func_node, func_specs);
				}
				if (func_specs.asm_symbol_name.has_value()) {
					if (auto func_node_ptr = function_result.node()) {
						FunctionDeclarationNode& func_node = func_node_ptr->as<FunctionDeclarationNode>();
						func_node.set_mangled_name(*func_specs.asm_symbol_name);
					}
				}

				// Register function in symbol table
				const Token& identifier_token = first_decl.identifier_token();
				StringHandle func_name = identifier_token.handle();
				if (auto func_node = function_result.node()) {
					if (!gSymbolTable.insert(func_name, *func_node)) {
						return error(DiagnosticId::DuplicateDeclaration, identifier_token, "Redefined symbol with different value");
					}
				}

				// Check for declaration-only (;) vs function definition ({)
				if (consume(";"_tok)) {
					return function_result;
				}

				// Parse function body
				if (peek() == "{"_tok) {
					// Enter function scope
					FlashCpp::SymbolTableScope func_scope(ScopeType::Function);

					// Add function parameters to symbol table
					if (auto func_node_ptr = function_result.node()) {
						FunctionDeclarationNode& func_decl = func_node_ptr->as<FunctionDeclarationNode>();
						for (const ASTNode& param_node : func_decl.parameter_nodes()) {
							if (param_node.is<VariableDeclarationNode>()) {
								const VariableDeclarationNode& var_decl = param_node.as<VariableDeclarationNode>();
								const DeclarationNode& param_decl = var_decl.declaration();
								gSymbolTable.insert(param_decl.identifier_token().value(), param_node);
							} else if (param_node.is<DeclarationNode>()) {
								const DeclarationNode& param_decl = param_node.as<DeclarationNode>();
								gSymbolTable.insert(param_decl.identifier_token().value(), param_node);
							}
						}
					}

					// Parse function body
					ParseResult body_result = parse_block();
					if (body_result.is_error()) {
						return body_result;
					}

					// Set function body
					if (auto func_node_ptr = function_result.node()) {
						FunctionDeclarationNode& func_decl = func_node_ptr->as<FunctionDeclarationNode>();
						if (body_result.node().has_value()) {
							func_decl.set_definition(*body_result.node());
							// Deduce auto return types from function body
							deduce_and_update_auto_return_type(func_decl);
						}
					}
				}

				return function_result;
			}
			// If function parsing fails, fall through to try direct initialization
		}
	}

	parse_variable_declarator_suffixes(first_decl);

	// Register the variable before parsing its initializer (C++20 point-of-declaration).
	ParseResult first_result = create_var_decl(type_and_name_result.node().value());
	if (first_result.is_error()) {
		return first_result;
	}
	ASTNode first_var_node = first_result.node().value();
	VariableDeclarationNode& first_var_decl = first_var_node.as<VariableDeclarationNode>();

	// Phase 3 Consolidation: Use shared initialization helpers
	// Check for direct initialization with parentheses: Type var(args)
	if (peek() == "("_tok) {
		auto init_result = parse_direct_initialization();
		if (init_result.is_error()) {
			return init_result;
		}
		if (init_result.node().has_value()) {
			first_init_expr = init_result.node();
			// After closing ), skip any trailing specifiers (this might be a function forward declaration)
			// e.g., void func() noexcept; or void func() const;
			FlashCpp::MemberQualifiers member_quals;
			skip_function_trailing_specifiers(member_quals);
		} else {
			return ParseResult::error("Expected ')' after direct initialization arguments", current_token_);
		}
	}
	// Check for copy initialization: TypeCategory var = expr or TypeCategory var = {args}
	else if (peek() == "="_tok) {
		auto init_result = parse_copy_initialization(first_decl, type_specifier);
		if (init_result.is_error()) {
			return init_result;
		}
		if (init_result.node().has_value()) {
			first_init_expr = init_result.node();
		} else {
			return ParseResult::error("Failed to parse initializer expression", current_token_);
		}
	}
	// Check for direct brace initialization: Type var{args}
	else if (peek() == "{"_tok) {
		// Direct list initialization: Type var{args}
		prepareArrayTypeForBraceInitializer(first_decl, type_specifier);
		ParseResult init_list_result = parse_brace_initializer(type_specifier);
		if (init_list_result.is_error()) {
			return init_list_result;
		}
		first_init_expr = init_list_result.node();
		inferUnsizedArraySizeFromInitializer(first_decl, type_specifier, first_init_expr);
	}

	if (first_init_expr.has_value() && first_init_expr->is<InitializerListNode>()) {
		try_apply_deduction_guides(type_specifier, first_init_expr->as<InitializerListNode>());
		first_var_decl.declaration().set_type_node(type_specifier);
	}
	first_var_decl.set_initializer(first_init_expr);
	if (!gSymbolTable.completeVariableDeclaration(
			first_decl.identifier_token().value(), first_var_node)) {
		return duplicateVariableDeclarationError(first_decl.identifier_token());
	}

	// Validate: __declspec(dllimport) data must not have a definition (initializer)
	if (first_var_decl.linkage() == Linkage::DllImport && first_init_expr.has_value()) {
		context_.diagnostics().report(
			DiagnosticId::DllImportDataDefinition,
			DiagnosticSeverity::Error,
			lexer_.getSourceLocation(first_decl.identifier_token()),
			"definition of dllimport data is not allowed",
			{});
		return ParseResult::error("definition of dllimport data is not allowed", first_decl.identifier_token());
	}

	// Check for use of deleted default constructor: Struct s{} where default ctor is deleted
	if (type_specifier.category() == TypeCategory::Struct && !type_specifier.is_pointer() &&
		first_init_expr.has_value() && first_init_expr->is<InitializerListNode>()) {
		const auto& init_list = first_init_expr->as<InitializerListNode>();
		if (init_list.initializers().empty()) {
			TypeIndex type_idx = type_specifier.type_index();
			if (const TypeInfo* type_info = tryGetTypeInfo(type_idx); type_info && type_info->getStructInfo()) {
				const StructTypeInfo& struct_info = *type_info->getStructInfo();
				if (struct_info.isDefaultConstructorDeleted()) {
					const std::string message = "Call to deleted constructor of '" + std::string(StringTable::getStringView(type_info->name())) + "'";
					context_.diagnostics().report(
						DiagnosticId::DeletedDefaultConstructorCall,
						DiagnosticSeverity::Error,
						lexer_.getSourceLocation(first_decl.identifier_token()),
						message,
						{});
					return ParseResult::error(message, first_decl.identifier_token());
				}
			}
		}
	}

	// Check if there are more declarations (comma-separated)
	if (peek() == ","_tok) {
		// Create a block to hold multiple declarations
		auto [block_node, block_ref] = create_node_ref(BlockNode());
		block_ref.set_synthetic_decl_list(true);

		// Add the first declaration to the block
		block_ref.add_statement_node(first_var_node);

		// Parse additional declarations
		while (consume(","_tok)) {
			// Parse the identifier (name) - reuse the same type
			Token identifier_tok = advance();
			if (identifier_tok.type() != Token::Type::Identifier) {
				return ParseResult::error("Expected identifier after comma in declaration list", identifier_tok);
			}

			// Create a new DeclarationNode with the same type
			ASTNode new_decl_node = emplace_node<DeclarationNode>(
				type_specifier,
				identifier_tok);
			// Register before parsing initializer (point-of-declaration)
			ParseResult decl_result = create_var_decl(new_decl_node);
			if (decl_result.is_error()) {
				return decl_result;
			}
			ASTNode var_decl_node = decl_result.node().value();

			// Check for initialization
			std::optional<ASTNode> init_expr;
			if (peek() == "="_tok) {
				advance(); // consume the '=' operator

				// Check if this is a brace initializer
				if (peek() == "{"_tok) {
					ParseResult init_list_result = parse_brace_initializer(type_specifier);
					if (init_list_result.is_error()) {
						return init_list_result;
					}
					init_expr = init_list_result.node();
				} else {
					// Parse expression with precedence > comma operator (precedence 1)
					// This prevents comma from being treated as an operator in declaration lists
					FLASH_LOG(Parser, Debug, "parse_variable_declaration: About to parse initializer expression, current token: ", std::string(peek_info().value()));
					ParseResult init_expr_result = parse_expression(2, ExpressionContext::Normal);
					if (init_expr_result.is_error()) {
						return init_expr_result;
					}
					init_expr = init_expr_result.node();
				}
			} else if (peek() == "("_tok) {
				// Constructor-style initialization for comma-separated declaration: Type var1, var2(args)
				auto init_result = parse_direct_initialization();
				if (init_result.is_error()) {
					return init_result;
				}
				if (init_result.node().has_value()) {
					init_expr = init_result.node();
				} else {
					return ParseResult::error("Failed to parse direct initialization", current_token_);
				}
			} else if (peek() == "{"_tok) {
				// Direct list initialization for comma-separated declaration: Type var1, var2{args}
				DeclarationNode& next_decl = var_decl_node.as<VariableDeclarationNode>().declaration();
				TypeSpecifierNode& next_type_specifier = next_decl.type_specifier_node();
				prepareArrayTypeForBraceInitializer(next_decl, next_type_specifier);
				ParseResult init_list_result = parse_brace_initializer(next_type_specifier);
				if (init_list_result.is_error()) {
					return init_list_result;
				}
				init_expr = init_list_result.node();
				inferUnsizedArraySizeFromInitializer(next_decl, next_type_specifier, init_expr);
			}

			auto& var_decl_ref = var_decl_node.as<VariableDeclarationNode>();
			var_decl_ref.set_initializer(init_expr);
			if (!gSymbolTable.completeVariableDeclaration(
					var_decl_ref.declaration().identifier_token().value(), var_decl_node)) {
				return duplicateVariableDeclarationError(var_decl_ref.declaration().identifier_token());
			}

			// Validate: __declspec(dllimport) data must not have a definition (initializer)
			if (var_decl_ref.linkage() == Linkage::DllImport && init_expr.has_value()) {
				context_.diagnostics().report(
					DiagnosticId::DllImportDataDefinition,
					DiagnosticSeverity::Error,
					lexer_.getSourceLocation(var_decl_ref.declaration().identifier_token()),
					"definition of dllimport data is not allowed",
					{});
				return ParseResult::error("definition of dllimport data is not allowed", var_decl_ref.declaration().identifier_token());
			}

			// Add this declaration to the block
			block_ref.add_statement_node(var_decl_node);
		}

		// Return the block containing all declarations
		return ParseResult::success(block_node);
	} else {
		// Single declaration - return it directly
		return first_result;
	}
}

// Phase 3 Consolidation: Parse direct initialization with parentheses: Type var(args)
// Returns the initializer node (InitializerListNode) or an error if nested parsing fails.
// Assumes we're positioned at '(' when called
ParseResult Parser::parse_direct_initialization() {
	// Must be at '('
	if (peek() != "("_tok) {
		return ParseResult{};
	}

	advance(); // consume '('

	// Preserve that this initializer list came from direct paren-init so later
	// constexpr/codegen paths can distinguish C++20 aggregate paren-init from brace-init.
	auto [init_list_node, init_list_ref] =
		create_node_ref(InitializerListNode(InitializerListNode::InitializationStyle::Paren));

	// Parse argument list
	while (true) {
		// Check if we've reached the end
		if (peek() == ")"_tok) {
			break;
		}

		ParseResult arg_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (arg_result.is_error()) {
			return arg_result;
		}

		if (auto arg_node = arg_result.node()) {
			// Handle pack expansion: arg...
			if (current_token_.value() == "...") {
				Token ellipsis_token = current_token_;
				advance();  // consume '...'
				// Mirror append_function_call_argument: use identifier-pack path for simple
				// packs (correctly handles zero-size packs), expression-pack path for complex.
				bool added = false;
				if (arg_node->is<ExpressionNode>()) {
					if (const auto* id = std::get_if<IdentifierNode>(&arg_node->as<ExpressionNode>())) {
						std::string_view pack_name = id->name();
						if (auto pack_sz = get_pack_size(pack_name); pack_sz.has_value()) {
							StringBuilder sb;
							for (size_t i = 0; i < *pack_sz; ++i) {
								std::string_view elem = sb.append(pack_name).append("_").append(i).commit();
								Token t(Token::Type::Identifier, elem, 0, 0, 0);
								init_list_ref.add_initializer(emplace_node<ExpressionNode>(createBoundIdentifier(t)));
							}
						} else {
							init_list_ref.add_initializer(*arg_node);
						}
						added = true;
					}
				}
				if (!added) {
					TemplateAstNodeVector expanded_args =
						expandPackExpressionArgument(*arg_node);
					if (!expanded_args.empty()) {
						for (ASTNode expanded : expanded_args) {
							init_list_ref.add_initializer(expanded);
						}
					} else {
						init_list_ref.add_initializer(emplace_node<ExpressionNode>(
							PackExpansionExprNode(*arg_node, ellipsis_token)));
					}
				}
			} else {
				init_list_ref.add_initializer(*arg_node);
			}
		}

		// Check for comma (more arguments) or closing paren
		if (!consume(","_tok)) {
			// No comma, so we expect a closing paren on the next iteration
			break;
		}
	}

	if (!consume(")"_tok)) {
		return ParseResult::error("Expected ')' after direct initialization arguments", current_token_);
	}

	return ParseResult::success(init_list_node);
}

void Parser::prepareArrayTypeForBraceInitializer(const DeclarationNode& decl_node, TypeSpecifierNode& type_specifier) {
	if ((!decl_node.is_array() && !decl_node.is_unsized_array()) ||
		type_specifier.has_pointee_array_declarator()) {
		return;
	}

	ConstExpr::EvaluationContext eval_ctx(gSymbolTable, *this);
	const auto& decl_dims = decl_node.array_dimensions();
	if (decl_node.is_unsized_array()) {
		if (decl_dims.empty()) {
			type_specifier.set_array(true, std::nullopt);
			return;
		}

		std::vector<size_t> dim_sizes;
		dim_sizes.reserve(decl_dims.size());
		bool all_evaluated = true;
		for (const auto& dim_expr : decl_dims) {
			auto eval_result = ConstExpr::Evaluator::evaluate(dim_expr, eval_ctx);
			if (!eval_result.success()) {
				all_evaluated = false;
				break;
			}
			dim_sizes.push_back(static_cast<size_t>(eval_result.as_int()));
		}
		if (all_evaluated) {
			type_specifier.set_array_dimensions(dim_sizes);
			type_specifier.set_unsized_outer_array_dimension(true);
		}
		return;
	}

	if (decl_dims.size() > 1) {
		std::vector<size_t> dim_sizes;
		dim_sizes.reserve(decl_dims.size());
		bool all_evaluated = true;
		for (const auto& dim_expr : decl_dims) {
			auto eval_result = ConstExpr::Evaluator::evaluate(dim_expr, eval_ctx);
			if (!eval_result.success()) {
				all_evaluated = false;
				break;
			}
			dim_sizes.push_back(static_cast<size_t>(eval_result.as_int()));
		}
		if (all_evaluated && !dim_sizes.empty()) {
			type_specifier.set_array_dimensions(dim_sizes);
		}
		return;
	}

	std::optional<size_t> array_size_val;
	if (decl_node.array_size().has_value()) {
		auto eval_result = ConstExpr::Evaluator::evaluate(*decl_node.array_size(), eval_ctx);
		if (eval_result.success()) {
			array_size_val = static_cast<size_t>(eval_result.as_int());
		}
	}

	type_specifier.set_array(true, array_size_val);
}

// [dcl.init.aggr]: n brace clauses complete an array of unknown bound as an
// array of n elements. The element type is the spine under that bound, so
// int (*a[])[4] becomes int (*a[n])[4]. A further unknown bound would leave
// the element type incomplete, so that declarator stays untouched.
static bool completeOrderedUnknownBoundArrayFromInitializer(TypeSpecifierNode& type_specifier, const InitializerListNode& init_list) {
	if (!orderedDeclaratorIsArrayObject(type_specifier) || type_specifier.declarator_components().empty()) {
		return false;
	}
	if (type_specifier.declarator_components().front().kind != DeclaratorComponentKind::UnknownBoundArray) {
		return false;
	}
	const size_t element_count = init_list.initializers().size();
	if (element_count == 0) {
		return false;
	}
	const auto declarator = type_specifier.declarator_components();
	if (declarator.size() > 1 && declarator[1].kind == DeclaratorComponentKind::UnknownBoundArray) {
		return false;
	}
	std::vector<DeclaratorComponent> components(declarator.begin(), declarator.end());
	components.front() = DeclaratorComponent::array(element_count);
	type_specifier.set_ordered_declarator(std::move(components));
	return true;
}

void Parser::inferUnsizedArraySizeFromInitializer(const DeclarationNode& decl_node,
												  TypeSpecifierNode& type_specifier,
												  const std::optional<ASTNode>& initializer) {
	if (initializer.has_value() && initializer->is<InitializerListNode>() && completeOrderedUnknownBoundArrayFromInitializer(type_specifier,
		initializer->as<InitializerListNode>())) {
		return;
	}
	if (!decl_node.is_unsized_array() || !initializer.has_value()) {
		return;
	}

	size_t outer_size = 0;
	if (initializer->is<InitializerListNode>()) {
		const InitializerListNode& init_list = initializer->as<InitializerListNode>();
		if (!type_specifier.has_unsized_outer_array_dimension()) {
			type_specifier.set_array(true, init_list.initializers().size());
			return;
		}

		const std::span<const size_t> trailing_dims = type_specifier.array_dimensions();
		if (trailing_dims.empty()) {
			outer_size = init_list.initializers().size();
		} else {
			size_t subarray_flat_count = 1;
			bool valid_subarray_size = true;
			for (size_t dim_size : trailing_dims) {
				if (dim_size == 0 || dim_size > std::numeric_limits<size_t>::max() / subarray_flat_count) {
					valid_subarray_size = false;
					break;
				}
				subarray_flat_count *= dim_size;
			}

			if (!valid_subarray_size || subarray_flat_count == 0) {
				outer_size = init_list.initializers().size();
			} else {
				size_t pending_scalar_count = 0;
				auto flush_scalar_run = [&]() {
					if (pending_scalar_count == 0) {
						return;
					}
					outer_size += (pending_scalar_count + subarray_flat_count - 1) / subarray_flat_count;
					pending_scalar_count = 0;
				};

				for (const auto& element_init : init_list.initializers()) {
					if (element_init.is<InitializerListNode>()) {
						flush_scalar_run();
						outer_size++;
					} else {
						pending_scalar_count++;
					}
				}

				flush_scalar_run();
			}
		}
	} else if (initializer->is<ExpressionNode>()) {
		const ExpressionNode& init_expr = initializer->as<ExpressionNode>();
		const auto* string_literal = std::get_if<StringLiteralNode>(&init_expr);
		if (!string_literal ||
			type_specifier.category() != TypeCategory::Char ||
			type_specifier.runtime_pointer_depth() != 0 ||
			type_specifier.array_dimension_count() > 0) {
			return;
		}
		outer_size = FlashCpp::computeStringLiteralContentLength(string_literal->value()) + 1;
	} else {
		return;
	}

	const std::span<const size_t> trailing_dims = type_specifier.array_dimensions();
	std::vector<size_t> inferred_dims;
	inferred_dims.reserve(trailing_dims.size() + 1);
	inferred_dims.push_back(outer_size);
	inferred_dims.insert(inferred_dims.end(), trailing_dims.begin(), trailing_dims.end());
	type_specifier.set_array_dimensions(inferred_dims);
}

// Phase 3 Consolidation: Parse copy initialization: TypeCategory var = expr or TypeCategory var = {args}
// Returns the initializer expression/list node or std::nullopt if not at '='
// Also handles auto type deduction and array size inference
ParseResult Parser::parse_copy_initialization(DeclarationNode& decl_node, TypeSpecifierNode& type_specifier) {
	// Must be at '='
	if (peek() != "="_tok) {
		return ParseResult{};
	}

	advance(); // consume '='

	// Check if this is a brace initializer (e.g., Point p = {10, 20} or int arr[5] = {1, 2, 3, 4, 5})
	if (peek() == "{"_tok) {
		prepareArrayTypeForBraceInitializer(decl_node, type_specifier);

		// Parse brace initializer list
		ParseResult init_list_result = parse_brace_initializer(type_specifier);
		if (init_list_result.is_error()) {
			return init_list_result;
		}

		auto initializer = init_list_result.node();

		inferUnsizedArraySizeFromInitializer(decl_node, type_specifier, initializer);

		return init_list_result;
	} else {
		// Regular expression initializer
		ParseResult init_expr_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (init_expr_result.is_error()) {
			return init_expr_result;
		}
		auto initializer = init_expr_result.node();

		// If the type is auto, deduce the type from the initializer
		if (type_specifier.category() == TypeCategory::Auto && initializer.has_value()) {
			// IMPORTANT: Save the original reference and CV qualifiers before type deduction
			// Auto type deduction replaces the entire TypeSpecifierNode, which would lose
			// qualifiers set during parsing (e.g., const auto&, auto&&)
			// We must preserve these to generate correct code for references
			ReferenceQualifier original_ref_qual = type_specifier.reference_qualifier();
			CVQualifier original_cv_qual = type_specifier.cv_qualifier();

			auto try_deduce_lambda_plus_fp = [this](const ASTNode& init) -> std::optional<TypeSpecifierNode> {
				const UnaryOperatorNode* unop_ptr = nullptr;
				if (init.is<UnaryOperatorNode>()) {
					unop_ptr = &init.as<UnaryOperatorNode>();
				} else if (init.is<ExpressionNode>() && std::holds_alternative<UnaryOperatorNode>(init.as<ExpressionNode>())) {
					unop_ptr = &std::get<UnaryOperatorNode>(init.as<ExpressionNode>());
				} else {
					return std::nullopt;
				}
				if (unop_ptr->op() != "+") {
					return std::nullopt;
				}
				const auto& unop = *unop_ptr;
				const ASTNode& operand_node = unop.get_operand();
				const LambdaExpressionNode* lambda_ptr = nullptr;
				if (operand_node.is<LambdaExpressionNode>()) {
					lambda_ptr = &operand_node.as<LambdaExpressionNode>();
				} else if (operand_node.is<ExpressionNode>()) {
					const ExpressionNode& op_expr = operand_node.as<ExpressionNode>();
					if (const auto* lambda_expression = std::get_if<LambdaExpressionNode>(&op_expr)) {
						lambda_ptr = lambda_expression;
					}
				}
				if (!lambda_ptr || !lambda_ptr->captures().empty()) {
					return std::nullopt;
				}

				return build_function_pointer_type_from_lambda(*lambda_ptr);
			};

			FLASH_LOG(Parser, Debug, "Auto initializer is_expr=", initializer->is<ExpressionNode>());
			if (initializer->is<ExpressionNode>()) {
				const ExpressionNode& expr = initializer->as<ExpressionNode>();
				FLASH_LOG(Parser, Debug, "Initializer holds UnaryOperatorNode=", std::holds_alternative<UnaryOperatorNode>(expr));
				if (const auto* unary_operator = std::get_if<UnaryOperatorNode>(&expr)) {
					FLASH_LOG(Parser, Debug, "Unary op token=", unary_operator->op());
				}
			}

			if (auto lambda_fp = try_deduce_lambda_plus_fp(*initializer)) {
				type_specifier = *lambda_fp;
				type_specifier.set_reference_qualifier(original_ref_qual);
				if (original_cv_qual != CVQualifier::None) {
					type_specifier.set_cv_qualifier(original_cv_qual);
				}
				FLASH_LOG(Parser, Debug, "Deduced auto lambda+ type: FunctionPointer size=64");
				return init_expr_result;
			}

			// Get the full type specifier from the initializer expression
			auto deduced_type_spec_opt = get_expression_type(*initializer);
			if (deduced_type_spec_opt.has_value()) {
				if (isDependentTemplateContext() &&
					typeSpecStillUsesDependentPlaceholder(*deduced_type_spec_opt)) {
					FLASH_LOG(Parser, Debug,
							  "Deferred auto variable type deduction for dependent initializer type");
					return init_expr_result;
				}
				type_specifier = applyPlaceholderDeclaratorDeduction(
					TypeCategory::Auto,
					type_specifier,
					*deduced_type_spec_opt,
					PlaceholderArrayDeduction::DecayToPointer);
				FLASH_LOG(Parser, Debug, "Deduced auto variable type from initializer: type=",
						  (int)type_specifier.type(), " size=", (int)type_specifier.size_in_bits());
			} else {
				ExpressionTypeDeductionResult deduction_result = deduce_type_from_expression(*initializer);
				if (deduction_result.status == ExpressionTypeDeductionStatus::StillDependent) {
					FLASH_LOG(Parser, Debug, "Deferred auto variable type deduction for dependent initializer");
					return init_expr_result;
				}
				if (deduction_result.status != ExpressionTypeDeductionStatus::Deduced) {
					// Type deduction can fail because the initializer is not a
					// constant expression at all (for example pointer + pointer).
					// Surface the evaluator's structured rejection instead of a
					// generic deduction message when it owns the failure.
					ConstExpr::EvaluationContext eval_ctx(gSymbolTable, *this);
					eval_ctx.storage_duration = ConstExpr::StorageDuration::Global;
					auto eval_failure = ConstExpr::Evaluator::evaluate(*initializer, eval_ctx);
					if (!eval_failure.success() && eval_failure.diagnostic_id != DiagnosticId::None) {
						const std::string rejection_message =
							"auto variable initializer must be a constant expression: " + eval_failure.error_message;
						ConstExpr::reportConstantExpressionDiagnostic(
							context_.diagnostics(),
							eval_failure.diagnostic_id,
							lexer_.getSourceLocation(decl_node.identifier_token()),
							rejection_message);
						return ParseResult::error(rejection_message, decl_node.identifier_token());
					}
					const std::string rejection_message = std::string(StringBuilder()
															 .append("Could not deduce auto type from initializer for '")
															 .append(decl_node.identifier_token().value())
															 .append("'; use an explicit type when the initializer's type cannot be inferred")
															 .commit());
					throw makeStructuredCompileError(
						context_.diagnostics(),
						DiagnosticId::AutoTypeDeductionFailure,
						DiagnosticSeverity::Error,
						lexer_.getSourceLocation(decl_node.identifier_token()),
						rejection_message,
						{});
				}

				TypeCategory deduced_type = deduction_result.type;
				const SizeInBits deduced_size{get_type_size_bits(deduced_type)};
				TypeSpecifierNode provisional(
					deduced_type,
					TypeQualifier::None,
					deduced_size,
					decl_node.identifier_token(),
					original_cv_qual);
				type_specifier = applyPlaceholderDeclaratorDeduction(
					TypeCategory::Auto,
					type_specifier,
					provisional,
					PlaceholderArrayDeduction::DecayToPointer);
				FLASH_LOG(Parser, Debug, "Deduced auto variable type: type=",
						  (int)type_specifier.type(), " size=", deduced_size);
			}
		} else if (type_specifier.category() == TypeCategory::DeclTypeAuto && initializer.has_value()) {
			auto deduced_type_spec_opt = get_expression_type(*initializer);
			if (!deduced_type_spec_opt.has_value()) {
				const std::string rejection_message = std::string(StringBuilder()
															 .append("Could not deduce decltype(auto) from initializer for '")
															 .append(decl_node.identifier_token().value())
															 .append("'; use an explicit type when the initializer's exact type cannot be inferred")
															 .commit());
				throw makeStructuredCompileError(
					context_.diagnostics(),
					DiagnosticId::AutoTypeDeductionFailure,
					DiagnosticSeverity::Error,
					lexer_.getSourceLocation(decl_node.identifier_token()),
					rejection_message,
					{});
			}
			type_specifier = applyPlaceholderDeclaratorDeduction(
				TypeCategory::DeclTypeAuto,
				type_specifier,
				*deduced_type_spec_opt,
				PlaceholderArrayDeduction::PreserveArray);
			if (type_specifier.size_in_bits() == 0 && type_specifier.runtime_pointer_depth() == 0 &&
				!type_specifier.is_reference()) {
				type_specifier.set_size_in_bits(get_type_size_bits(type_specifier.category()));
			}
		}

		inferUnsizedArraySizeFromInitializer(decl_node, type_specifier, initializer);
		return init_expr_result;
	}
}

// Check if a type name is std::initializer_list (or just initializer_list in std namespace)
// Returns the initializer_list type index if it is, or nullopt otherwise
std::optional<TypeIndex> Parser::is_initializer_list_type(const TypeSpecifierNode& type_spec) const {
	if (type_spec.category() != TypeCategory::Struct) {
		return std::nullopt;
	}

	TypeIndex type_index = type_spec.type_index();
	const TypeInfo* type_info = tryGetTypeInfo(type_index);
	if (!type_info) {
		return std::nullopt;
	}

	// Phase 6: Use TypeInfo::isTemplateInstantiation() to check for initializer_list
	// Check if this is a template instantiation of std::initializer_list
	// baseTemplateName() returns the unqualified identifier, sourceNamespace() returns the declaring namespace
	if (type_info->isTemplateInstantiation()) {
		std::string_view base_name = StringTable::getStringView(type_info->baseTemplateName());
		if (base_name == "initializer_list") {
			// Verify this template was declared in the std namespace via sourceNamespace()
			NamespaceHandle ns = type_info->sourceNamespace();
			if (ns.isValid() && !ns.isGlobal() &&
				gNamespaceRegistry.getQualifiedName(ns) == "std") {
				FLASH_LOG(Parser, Debug, "is_initializer_list_type: detected as initializer_list type");
				return type_index;
			}
		}
	}

	return std::nullopt;
}

std::optional<TypeSpecifierNode> Parser::get_initializer_list_element_type_spec(const TypeSpecifierNode& type_specifier,
																				const Token& token) const {
	const TypeInfo* type_info = tryGetTypeInfo(type_specifier.type_index());
	if (!type_info || !type_info->isTemplateInstantiation() || type_info->templateArgs().empty()) {
		return std::nullopt;
	}

	const TypeInfo::TemplateArgInfo& element_arg = type_info->templateArgs()[0];
	if (element_arg.is_value) {
		return std::nullopt;
	}

	const TypeIndex element_type_index = element_arg.type_index.withCategory(element_arg.typeEnum());
	SizeInBits element_size{get_type_size_bits(element_arg.typeEnum())};
	if (const TypeInfo* element_info = tryGetTypeInfo(element_type_index)) {
		if (element_info->hasStoredSize()) {
			element_size = element_info->sizeInBits();
		}
	}

	TypeSpecifierNode element_type(
		element_type_index,
		TypeQualifier::None,
		element_size,
		token,
		element_arg.cv_qualifier);
	for (const CVQualifier pointer_cv : element_arg.pointer_cv_qualifiers) {
		element_type.add_pointer_level(pointer_cv);
	}
	element_type.set_reference_qualifier(element_arg.ref_qualifier);
	if (element_arg.is_array) {
		element_type.set_array(true, element_arg.array_size());
	}
	return element_type;
}

ParseResult Parser::parse_brace_initializer_clause_list(std::vector<ASTNode>& elements,
														const TypeSpecifierNode* nested_type_specifier,
														bool allow_nested_braces) {
	while (true) {
		if (peek() == "}"_tok) {
			break;
		}

		ParseResult init_expr_result;
		if (allow_nested_braces && nested_type_specifier && peek() == "{"_tok) {
			init_expr_result = parse_brace_initializer(*nested_type_specifier);
		} else {
			init_expr_result = parse_expression(2, ExpressionContext::Normal);
		}
		if (init_expr_result.is_error()) {
			return init_expr_result;
		}

		if (init_expr_result.node().has_value()) {
			ASTNode element_node = *init_expr_result.node();
			// Check for pack expansion (...) after the element, e.g. {static_cast<int>(args)...}
			if (peek() == "..."_tok) {
				Token ellipsis_token = peek_info();
				advance();
				element_node = emplace_node<ExpressionNode>(
					PackExpansionExprNode(element_node, ellipsis_token));
			}
			elements.push_back(element_node);
		} else {
			return ParseResult::error("Expected initializer expression", current_token_);
		}

		if (peek() == ","_tok) {
			advance();
		} else {
			break;
		}
	}

	return ParseResult::success();
}

// Find a constructor in struct_info that takes std::initializer_list<T> as its parameter
// Returns the constructor and the element type if found
std::optional<std::pair<const StructMemberFunction*, TypeIndex>>
Parser::find_initializer_list_constructor(const StructTypeInfo& struct_info) const {
	FLASH_LOG(Parser, Debug, "find_initializer_list_constructor: checking struct '",
			  StringTable::getStringView(struct_info.getName()), "' with ",
			  struct_info.member_functions.size(), " member functions");

	for (const auto& member_func : struct_info.member_functions) {
		if (!member_func.is_constructor)
			continue;

		FLASH_LOG(Parser, Debug, "  found constructor, checking parameters...");

		const ConstructorDeclarationNode& ctor_decl =
			member_func.function_decl.as<ConstructorDeclarationNode>();
		const std::span<const ASTNode> params = ctor_decl.parameter_nodes();
		FLASH_LOG(Parser, Debug, "    constructor has ", params.size(), " parameters");

		// Look for constructor taking exactly one initializer_list parameter
		if (params.size() != 1)
			continue;

		const ASTNode& param_node = params[0];
		if (!param_node.is<DeclarationNode>()) {
			FLASH_LOG(Parser, Debug, "    param is not DeclarationNode");
			continue;
		}

		const DeclarationNode& param_decl = param_node.as<DeclarationNode>();
		const TypeSpecifierNode& param_type = param_decl.type_specifier_node();
		FLASH_LOG(Parser, Debug, "    param type: ", (int)param_type.type(),
				  " index: ", param_type.type_index());

		auto element_type_opt = is_initializer_list_type(param_type);

		if (element_type_opt.has_value()) {
			FLASH_LOG(Parser, Debug, "    FOUND initializer_list constructor!");
			return std::make_pair(&member_func, *element_type_opt);
		}
	}

	return std::nullopt;
}

ParseResult Parser::try_parse_simple_struct_brace_chain(const StructTypeInfo& struct_info, InitializerListNode& init_list, bool& handled) {
	auto simple_aggregate_member = [&](const StructTypeInfo& info) -> const StructMember* {
		if (!info.isAggregate() || info.is_union || !info.base_classes.empty() || info.members.size() != 1) {
			return nullptr;
		}
		const StructMember& member = info.members.front();
		if (member.is_array || member.is_reference() || member.isUnnamedOrZeroWidthBitfield() || member.anonymous_union_group_index.has_value()) {
			return nullptr;
		}
		return &member;
	};

	const StructMember* root_member = simple_aggregate_member(struct_info);
	if (root_member == nullptr || peek() != "{"_tok) {
		handled = false;
		return ParseResult::success();
	}

	struct SimpleFrame {
		const StructMember* member = nullptr;
		InitializerListNode* init_list = nullptr;
		bool value_parsed = false;
	};

	SaveHandle fast_path_position = save_token_position();
	ScopeGuard discard_fast_path_position([&]() { discard_saved_token(fast_path_position); });
	FlashCpp::InlineVector<SimpleFrame, FlashCpp::InlineVectorSpillFamily::AggregateInitialization, 2> frames;
	frames.push_back(SimpleFrame{root_member, &init_list});
	while (!frames.empty()) {
		SimpleFrame& frame = frames.back();
		if (frame.value_parsed) {
			if (peek() == ","_tok) {
				advance();
			}
			if (!consume("}"_tok)) {
				handled = true;
				return ParseResult::error("Expected '}' to close brace initializer", current_token_);
			}
			ASTNode completed = ASTNode(frame.init_list);
			frames.pop_back();
			if (frames.empty()) {
				handled = true;
				return ParseResult::success(ASTNode(&init_list));
			}
			frames.back().init_list->add_initializer(completed);
			frames.back().value_parsed = true;
			continue;
		}

		if (peek() == "}"_tok) {
			frame.value_parsed = true;
			continue;
		}

		const StructMember& member = *frame.member;
		const StructTypeInfo* child_info = tryGetStructTypeInfo(member.type_index);
		const StructMember* child_member = child_info != nullptr ? simple_aggregate_member(*child_info) : nullptr;
		if (child_member != nullptr && peek() == "{"_tok) {
			advance();
			auto [child_node, child_ref] = create_node_ref(InitializerListNode());
			frames.push_back(SimpleFrame{child_member, &child_ref});
			continue;
		}
		if (child_info != nullptr && peek() != "{"_tok) {
			restore_token_position(fast_path_position);
			handled = false;
			return ParseResult::success();
		}

		ParseResult value_result;
		if (peek() == "{"_tok) {
			TypeSpecifierNode member_type_spec;
			bool have_member_type_spec = false;
			if (const TypeInfo* member_type_info = tryGetTypeInfo(member.type_index)) {
				if (is_struct_type(member.type_index.category())) {
					member_type_spec = TypeSpecifierNode(
						member.type_index.withCategory(member_type_info->resolvedType()),
						static_cast<int>(member_type_info->sizeInBits().value),
						Token(),
						CVQualifier::None,
						ReferenceQualifier::None);
				} else {
					member_type_spec = TypeSpecifierNode(
						member.memberType(),
						TypeQualifier::None,
						static_cast<int>(member_type_info->sizeInBits().value),
						Token(),
						CVQualifier::None);
					member_type_spec.set_type_index(member.type_index);
				}
				have_member_type_spec = true;
			} else if (member.type_index.category() != TypeCategory::Invalid) {
				member_type_spec = TypeSpecifierNode(
					member.memberType(),
					TypeQualifier::None,
					get_type_size_bits(member.memberType()),
					Token(),
					CVQualifier::None);
				have_member_type_spec = true;
			}
			if (!have_member_type_spec) {
				restore_token_position(fast_path_position);
				handled = false;
				return ParseResult::success();
			}
			if (member.is_array) {
				member_type_spec.set_array_dimensions(member.array_dimensions);
			}
			value_result = parse_brace_initializer(member_type_spec);
		} else {
			value_result = parse_expression(2, ExpressionContext::Normal);
		}
		if (value_result.is_error()) {
			handled = true;
			return value_result;
		}
		if (!value_result.node().has_value()) {
			handled = true;
			return ParseResult::error("Expected initializer expression", current_token_);
		}
		frame.init_list->add_initializer(*value_result.node());
		frame.value_parsed = true;
	}

	handled = true;
	return ParseResult::success(ASTNode(&init_list));
}

static size_t anonymousUnionBraceDepth(AggregateElements::ClauseCursor& cursor) {
	const auto [owner, member] = cursor.currentMember();
	if (member == nullptr || !member->anonymous_union_group_index.has_value()) {
		return 0;
	}
	const StructDeclarationNode* declaration = owner->declaration_node;
	while (declaration != nullptr && declaration->anonymous_unions().empty()) {
		declaration = declaration->injected_class_pattern_declaration();
	}
	if (declaration == nullptr) {
		throw InternalError("Missing declaration for anonymous union initializer");
	}
	const auto groups = declaration->anonymous_unions();
	size_t group = member->anonymous_union_nested_group_index.value_or(*member->anonymous_union_group_index);
	size_t depth = 1;
	for (;;) {
		if (group >= groups.size()) {
			throw InternalError("Invalid declaration group for anonymous union initializer");
		}
		const auto parent = groups[group].parent_group_index;
		if (!parent.has_value()) {
			return depth;
		}
		if (*parent >= group) {
			throw InternalError("Invalid parent group for anonymous union initializer");
		}
		group = *parent;
		++depth;
	}
}

ParseResult Parser::parse_brace_initializer(const TypeSpecifierNode& type_specifier) {
	// Parse brace initializer list: { expr1, expr2, ... }
	// This is used for struct initialization like: Point p = {10, 20};
	// or for array initialization like: int arr[5] = {1, 2, 3, 4, 5};
	if (peek() != "{"_tok) {
		return ParseResult::error("Expected '{' for brace initializer", peek_info());
	}
	Token brace_token = peek_info();
	advance();

	// Create an InitializerListNode to hold the initializer expressions
	auto [init_list_node, init_list_ref] = create_node_ref(InitializerListNode());

	// Handle array brace initialization. A non-projectable ordered array object
	// has no flat is_array() projection, but [dcl.init.aggr] still initializes
	// one outermost element at a time.
	const bool ordered_array_object = orderedDeclaratorIsArrayObject(type_specifier) && !type_specifier.is_array();
	if (type_specifier.is_array() || ordered_array_object) {
		return parse_array_brace_initializer(type_specifier, brace_token);
	}

	// Handle scalar type brace initialization (C++11): int x = {10}; or int x{};
	// For scalar types, braced initializer should have exactly one element or be empty (value initialization)
	// Note: Template instantiations are stored as TypeCategory::UserDefined, so we need to check if it's a struct-like type
	bool is_struct_like_type = (type_specifier.category() == TypeCategory::Struct);
	const bool is_user_defined_category =
		type_specifier.category() == TypeCategory::UserDefined ||
		type_specifier.category() == TypeCategory::TypeAlias ||
		type_specifier.category() == TypeCategory::Template;
	if (!is_struct_like_type && is_user_defined_category) {
		TypeIndex type_index = type_specifier.type_index();
		if (const TypeInfo* type_info = tryGetTypeInfo(type_index); type_info && type_info->getStructInfo()) {
			is_struct_like_type = true;
		} else {
			StringHandle type_name_handle = type_specifier.token().handle();
			auto type_it = getTypesByNameMap().find(type_name_handle);
			if (type_it != getTypesByNameMap().end() && type_it->second && type_it->second->isStruct()) {
				is_struct_like_type = true;
			}
		}
	}
	// In template bodies, dependent UserDefined types (e.g., node_type, value_type) may not have
	// struct_info_ yet but could resolve to structs at instantiation time. Treat them as struct-like
	// to allow multi-element brace-init lists like: return { expr1, expr2 };
	if (!is_struct_like_type && is_user_defined_category &&
		((parsing_template_depth_ > 0) || !struct_parsing_context_stack_.empty())) {
		is_struct_like_type = true;
	}
	if (!is_struct_like_type) {
		// Check if this is an empty brace initializer: int x{};
		if (peek() == "}"_tok) {
			advance(); // consume '}'
			if (type_specifier.is_member_object_pointer_type()) {
				Token null_token(Token::Type::Keyword, "nullptr"sv, 0, 0, 0);
				return ParseResult::success(emplace_node<ExpressionNode>(
					NumericLiteralNode(null_token, 0ULL, TypeCategory::Nullptr,
						TypeQualifier::None, 64)));
			}

			// Create a zero literal of the appropriate type
			Token zero_token(Token::Type::Literal, "0"sv, 0, 0, 0);

			// Use 0.0 for floating point types, 0ULL for integral types
			if (type_specifier.category() == TypeCategory::Double || type_specifier.category() == TypeCategory::Float) {
				auto zero_expr = emplace_node<ExpressionNode>(
					NumericLiteralNode(zero_token, 0.0, type_specifier.type(), TypeQualifier::None, get_type_size_bits(type_specifier.category())));
				return ParseResult::success(zero_expr);
			} else {
				auto zero_expr = emplace_node<ExpressionNode>(
					NumericLiteralNode(zero_token, 0ULL, type_specifier.type(), TypeQualifier::None, get_type_size_bits(type_specifier.category())));
				return ParseResult::success(zero_expr);
			}
		}

		// Parse the single initializer expression with precedence > comma operator (precedence 1)
		// This prevents comma from being treated as an operator in initializer lists
		ParseResult init_expr_result = parse_expression(2, ExpressionContext::Normal);
		if (init_expr_result.is_error()) {
			return init_expr_result;
		}

		if (!init_expr_result.node().has_value()) {
			return ParseResult::error("Expected initializer expression", current_token_);
		}

		// For scalar types, only allow a single initializer (no comma)
		if (peek() == ","_tok) {
			return error(DiagnosticId::TooManyInitializers, current_token_, "Too many initializers for scalar type");
		}

		if (!consume("}"_tok)) {
			return ParseResult::error("Expected '}' to close brace initializer", current_token_);
		}

		// For scalar types, unwrap the expression from the brace initializer
		// Return the expression directly instead of an InitializerListNode
		return ParseResult::success(*init_expr_result.node());
	}

	TypeIndex type_index = type_specifier.type_index();
	const TypeInfo* type_info = tryGetTypeInfo(type_index);
	if (!type_info || !type_info->getStructInfo()) {
		const bool invalid_struct_type_index = !type_info;
		if (!(parsing_template_depth_ > 0) && struct_parsing_context_stack_.empty()) {
			return ParseResult::error(
				invalid_struct_type_index ? "Invalid struct type index" : "Type is not a struct",
				current_token_);
		}

		// Dependent/unresolved types may not have struct_info_ yet.
		// Parse as a generic initializer list (comma-separated expressions).
		std::vector<ASTNode> elements;
		ParseResult elements_result = parse_brace_initializer_clause_list(elements, nullptr, false);
		if (elements_result.is_error()) {
			return elements_result;
		}
		for (const ASTNode& element : elements) {
			init_list_ref.add_initializer(element);
		}
		if (!consume("}"_tok)) {
			return ParseResult::error("Expected '}' to close brace initializer", current_token_);
		}
		return ParseResult::success(init_list_node);
	}

	const StructTypeInfo& struct_info = *type_info->getStructInfo();

	auto init_list_type_result = is_initializer_list_type(type_specifier);
	if (init_list_type_result.has_value()) {
		std::vector<ASTNode> elements;
		ParseResult elements_result = parse_brace_initializer_clause_list(elements, nullptr, false);
		if (elements_result.is_error()) {
			return elements_result;
		}
		if (!consume("}"_tok)) {
			return ParseResult::error("Expected '}' to close brace initializer", current_token_);
		}

		auto element_type_spec = get_initializer_list_element_type_spec(type_specifier, brace_token);
		if (!element_type_spec.has_value()) {
			throw InternalError("Could not extract element type from std::initializer_list");
		}

		auto element_type_node = emplace_node<TypeSpecifierNode>(*element_type_spec);
		auto target_type_node = emplace_node<TypeSpecifierNode>(type_specifier);
		auto init_list_construction = emplace_node<ExpressionNode>(
			InitializerListConstructionNode(
				element_type_node,
				target_type_node,
				std::move(elements),
				brace_token));
		return ParseResult::success(init_list_construction);
	}

	// Check if this struct has an initializer_list constructor.
	// If so, create an initializer_list argument from the brace elements and pass that to the constructor.
	auto init_list_ctor = find_initializer_list_constructor(struct_info);
	if (init_list_ctor.has_value()) {
		std::vector<ASTNode> elements;
		ParseResult elements_result = parse_brace_initializer_clause_list(elements, nullptr, false);
		if (elements_result.is_error()) {
			return elements_result;
		}
		if (!consume("}"_tok)) {
			return ParseResult::error("Expected '}' to close brace initializer", current_token_);
		}

		const StructMemberFunction* ctor = init_list_ctor->first;
		ASTNode target_type_node;
		if (ctor && ctor->function_decl.is<ConstructorDeclarationNode>()) {
			const ConstructorDeclarationNode& ctor_decl = ctor->function_decl.as<ConstructorDeclarationNode>();
			if (!ctor_decl.parameter_nodes().empty()) {
				const ASTNode& param = ctor_decl.parameter_nodes()[0];
				if (param.is<DeclarationNode>()) {
					const DeclarationNode& param_decl = param.as<DeclarationNode>();
					{
						target_type_node = param_decl.type_node();
					}
				}
			}
		} else if (ctor && ctor->function_decl.is<FunctionDeclarationNode>()) {
			const FunctionDeclarationNode& func_decl = ctor->function_decl.as<FunctionDeclarationNode>();
			if (!func_decl.parameter_nodes().empty()) {
				const ASTNode& param = func_decl.parameter_nodes()[0];
				if (param.is<DeclarationNode>()) {
					const DeclarationNode& param_decl = param.as<DeclarationNode>();
					{
						target_type_node = param_decl.type_node();
					}
				}
			}
		}

		if (!target_type_node.has_value() || !target_type_node.is<TypeSpecifierNode>()) {
			return ParseResult::error("Could not determine initializer_list target type", brace_token);
		}

		const TypeSpecifierNode& target_type_spec = target_type_node.as<TypeSpecifierNode>();
		auto element_type_spec = get_initializer_list_element_type_spec(target_type_spec, brace_token);
		if (!element_type_spec.has_value()) {
			throw InternalError("Could not extract element type from std::initializer_list constructor parameter");
		}

		auto element_type_node = emplace_node<TypeSpecifierNode>(*element_type_spec);
		auto init_list_construction = emplace_node<ExpressionNode>(
			InitializerListConstructionNode(
				element_type_node,
				target_type_node,
				std::move(elements),
				brace_token));

		ChunkedVector<ASTNode> ctor_args;
		ctor_args.push_back(init_list_construction);
		auto type_spec_node = emplace_node<TypeSpecifierNode>(
			type_index.withCategory(TypeCategory::Struct),
			getStructTypeSizeBits(type_index),
			brace_token, CVQualifier::None, ReferenceQualifier::None);
		return ParseResult::success(
			emplace_node<ExpressionNode>(
				ConstructorCallNode(type_spec_node, std::move(ctor_args), brace_token)));
	}

	// Non-aggregates always use constructor overload resolution for list-init.
	// This handles patterns like:
	//   inline constexpr nullopt_t nullopt { nullopt_t::_Construct::_Token };
	//   Widget w{42};  // when Widget has a user-declared constructor
	if (!struct_info.isAggregate()) {
		// Must use constructor initialization here.
		// Parse all the brace elements first
		std::vector<ASTNode> elements;
		while (true) {
			// Check if we've reached the end of the initializer list
			if (peek() == "}"_tok) {
				break;
			}

			// Parse the initializer expression
			ParseResult init_expr_result = parse_expression(2, ExpressionContext::Normal);
			if (init_expr_result.is_error()) {
				return init_expr_result;
			}

			if (init_expr_result.node().has_value()) {
				elements.push_back(*init_expr_result.node());
			} else {
				return ParseResult::error("Expected initializer expression", current_token_);
			}

			// Check for comma or end of list
			if (peek() == ","_tok) {
				advance(); // consume the comma

				// Allow trailing comma before '}'
				if (peek() == "}"_tok) {
					break;
				}
			} else {
				// No comma, so we should be at the end
				break;
			}
		}

		if (!consume("}"_tok)) {
			return ParseResult::error("Expected '}' to close brace initializer", current_token_);
		}

		auto make_constructor_call = [&](std::vector<ASTNode>& parsed_elements) -> ParseResult {
			auto type_spec_node = emplace_node<TypeSpecifierNode>(
				type_index.withCategory(TypeCategory::Struct),
				getStructTypeSizeBits(type_index),
				brace_token, CVQualifier::None, ReferenceQualifier::None);

			ChunkedVector<ASTNode> ctor_args;
			for (auto& elem : parsed_elements) {
				ctor_args.push_back(std::move(elem));
			}

			return ParseResult::success(
				emplace_node<ExpressionNode>(
					ConstructorCallNode(type_spec_node, std::move(ctor_args), brace_token)));
		};

		// Semantic analysis owns overload selection and reports deleted or
		// non-matching constructors with the appropriate diagnostic.
		return make_constructor_call(elements);
	}

	// Parse comma-separated initializer expressions (positional or designated)
	bool has_designated = false; // Track if we've seen any designated initializers
	bool has_positional_initializer = false;
	size_t next_designated_member_index = 0;
	bool has_seen_pack_expansion = false; // True once a positional pack expansion is seen
	std::unordered_set<std::string_view> used_members; // Track which members have been initialized
	AggregateElements::ClauseCursor aggregate_cursor(struct_info);

	auto parse_nested_member_brace_initializer = [&](const StructMember& target_member) -> ParseResult {
		TypeSpecifierNode member_type_spec;
		bool have_member_type_spec = false;

		if (const TypeInfo* member_type_info = tryGetTypeInfo(target_member.type_index)) {
			if (is_struct_type(target_member.type_index.category())) {
				member_type_spec = TypeSpecifierNode(
					target_member.type_index.withCategory(member_type_info->resolvedType()),
					static_cast<int>(member_type_info->sizeInBits().value),
					Token(),
					CVQualifier::None,
					ReferenceQualifier::None);
			} else {
				member_type_spec = TypeSpecifierNode(
					target_member.memberType(),
					TypeQualifier::None,
					static_cast<int>(member_type_info->sizeInBits().value),
					Token(),
					CVQualifier::None);
				member_type_spec.set_type_index(target_member.type_index);
			}
			have_member_type_spec = true;
		} else if (target_member.type_index.category() != TypeCategory::Invalid) {
			member_type_spec = TypeSpecifierNode(
				target_member.memberType(),
				TypeQualifier::None,
				get_type_size_bits(target_member.memberType()),
				Token(),
				CVQualifier::None);
			have_member_type_spec = true;
		}

		if (!have_member_type_spec) {
			FLASH_LOG(Parser, Warning, "Could not determine member type for nested brace initializer, falling back to expression parsing");
			return parse_expression(2, ExpressionContext::Normal);
		}

		if (target_member.is_array) {
			member_type_spec.set_array_dimensions(target_member.array_dimensions);
		}

		FLASH_LOG(Parser, Debug, "Parsing nested brace initializer with member type spec");
		return parse_brace_initializer(member_type_spec);
	};

	auto element_accepts_whole_expression = [&](const AggregateElements::Element& element, const ASTNode& expression) {
		const std::optional<TypeSpecifierNode> expression_type = get_expression_type(expression);
		return expression_type.has_value() && AggregateInitialization::acceptsWholeExpression(element, *expression_type, expression);
	};
	auto parse_element_brace_initializer = [&](const AggregateElements::Element& element, AggregateElements::ClauseCursor& cursor) -> ParseResult {
		const size_t union_depth = anonymousUnionBraceDepth(cursor);
		size_t wrappers = 0;
		// The innermost remaining list initializes the selected variant. Any
		// explicitly braced enclosing unions each contain that one initializer.
		while (wrappers < union_depth && peek(1) == "{"_tok) {
			advance();
			++wrappers;
		}
		ParseResult result = parse_brace_initializer(AggregateElements::makeTypeSpecifier(element));
		if (result.is_error()) {
			return result;
		}
		for (size_t wrapper = 0; wrapper < wrappers; ++wrapper) {
			consume(","_tok);
			if (!consume("}"_tok)) {
				return error(DiagnosticId::TooManyInitializers, current_token_, "Too many initializers for anonymous union");
			}
		}
		if (wrappers < union_depth && result.node().has_value() && result.node()->is<InitializerListNode>()) {
			const InitializerListNode& list = result.node()->as<InitializerListNode>();
			if (list.size() == 1 && !list.is_designated(0) && !list.initializers().front().is<InitializerListNode>() &&
				element_accepts_whole_expression(element, list.initializers().front())) {
				return ParseResult::success(list.initializers().front());
			}
		}
		return result;
	};

	bool fast_path_handled = false;
	ParseResult fast_path_result = try_parse_simple_struct_brace_chain(struct_info, init_list_ref, fast_path_handled);
	if (fast_path_handled) {
		return fast_path_result;
	}

	while (true) {
		// Check if we've reached the end of the initializer list
		if (peek() == "}"_tok) {
			break;
		}

		// Check for designated initializer syntax: .member = value
		if (peek() == "."_tok) {
			if (has_positional_initializer || has_seen_pack_expansion) {
				context_.diagnostics().report(
					DiagnosticId::DesignatedInitializerAfterPositional,
					DiagnosticSeverity::Error,
					lexer_.getSourceLocation(current_token_),
					"Designated initializers cannot follow positional initializers",
					{});
				return ParseResult::error("Designated initializers cannot follow positional initializers", current_token_);
			}
			has_designated = true;
			advance(); // consume '.'

			// Parse member name
			if (!peek().is_identifier()) {
				return ParseResult::error("Expected member name after '.' in designated initializer", current_token_);
			}
			std::string_view member_name = peek_info().value();
			advance();

			FLASH_LOG(Parser, Debug, "Parsing designated initializer for member: ", member_name);

			// Validate member name exists in struct
			bool member_found = false;
			const StructMember* target_member = nullptr;
			size_t target_member_index = 0;
			for (size_t i = 0; i < struct_info.members.size(); ++i) {
				const auto& member = struct_info.members[i];
				if (member.getName() == StringTable::getOrInternStringHandle(member_name)) {
					member_found = true;
					target_member = &member;
					target_member_index = i;
					break;
				}
			}
			if (!member_found) {
				return ParseResult::error("Unknown member '" + std::string(member_name) + "' in designated initializer", current_token_);
			}

			// Check for duplicate member initialization
			if (used_members.count(member_name)) {
				return ParseResult::error("Member '" + std::string(member_name) + "' already initialized", current_token_);
			}
			if (target_member_index < next_designated_member_index) {
				context_.diagnostics().report(
					DiagnosticId::DesignatedInitializerOutOfOrder,
					DiagnosticSeverity::Error,
					lexer_.getSourceLocation(current_token_),
					"Designated initializers must appear in declaration order",
					{});
				return ParseResult::error("Designated initializers must appear in declaration order", current_token_);
			}
			used_members.insert(member_name);
			next_designated_member_index = target_member_index + 1;

			// Expect '='
			if (peek() != "="_tok) {
				return ParseResult::error("Expected '=' after member name in designated initializer", current_token_);
			}
			advance(); // consume '='

			// Check if the next token is a brace - if so, we need to parse it as a nested brace initializer
			ParseResult init_expr_result;
			if (peek() == "{"_tok) {
				FLASH_LOG(Parser, Debug, "Detected nested brace initializer for member: ", member_name);
				init_expr_result = parse_nested_member_brace_initializer(*target_member);
			} else {
				// Parse the initializer expression with precedence > comma operator (precedence 1)
				// This prevents comma from being treated as an operator in initializer lists
				FLASH_LOG(Parser, Debug, "Parsing simple expression initializer for member: ", member_name);
				init_expr_result = parse_expression(2, ExpressionContext::Normal);
			}
			if (init_expr_result.is_error()) {
				return init_expr_result;
			}

			// Add the designated initializer to the list
			if (init_expr_result.node().has_value()) {
				init_list_ref.add_designated_initializer(StringTable::getOrInternStringHandle(member_name), *init_expr_result.node());
			} else {
				return ParseResult::error("Expected initializer expression", current_token_);
			}
		} else {
			// Positional initializer
			if (has_designated) {
				return ParseResult::error("Positional initializers cannot follow designated initializers", current_token_);
			}
			has_positional_initializer = true;

			if (has_seen_pack_expansion) {
				// After a pack expansion: the current member position is unknown at
				// parse time (it depends on the pack's runtime arity). Parse
				// subsequent elements as plain expressions so they are recorded in
				// the InitializerListNode and placed in their correct positions
				// after template substitution expands the pack.
				ParseResult init_expr_result = parse_expression(2, ExpressionContext::Normal);
				if (init_expr_result.is_error()) {
					return init_expr_result;
				}
				if (!init_expr_result.node().has_value()) {
					return ParseResult::error("Expected initializer expression", current_token_);
				}
				ASTNode element_node = *init_expr_result.node();
				if (peek() == "..."_tok) {
					Token ellipsis_token = peek_info();
					advance();
					element_node = emplace_node<ExpressionNode>(PackExpansionExprNode(element_node, ellipsis_token));
				}
				init_list_ref.add_initializer(element_node);
			} else {
				const bool is_braced = peek() == "{"_tok;
				std::optional<AggregateElements::Element> element = aggregate_cursor.current();
				if (!element.has_value()) {
					return error(DiagnosticId::TooManyInitializers, current_token_, "Too many initializers for struct");
				}

				if (!is_braced && element->is_root_element && element->is_array && element->root_element.has_value() &&
					element->root_element->kind == AggregateElements::RootElementKind::Member) {
					auto [array_init_node, array_init_ref] = create_node_ref(InitializerListNode());
					const size_t target_member_index = element->root_element->index;
					AggregateElements::ClauseCursor array_cursor = aggregate_cursor;
					for (;;) {
						std::optional<AggregateElements::Element> array_element = array_cursor.current();
						if (!array_element.has_value() || !array_element->root_element.has_value() || array_element->root_element->index != target_member_index) {
							break;
						}

						const bool clause_is_braced = peek() == "{"_tok;
						ParseResult clause_result = clause_is_braced
							? parse_element_brace_initializer(*array_element, array_cursor)
							: parse_expression(2, ExpressionContext::Normal);
						if (clause_result.is_error()) {
							return clause_result;
						}
						if (!clause_result.node().has_value()) {
							return ParseResult::error("Expected initializer expression", current_token_);
						}
						ASTNode clause_node = *clause_result.node();
						auto array_clause_appertains = [&](const AggregateElements::Element& element) {
							return element_accepts_whole_expression(element, clause_node);
						};
						const AggregateInitialization::ClauseSettlement settlement =
							AggregateInitialization::settleClause(array_cursor, clause_is_braced, array_clause_appertains);
						if (!settlement.element.has_value()) {
							return error(DiagnosticId::TooManyInitializers, current_token_, "Too many initializers for struct");
						}
						array_init_ref.add_initializer(clause_node);
						if (peek() == ","_tok) {
							advance();
							if (peek() == "}"_tok) {
								break;
							}
						} else {
							break;
						}
					}
					init_list_ref.add_initializer(array_init_node);
					aggregate_cursor = std::move(array_cursor);
					continue;
				}

				ParseResult init_expr_result;
				if (is_braced) {
					init_expr_result = parse_element_brace_initializer(*element, aggregate_cursor);
				} else {
					init_expr_result = parse_expression(2, ExpressionContext::Normal);
				}
				if (init_expr_result.is_error()) {
					return init_expr_result;
				}
				if (!init_expr_result.node().has_value()) {
					return ParseResult::error("Expected initializer expression", current_token_);
				}

				ASTNode element_node = *init_expr_result.node();
				if (peek() == "..."_tok) {
					Token ellipsis_token = peek_info();
					advance();
					element_node = emplace_node<ExpressionNode>(PackExpansionExprNode(element_node, ellipsis_token));
					init_list_ref.add_initializer(element_node);
					has_seen_pack_expansion = true;
				} else {
					auto clause_appertains = [&](const AggregateElements::Element& current_element) {
						return element_accepts_whole_expression(current_element, element_node);
					};
					const AggregateInitialization::ClauseSettlement settlement =
						AggregateInitialization::settleClause(aggregate_cursor, is_braced, clause_appertains);
					if (!settlement.element.has_value()) {
						return error(DiagnosticId::TooManyInitializers, current_token_, "Too many initializers for struct");
					}
					init_list_ref.add_initializer(element_node);
				}
			}
		}

		// Check for comma or end of list
		if (peek() == ","_tok) {
			advance(); // consume the comma

			// Allow trailing comma before '}'
			if (peek() == "}"_tok) {
				break;
			}
		} else {
			// No comma, so we should be at the end
			break;
		}
	}

	if (!consume("}"_tok)) {
		return ParseResult::error("Expected '}' to close brace initializer", current_token_);
	}

	return ParseResult::success(init_list_node);
}

ParseResult Parser::parse_array_brace_initializer(const TypeSpecifierNode& type_specifier, const Token& root_brace_token) {
	struct ArrayContext {
		const TypeSpecifierNode* element_type_spec = nullptr;
		bool ordered_array_object = false;
		bool unknown_bound_array = false;
		std::optional<size_t> array_size;
		std::optional<size_t> flat_total_size;
		size_t element_count = 0;
		bool saw_scalar = false;
		InitializerListNode* init_list = nullptr;
	};

	ChunkedVector<TypeSpecifierNode, 4> element_type_specs;
	auto make_context = [&](const TypeSpecifierNode& spec) {
		ArrayContext context;
		context.ordered_array_object = orderedDeclaratorIsArrayObject(spec) && !spec.is_array();
		const bool has_unsized_outer_dimension = spec.has_unsized_outer_array_dimension();
		if (!has_unsized_outer_dimension) {
			// Missing canonical shape: outermost array extent while the element may still be dependent.
			context.array_size = spec.array_size();
		}
		// Missing canonical shape: array rank while the element may still be dependent.
		if (!has_unsized_outer_dimension && spec.array_dimension_count() > 1 && context.array_size.has_value()) {
			size_t total = 1;
			if (FrontendContext* active = FrontendContext::active()) {
				noteCanonicalShapeImport(active->canonicalTypes(), spec, CanonicalShapeSite::Parser_Statements_ArrayExtent);
			}
			std::vector<size_t> extent_storage;
			const std::span<const size_t> dimensions = copyRequiredArrayExtents(requireFrontendContext().canonicalTypes(), spec, extent_storage);
			for (size_t dimension : dimensions) {
				total *= dimension;
			}
			context.flat_total_size = total;
		}
		TypeSpecifierNode element_type_spec = spec;
		if (context.ordered_array_object) {
			const DeclaratorComponent& outer = spec.declarator_components().front();
			context.unknown_bound_array = outer.kind == DeclaratorComponentKind::UnknownBoundArray;
			if (outer.kind == DeclaratorComponentKind::Array && outer.payload != 0) {
				context.array_size = static_cast<size_t>(outer.payload);
			}
			element_type_spec.remove_outermost_ordered_declarator_component();
		} else if (has_unsized_outer_dimension) {
			element_type_spec.set_unsized_outer_array_dimension(false);
		} else if (spec.array_dimension_count() > 1) {
			// Missing canonical shape: array rank while the element may still be dependent.
			std::vector<size_t> extent_storage;
			const std::span<const size_t> dimensions = copyRequiredArrayExtents(requireFrontendContext().canonicalTypes(), spec, extent_storage);
			if (dimensions.size() <= 1) {
				throw InternalError("canonical array rank does not match the parsed rank");
			}
			std::vector<size_t> element_dimensions(dimensions.begin() + 1, dimensions.end());
			element_type_spec.set_array_dimensions(element_dimensions);
		} else {
			element_type_spec.set_array(false);
		}
		context.element_type_spec = &element_type_specs.emplace_back(std::move(element_type_spec));
		auto [node, ref] = create_node_ref(InitializerListNode());
		context.init_list = &ref;
		return context;
	};

	auto add_element_and_consume_comma = [&](ArrayContext& context, ASTNode element_node) {
		if (peek() == "..."_tok) {
			Token ellipsis_token = peek_info();
			advance();
			element_node = emplace_node<ExpressionNode>(PackExpansionExprNode(element_node, ellipsis_token));
		}
		context.init_list->add_initializer(element_node);
		context.element_count++;
		if (peek() == ","_tok) {
			advance();
			if (peek() == "}"_tok) {
				return true;
			}
			return true;
		}
		return peek() == "}"_tok;
	};

	FlashCpp::InlineVector<ArrayContext, FlashCpp::InlineVectorSpillFamily::AggregateInitialization, 2> contexts;
	contexts.push_back(make_context(type_specifier));

	while (!contexts.empty()) {
		ArrayContext& context = contexts.back();
		if (peek() == "}"_tok) {
			const bool ordered_array_object = context.ordered_array_object;
			const bool unknown_bound_array = context.unknown_bound_array;
			const size_t element_count = context.element_count;
			ASTNode completed = ASTNode(context.init_list);
			if (!consume("}"_tok)) {
				return ParseResult::error("Expected '}' to close brace initializer", current_token_);
			}
			contexts.pop_back();
			if (contexts.empty()) {
				if (ordered_array_object && element_count == 0 && unknown_bound_array) {
					return error(DiagnosticId::EmptyUnknownBoundArrayInitializer, root_brace_token,
						"An array of unknown bound requires at least one initializer clause");
				}
				return ParseResult::success(completed);
			}
			if (peek() == "..."_tok) {
				Token ellipsis_token = peek_info();
				advance();
				completed = emplace_node<ExpressionNode>(PackExpansionExprNode(completed, ellipsis_token));
			}
			ArrayContext& parent = contexts.back();
			parent.init_list->add_initializer(completed);
			parent.element_count++;
			if (peek() == ","_tok) {
				advance();
				continue;
			}
			if (peek() != "}"_tok) {
				return ParseResult::error("Expected ',' or '}' after initializer", current_token_);
			}
			continue;
		}

		if (context.array_size.has_value()) {
			if (context.flat_total_size.has_value() && peek() != "{"_tok) {
				context.saw_scalar = true;
			}
			const size_t limit = (context.flat_total_size.has_value() && context.saw_scalar)
									 ? *context.flat_total_size
									 : *context.array_size;
			if (context.element_count >= limit) {
				return error(DiagnosticId::TooManyInitializers, current_token_, "Too many initializers for array");
			}
		}

		if (peek() == "{"_tok) {
			const bool nested_array =
				context.element_type_spec->is_array() ||
				orderedDeclaratorIsArrayObject(*context.element_type_spec);
			if (nested_array) {
				advance();
				contexts.push_back(make_context(*context.element_type_spec));
				continue;
			}
			ParseResult nested = parse_brace_initializer(*context.element_type_spec);
			if (nested.is_error()) {
				return nested;
			}
			if (!nested.node().has_value()) {
				return ParseResult::error("Expected initializer expression", current_token_);
			}
			if (!add_element_and_consume_comma(context, *nested.node())) {
				return ParseResult::error("Expected ',' or '}' after initializer", current_token_);
			}
			continue;
		}

		ParseResult expression = parse_expression(2, ExpressionContext::Normal);
		if (expression.is_error()) {
			return expression;
		}
		if (!expression.node().has_value()) {
			return ParseResult::error("Expected initializer expression", current_token_);
		}
		if (!add_element_and_consume_comma(context, *expression.node())) {
			return ParseResult::error("Expected ',' or '}' after initializer", current_token_);
		}
	}

	return ParseResult::error("Expected '}' to close brace initializer", current_token_);
}

bool Parser::try_apply_deduction_guides(TypeSpecifierNode& type_specifier, const InitializerListNode& init_list) {
	if (init_list.has_any_designated()) {
		return false;
	}

	// CTAD only applies to unresolved template class names, not already-instantiated structs.
	// When explicit template args are provided (e.g., Processor<char>), the type has a valid
	// type_index_ from template instantiation, so CTAD should not override it.
	if (!is_struct_type(type_specifier.category())) {
		return false;
	}

	std::string_view class_name = type_specifier.token().value();
	if (class_name.empty()) {
		return false;
	}

	// Explicit template arguments already instantiate the class type (e.g. Processor<char>),
	// so CTAD should only run for the unresolved primary template name (e.g. Box b{42}).
	if (const TypeInfo* type_info = tryGetTypeInfo(type_specifier.type_index());
		type_info && type_info->isTemplateInstantiation()) {
		return false;
	}

	auto template_opt = gTemplateRegistry.lookupTemplate(class_name);
	if (!template_opt.has_value()) {
		return false;
	}

	// Get argument types from the initializer list
	std::vector<TypeSpecifierNode> argument_types;
	argument_types.reserve(init_list.initializers().size());
	for (const auto& arg_expr : init_list.initializers()) {
		auto arg_type_opt = get_expression_type(arg_expr);
		if (!arg_type_opt.has_value()) {
			return false;
		}
		argument_types.push_back(*arg_type_opt);
	}

	auto attempt_ctad_candidate = [&](auto&& attempt) -> bool {
		FrontendContext* context = frontendContext();
		if (context == nullptr) {
			return attempt();
		}
		ScopedParserCheckpointDeferral checkpoint_deferral(*this);
		FrontendScratchTransaction transaction = context->beginScratchTransaction();
		ScopedParserCheckpointSuppression checkpoint_suppression(*this);
		const uint64_t required_before = required_default_arg_publication_count_;
		const bool success = attempt();
		const bool required_effects = required_default_arg_publication_count_ != required_before;
		checkpoint_suppression.suppress();
		if (success || required_effects) {
			transaction.commit();
		} else {
			transaction.rollback();
		}
		return success;
	};

	// Try explicit deduction guides first
	auto guide_nodes = gTemplateRegistry.lookup_deduction_guides(class_name);
	if (!guide_nodes.empty()) {
		for (const auto& guide_node : guide_nodes) {
			if (!guide_node.is<DeductionGuideNode>()) {
				continue;
			}
			const auto& guide = guide_node.as<DeductionGuideNode>();
			if (attempt_ctad_candidate([&]() {
				std::vector<TemplateTypeArg> deduced_args;
				if (!deduce_template_arguments_from_guide(guide, argument_types, deduced_args)) {
					return false;
				}
				return instantiate_deduced_template(class_name, deduced_args, type_specifier);
			})) {
				return true;
			}
		}
	}

	// Implicit CTAD: deduce template arguments from constructor parameters
	if (!template_opt->is<TemplateClassDeclarationNode>()) {
		return false;
	}
	const auto& template_class = template_opt->as<TemplateClassDeclarationNode>();
	const auto& template_params = template_class.template_parameters();
	const auto& struct_decl = template_class.class_decl_node();

	// Build template parameter name set for matching
	std::unordered_map<std::string_view, size_t> tparam_name_to_index;
	for (size_t i = 0; i < template_params.size(); ++i) {
		if (const TemplateParameterNode* tparam = tryGetTemplateParameterNode(template_params[i]);
			tparam != nullptr && tparam->kind() == TemplateParameterKind::Type) {
			tparam_name_to_index[tparam->name()] = i;
		}
	}

	// Try each constructor to deduce template arguments
	for (const auto& member_func : struct_decl.member_functions()) {
		if (!member_func.is_constructor)
			continue;

		// Get parameter nodes from either ConstructorDeclarationNode or FunctionDeclarationNode
		std::span<const ASTNode> params;
		if (member_func.function_declaration.is<ConstructorDeclarationNode>()) {
			params = member_func.function_declaration.as<ConstructorDeclarationNode>().parameter_nodes();
		} else if (member_func.function_declaration.is<FunctionDeclarationNode>()) {
			params = member_func.function_declaration.as<FunctionDeclarationNode>().parameter_nodes();
		} else {
			continue;
		}

		if (params.size() != argument_types.size())
			continue;

		if (attempt_ctad_candidate([&]() -> bool {
			// Use the shared deduction service for implicit CTAD constructor
			// candidates.  It computes viability and template arguments only; class
			// materialization remains below in instantiate_deduced_template after a
			// candidate succeeds.
			if (auto deduction_candidate = deduceTemplateCandidateViability(template_params, params, argument_types, NamespaceHandle{}, 0)) {
				if (instantiate_deduced_template(class_name, deduction_candidate->template_args, type_specifier)) {
					return true;
				}
			}

			// Try to deduce template arguments from constructor parameter types
			std::vector<TemplateTypeArg> deduced_args(template_params.size());
			std::vector<bool> deduced(template_params.size(), false);
			bool match = true;

			for (size_t i = 0; i < params.size() && match; ++i) {
				if (!params[i].is<DeclarationNode>()) {
					match = false;
					break;
				}
				const auto& param_decl = params[i].as<DeclarationNode>();
				ASTNode param_type_node = param_decl.type_node();
				if (!param_type_node.is<TypeSpecifierNode>()) {
					match = false;
					break;
				}
				const auto& param_type = param_type_node.as<TypeSpecifierNode>();
				std::string_view param_type_name = param_type.token().value();

				auto tparam_it = tparam_name_to_index.find(param_type_name);
				if (tparam_it != tparam_name_to_index.end()) {
					size_t idx = tparam_it->second;
					deduced_args[idx] = TemplateTypeArg(argument_types[i]);
					deduced[idx] = true;
				}
			}

			if (!match) {
				return false;
			}

			// Check all template type params were deduced
			bool all_deduced = true;
			for (size_t i = 0; i < template_params.size(); ++i) {
				const TemplateParameterNode* tparam = tryGetTemplateParameterNode(template_params[i]);
				if (tparam != nullptr && tparam_name_to_index.count(tparam->name()) > 0 && !deduced[i]) {
					all_deduced = false;
					break;
				}
			}
			if (!all_deduced) {
				return false;
			}

			return instantiate_deduced_template(class_name, deduced_args, type_specifier);
		})) {
			return true;
		}
	}

	return false;
}

bool Parser::deduce_template_arguments_from_guide(const DeductionGuideNode& guide,
												  std::span<const TypeSpecifierNode> argument_types,
												  std::vector<TemplateTypeArg>& out_template_args) const {
	if (guide.guide_parameters().size() != argument_types.size()) {
		return false;
	}

	std::unordered_map<std::string_view, const TemplateParameterNode*> template_params;
	for (const auto& param_node : guide.template_parameters()) {
		const auto& tparam = param_node;
		if (tparam.kind() == TemplateParameterKind::Type) {
			template_params.emplace(tparam.name(), &tparam);
		}
	}

	std::unordered_map<std::string_view, TypeSpecifierNode> bindings;
	for (size_t i = 0; i < guide.guide_parameters().size(); ++i) {
		const auto& arg_type = argument_types[i];
		if (!match_template_parameter_type(guide.guide_parameters()[i], arg_type, template_params, bindings)) {
			return false;
		}
	}

	out_template_args.clear();
	out_template_args.reserve(guide.deduced_template_args().size());
	for (const ASTNode& rhs_node : guide.deduced_template_args()) {
		if (!rhs_node.is<TypeSpecifierNode>()) {
			return false;
		}
		const auto& rhs_type = rhs_node.as<TypeSpecifierNode>();
		auto placeholder = extract_template_param_name(rhs_type, template_params);
		if (placeholder.has_value()) {
			auto binding_it = bindings.find(*placeholder);
			if (binding_it == bindings.end()) {
				return false;
			}
			out_template_args.emplace_back(binding_it->second);
			continue;
		}

		out_template_args.emplace_back(rhs_type);
	}

	if (!out_template_args.empty()) {
		// Shape-only context: deduction guides participate in overload/candidate
		// formation and must not materialize the class until the caller commits to
		// the selected guide.
		TemplateArgumentVector context_args;
		context_args.reserve(out_template_args.size());
		for (const TemplateTypeArg& arg : out_template_args) {
			context_args.push_back(arg);
		}
		TemplateInstantiationContext guide_context = buildTemplateInstantiationContext(
			guide.template_parameters(),
			std::span<const TemplateTypeArg>(context_args.data(), context_args.size()),
			nullptr,
			TemplateSubstitutionFailurePolicy::ShapeOnly);
		(void)guide_context;
	}

	return !out_template_args.empty();
}

bool Parser::match_template_parameter_type(TypeSpecifierNode param_type,
										   TypeSpecifierNode argument_type,
										   const std::unordered_map<std::string_view, const TemplateParameterNode*>& template_params,
										   std::unordered_map<std::string_view, TypeSpecifierNode>& bindings) const {
	auto bind_placeholder = [&](std::string_view name, const TypeSpecifierNode& deduced_type) {
		auto [it, inserted] = bindings.emplace(name, deduced_type);
		if (!inserted && !types_equivalent(it->second, deduced_type)) {
			return false;
		}
		return true;
	};

	if (param_type.is_reference()) {
		bool requires_rvalue = param_type.is_rvalue_reference();
		if (requires_rvalue && argument_type.is_reference() && !argument_type.is_rvalue_reference()) {
			return false;
		}
		param_type.set_reference_qualifier(ReferenceQualifier::None);
		if (argument_type.is_reference()) {
			argument_type.set_reference_qualifier(ReferenceQualifier::None);
		}
	}

	while (param_type.pointer_depth() > 0) {
		if (argument_type.pointer_depth() == 0) {
			return false;
		}
		const auto& param_level = param_type.pointer_levels().back();
		const auto& arg_level = argument_type.pointer_levels().back();
		if (param_level.cv_qualifier != arg_level.cv_qualifier) {
			return false;
		}
		param_type.remove_pointer_level();
		argument_type.remove_pointer_level();
	}

	auto placeholder = extract_template_param_name(param_type, template_params);
	if (placeholder.has_value()) {
		return bind_placeholder(*placeholder, argument_type);
	}

	return types_equivalent(param_type, argument_type);
}

std::optional<std::string_view> Parser::extract_template_param_name(const TypeSpecifierNode& type_spec,
																	const std::unordered_map<std::string_view, const TemplateParameterNode*>& template_params) const {
	if (!template_params.empty()) {
		std::string_view token_name = type_spec.token().value();
		if (!token_name.empty()) {
			auto it = template_params.find(token_name);
			if (it != template_params.end()) {
				return it->first;
			}
		}
	}

	if (const TypeInfo* type_info = tryGetTypeInfo(type_spec.type_index())) {
		std::string_view type_name = StringTable::getStringView(type_info->name());
		auto it = template_params.find(type_name);
		if (it != template_params.end()) {
			return it->first;
		}
	}

	return std::nullopt;
}

bool Parser::types_equivalent(const TypeSpecifierNode& lhs, const TypeSpecifierNode& rhs) const {
	if (lhs.type() != rhs.type())
		return false;
	if (lhs.type_index() != rhs.type_index())
		return false;
	if (lhs.cv_qualifier() != rhs.cv_qualifier())
		return false;
	if (lhs.pointer_depth() != rhs.pointer_depth())
		return false;
	if (lhs.is_reference() != rhs.is_reference())
		return false;
	if (lhs.is_rvalue_reference() != rhs.is_rvalue_reference())
		return false;

	const auto& lhs_levels = lhs.pointer_levels();
	const auto& rhs_levels = rhs.pointer_levels();
	for (size_t i = 0; i < lhs_levels.size(); ++i) {
		if (lhs_levels[i].cv_qualifier != rhs_levels[i].cv_qualifier) {
			return false;
		}
	}

	return true;
}

bool Parser::instantiate_deduced_template(std::string_view class_name,
										  std::span<const TemplateTypeArg> template_args,
										  TypeSpecifierNode& type_specifier) {
	if (template_args.empty()) {
		return false;
	}

	auto instance = try_instantiate_class_template(class_name, template_args, false);
	if (instance.declaration) {
		registerAndNormalizeLateMaterializedTopLevelNode(*instance.declaration);
	}
	const TypeInfo* struct_type_info = instance.typeInfo();
	if (struct_type_info == nullptr || !struct_type_info->isStruct()) {
		return false;
	}
	int size_bits = 0;
	if (const StructTypeInfo* struct_info = struct_type_info->getStructInfo()) {
		size_bits = static_cast<int>(struct_info->sizeInBits().value);
	}

	TypeSpecifierNode resolved(struct_type_info->type_index_.withCategory(TypeCategory::Struct), size_bits, type_specifier.token(), type_specifier.cv_qualifier(), ReferenceQualifier::None);
	resolved.copy_indirection_from(type_specifier);
	type_specifier = resolved;
	return true;
}
