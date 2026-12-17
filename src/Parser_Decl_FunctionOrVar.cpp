#include "Parser.h"
#include "ConstExprEvaluator.h"
#include "DeclarationBuilder.h"
#include "FrontendContext.h"
#include "MigrationStats.h"
#include "NameMangling.h"
#include "OverloadResolution.h"
#include "TypeTraitEvaluator.h"

// A namespace-scope out-of-line static data-member definition must describe the
// same object type as the in-class declaration. Compare the published canonical
// type when both sides support it; otherwise fall back to the flat declarator
// shape that the legacy representation exposes.
bool Parser::staticMemberDefinitionTypeMatches(const StructStaticMember& member, DeclarationNode& definition_decl, bool definition_is_constexpr) {
	const TypeSpecifierNode& definition_type = definition_decl.type_specifier_node();
	CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
	TypeSpecifierNode definition_type_copy = definition_type;
	if (definition_is_constexpr) {
		definition_type_copy.add_cv_qualifier(CVQualifier::Const);
	}
	const std::optional<TypeId> definition_type_id = tryImportSupportedCanonical(canonical_types, definition_type_copy);
	const bool definition_has_unknown_array_bound = definition_decl.is_unsized_array() || definition_type.has_unsized_outer_array_dimension();
	if (!definition_has_unknown_array_bound && member.canonical_type_id && definition_type_id.has_value()) {
		TypeSpecifierNode member_type = materializeStaticMemberTypeSpecifier(canonical_types, member, definition_decl.identifier_token());
		const std::optional<TypeId> member_type_id = tryImportSupportedCanonical(canonical_types, member_type);
		if (member_type_id.has_value()) {
			return *member_type_id == *definition_type_id;
		}
	}

	const bool definition_is_array = definition_decl.owns_inline_array_storage() || definition_type.is_array_object();
	if (member.is_array != definition_is_array) {
		return false;
	}
	CVQualifier definition_cv = definition_type.cv_qualifier();
	if (definition_is_constexpr) {
		// [dcl.constexpr]/9: a constexpr variable is implicitly const even when
		// the out-of-line definition does not repeat the qualifier.
		definition_cv |= CVQualifier::Const;
	}
	if (member.cv_qualifier != definition_cv || member.reference_qualifier != definition_type.reference_qualifier()) {
		return false;
	}
	if (member.pointer_depth != static_cast<int>(definition_type.runtime_pointer_depth())) {
		return false;
	}
	if (member.memberType() == TypeCategory::Struct || member.memberType() == TypeCategory::UserDefined) {
		const TypeIndex definition_type_index = definition_type.type_index();
		if (member.type_index.is_valid() && definition_type_index.is_valid() && member.type_index != definition_type_index) {
			return false;
		}
	}
	return member.memberType() == definition_type.type();
}

ParseResult Parser::duplicateVariableDeclarationError(const Token& identifier_token) {
	return error(DiagnosticId::DuplicateDeclaration, identifier_token,
		"Redefined symbol with different value");
}

bool Parser::isReachableVirtualBaseInitializer(const StructTypeInfo* struct_info, std::string_view candidate_name) const {
	if (!struct_info) {
		return false;
	}

	for (const auto& base : struct_info->base_classes) {
		if (base.is_virtual && base.name == candidate_name) {
			return true;
		}
		if (base.is_virtual) {
			continue;
		}
		if (const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index)) {
			if (isReachableVirtualBaseInitializer(base_type_info->getStructInfo(), candidate_name)) {
				return true;
			}
		}
	}

	return false;
}

StringHandle Parser::resolveAliasBaseInitializerName(
	const StructTypeInfo* struct_info,
	StringHandle candidate_name,
	TypeIndex owner_type_index) {
	if (struct_info == nullptr || !candidate_name.isValid() || !owner_type_index.is_valid()) {
		return {};
	}

	const TypeInfo* owner_type_info = tryGetTypeInfo(owner_type_index);
	if (owner_type_info == nullptr) {
		return {};
	}

	const TypeInfo* alias_type_info = lookup_inherited_type_alias(
		owner_type_info->name(),
		candidate_name);
	if (alias_type_info == nullptr || !alias_type_info->isTypeAlias()) {
		return {};
	}

	const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(
		alias_type_info->registeredTypeIndex().withCategory(alias_type_info->typeEnum()));
	if (!resolved_alias.type_index.is_valid()) {
		return {};
	}

	auto canonical_type_index = [](TypeIndex type_index) {
		const ResolvedAliasTypeInfo resolved = resolveAliasTypeInfo(type_index);
		return resolved.type_index.is_valid() ? resolved.type_index : type_index;
	};
	const TypeIndex canonical_alias_index = canonical_type_index(resolved_alias.type_index);

	for (const auto& base : struct_info->base_classes) {
		const TypeIndex canonical_base_index = canonical_type_index(base.type_index);
		if (canonical_alias_index.is_valid() && canonical_base_index.is_valid() &&
			canonical_alias_index.index() == canonical_base_index.index() &&
			canonical_alias_index.category() == canonical_base_index.category()) {
			return StringTable::getOrInternStringHandle(base.name);
		}
	}

	return {};
}

// Consumes the constructor/destructor prefix at the current position:
//   ClassName [<...>] :: [~]                 (advances past these tokens)
// and checks that the next token is ClassName followed by (.
// Returns {detected=true, is_destructor} if the full pattern matches.
// On success, the token position is left just before the second ClassName
// (i.e., after :: or after ~), so the caller can consume it.
// On failure (detected=false), the token position is UNSPECIFIED — the
// caller must save/restore if it needs to backtrack.
Parser::ConstructorLookaheadResult Parser::consume_constructor_or_destructor_prefix(std::string_view class_name) {
	if (!peek().is_identifier() || peek_info().value() != class_name) {
		return {};
	}

	advance();  // consume class name

	// Skip template arguments if present: ClassName<...>::...
	if (peek() == "<"_tok) {
		skip_template_arguments();
	}

	ConstructorLookaheadResult result;

	if (peek() == "::"_tok) {
		advance();  // consume ::

		if (peek() == "~"_tok) {
			result.is_destructor = true;
			advance();  // consume ~
		}

		// Check if next identifier matches the class name and is followed by (
		if (!peek().is_eof() && peek_info().type() == Token::Type::Identifier &&
			peek_info().value() == class_name) {
			SaveHandle peek_ahead = save_token_position();
			advance();  // tentatively consume second identifier
			if (peek() == "("_tok) {
				result.detected = true;
			}
			restore_token_position(peek_ahead);	// leave position before second ClassName
		}
	}

	return result;
}

// Pure lookahead wrapper: checks for the constructor/destructor pattern
// without side effects. Token position is always restored.
Parser::ConstructorLookaheadResult Parser::lookahead_constructor_or_destructor(std::string_view class_name) {
	SaveHandle saved = save_token_position();
	auto result = consume_constructor_or_destructor_prefix(class_name);
	restore_token_position(saved);
	return result;
}

ParseResult Parser::parse_declaration_or_function_definition() {
	ScopedTokenPosition saved_position(*this);

	FLASH_LOG(Parser, Debug, "parse_declaration_or_function_definition: Starting, current token: ", !peek().is_eof() ? std::string(peek_info().value()) : "N/A");

	// Phase 1 Consolidation: Use shared specifier parsing helper
	FlashCpp::DeclarationSpecifiers specs = parse_declaration_specifiers();
	const bool saved_parsing_extern_declaration = parsing_extern_declaration_;
	parsing_extern_declaration_ = specs.storage_class == StorageClass::Extern;
	ScopeGuard restore_parsing_extern_declaration([&]() {
		parsing_extern_declaration_ = saved_parsing_extern_declaration;
	});

	// Extract values for backward compatibility (will be removed in later phases)
	bool is_constexpr = specs.is_constexpr();
	bool is_constinit = specs.is_constinit();
	bool is_consteval = specs.is_consteval();
	bool is_inline = specs.is_inline;

	// Create AttributeInfo for backward compatibility with existing code paths
	AttributeInfo attr_info;
	attr_info.linkage = specs.linkage;
	attr_info.calling_convention = specs.calling_convention;

	// Check for inline/constexpr struct/class/union *definition* pattern:
	//   inline constexpr struct Name { ... } variable = {};
	// Do NOT take this path for elaborated-type variable declarations:
	//   struct Point p1 = { 10, 20 };
	// Those must go through parse_type_and_name() so an existing StructTypeInfo
	// is not replaced by createStructInfo() mid-declaration.
	if (peek().is_keyword() &&
		(peek() == "struct"_tok || peek() == "class"_tok || peek() == "union"_tok) &&
		specs.cv_qualifier == CVQualifier::None &&
		!looks_like_elaborated_type_variable_declaration()) {
		// Delegate to struct parsing which will handle the full definition
		// and any trailing variable declarations.
		auto result = parse_struct_declaration_with_specs(is_constexpr, is_inline);
		if (!result.is_error()) {
			// Successfully parsed struct, propagate the result
			return saved_position.propagate(std::move(result));
		}
		// If struct parsing fails, fall through to normal parsing
	}

	// Check for out-of-line constructor/destructor pattern: ClassName::ClassName(...) or ClassName::~ClassName()
	// These have no return type, so we need to detect them before parse_type_and_name()
	if (peek().is_identifier()) {
		std::string_view first_id = peek_info().value();

		// Build fully qualified name using current namespace and buildQualifiedNameFromHandle
		NamespaceHandle current_namespace_handle = gSymbolTable.get_current_namespace_handle();
		std::string_view qualified_class_name = current_namespace_handle.isGlobal()
													? first_id
													: buildQualifiedNameFromHandle(current_namespace_handle, first_id);

		// Try to find the class, first with qualified name, then unqualified. An
		// anonymous namespace has an empty name component, so its qualified
		// spelling is `::Name`; the unqualified lookup is what resolves it. The
		// name that resolved is the one the out-of-line definition must use.
		std::string_view resolved_class_name = qualified_class_name;
		auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(qualified_class_name));
		if (type_it == getTypesByNameMap().end()) {
			resolved_class_name = first_id;
			type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(first_id));
		}

		if (type_it != getTypesByNameMap().end() && type_it->second->isStruct()) {
			auto ctor_result = lookahead_constructor_or_destructor(first_id);
			if (ctor_result.detected) {
				if (specs.cv_qualifier != CVQualifier::None) {
					return ParseResult::error(
						"Constructors and destructors cannot have a cv-qualified return type",
						peek_info());
				}
				return saved_position.propagate(parse_out_of_line_constructor_or_destructor(resolved_class_name, ctor_result.is_destructor, specs));
			}
		}
	}

	// Parse the type specifier and identifier (name)
	// This will also extract any calling convention that appears after the type
	SaveHandle declaration_start = save_token_position();
	FLASH_LOG(Parser, Debug, "parse_declaration_or_function_definition: About to parse type_and_name, current token: ", !peek().is_eof() ? std::string(peek_info().value()) : "N/A");
	ParseResult type_and_name_result = parse_type_and_name(specs.cv_qualifier);
	if (type_and_name_result.is_error()) {
		discard_saved_token(declaration_start);
		FLASH_LOG(Parser, Debug, "parse_declaration_or_function_definition: parse_type_and_name failed: ", type_and_name_result.error_message());
		return type_and_name_result;
	}
	const CallingConvention declarator_calling_convention = last_calling_convention_;

	FLASH_LOG_FORMAT(Parser, Debug, "parse_declaration_or_function_definition: parse_type_and_name succeeded. current_token={}, peek={}",
					 std::string(current_token_.value()),
					 !peek().is_eof() ? std::string(peek_info().value()) : "N/A");

	// Handle structured bindings (e.g., auto [a, b] = expr;)
	// parse_type_and_name may return a StructuredBindingNode instead of a DeclarationNode
	if (type_and_name_result.node().has_value() && type_and_name_result.node()->is<StructuredBindingNode>()) {
		// Validate: structured bindings cannot have storage class specifiers
		if (specs.storage_class != StorageClass::None || specs.is_thread_local) {
			discard_saved_token(declaration_start);
			context_.diagnostics().report(
				DiagnosticId::StructuredBindingStorageClass,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(current_token_),
				"Structured bindings cannot have storage class specifiers (static, extern, etc.)",
				{});
			return ParseResult::error("Structured bindings cannot have storage class specifiers (static, extern, etc.)", current_token_);
		}
		if (is_constexpr) {
			discard_saved_token(declaration_start);
			return ParseResult::error("Structured bindings cannot be constexpr", current_token_);
		}
		if (is_constinit) {
			discard_saved_token(declaration_start);
			return ParseResult::error("Structured bindings cannot be constinit", current_token_);
		}
		discard_saved_token(declaration_start);
		return saved_position.success(type_and_name_result.node().value());
	}

	FunctionDeclarationNode* preparsed_function_decl = nullptr;
	if (type_and_name_result.node().has_value() && type_and_name_result.node()->is<FunctionDeclarationNode>()) {
		preparsed_function_decl = &type_and_name_result.node()->as<FunctionDeclarationNode>();
	}

	// Check for out-of-line member function definition: ClassName::functionName(...)
	// Pattern: ReturnType ClassName::functionName(...) { ... }
	// Also handles template specializations: ReturnType ClassName<Args>::functionName(...) { ... }
	DeclarationNode& decl_node = preparsed_function_decl ? preparsed_function_decl->decl_node() : as<DeclarationNode>(type_and_name_result);
	FLASH_LOG_FORMAT(Parser, Debug, "parse_declaration_or_function_definition: Got decl_node, identifier={}. About to check for '::', current_token={}, peek={}",
					 std::string(decl_node.identifier_token().value()),
					 std::string(current_token_.value()),
					 !peek().is_eof() ? std::string(peek_info().value()) : "N/A");

	// Handle out-of-line member function for template specialization: ClassName<Args>::func(...)
	// After parse_type_and_name parsed "bool ctype", next token is "<" for "ctype<char>::is(...)"
	if (peek() == "<"_tok) {
		std::string_view base_name = decl_node.identifier_token().value();
		// Try to parse <Args>:: pattern for template specialization out-of-line definitions
		// Save position and try: <Args>::func(...)
		SaveHandle spec_pos = save_token_position();
		auto template_args_opt = parse_explicit_template_arguments();
		if (template_args_opt.has_value() && peek() == "::"_tok) {
			StringHandle fallback_name_handle{};
			std::string_view fallback_name;
			NamespaceHandle current_namespace_handle = gSymbolTable.get_current_namespace_handle();
			if (!current_namespace_handle.isGlobal()) {
				fallback_name_handle = gNamespaceRegistry.buildQualifiedIdentifier(
					current_namespace_handle,
					StringTable::getOrInternStringHandle(base_name));
				fallback_name = StringTable::getStringView(fallback_name_handle);
			}

			AliasTemplateMaterializationResult materialized_owner =
				materializePrimaryTemplateOwnerForLookup(
					base_name,
					fallback_name,
					*template_args_opt);
			FLASH_LOG(Parser,
					  Debug,
					  "Out-of-line template spec: base=",
					  base_name,
					  " instantiated=",
					  materialized_owner.instantiated_name);
			if (materialized_owner.resolved_type_info != nullptr &&
				materialized_owner.resolved_type_info->isStruct()) {
				FLASH_LOG(Parser,
						  Debug,
						  "Out-of-line template spec: found type for ",
						  materialized_owner.instantiated_name);
				// Update decl_node's identifier to be the instantiated name
				Token inst_token(Token::Type::Identifier,
								 materialized_owner.instantiated_name,
								 decl_node.identifier_token().line(), decl_node.identifier_token().column(),
								 decl_node.identifier_token().file_index());
				decl_node.set_identifier_token(inst_token);
				discard_saved_token(spec_pos);
				// Fall through to the normal :: handling below
			} else {
				FLASH_LOG(Parser,
						  Debug,
						  "Out-of-line template spec: type NOT found for ",
						  materialized_owner.instantiated_name);
				// Instantiated type not found, restore
				restore_token_position(spec_pos);
			}
		} else {
			// Not a template specialization followed by ::, restore
			restore_token_position(spec_pos);
		}
	}

	const bool has_qualified_declarator_owner =
		decl_node.has_qualified_declarator_owner();
	if (has_qualified_declarator_owner || peek() == "::"_tok) {
		discard_saved_token(declaration_start);
		StringHandle class_name;
		Token function_name_token;
		// The innermost parsed owner segment is the best source location for an
		// unknown or non-class owner; the structural declarator path only keeps
		// the owner spelling, so it falls back to the declarator-id token.
		Token class_error_token = decl_node.identifier_token();
		[[maybe_unused]] bool is_operator = false;

		if (has_qualified_declarator_owner) {
			class_name = decl_node.qualified_declarator_owner();
			function_name_token = decl_node.identifier_token();
		} else if (peek() == "::"_tok) {
			// Parse the nested-name-specifier once: the segments supply the owner
			// lookup key and the terminal token is the member name. The helper
			// handles identifier chains, `template` disambiguators, and template-id
			// owners such as `N::S<int>::data`.
			NestedNameSpecifierParse parsed = parseNestedNameSpecifier(decl_node.identifier_token(), NestedNameSyntaxNodes::Skip);
			class_name = resolveNestedNameSpecifierOwner(parsed);
			decl_node.set_qualified_declarator_owner_id(resolveDeclaratorOwnerId(class_name));
			if (!parsed.segments.empty()) {
				class_error_token = parsed.segments.back().identifier;
			}
			if (parsed.has_terminal) {
				function_name_token = parsed.terminal;
			} else if (peek() == "operator"_tok) {
				// Out-of-line operator definition: ClassName::operator=(...) etc.
				is_operator = true;
				function_name_token = peek_info();
				advance();	// consume 'operator'

				// Consume the operator symbol (=, ==, !=, <<, >>, etc.)
				if (peek().is_eof()) {
					return error(DiagnosticId::OutOfLineDefinitionMalformedTarget, function_name_token,
						"Expected an operator symbol after 'operator' in an out-of-line definition");
				}

				// Build the full operator name using StringBuilder
				StringBuilder operator_builder;
				operator_builder.append("operator");
				std::string_view op = peek_info().value();
				operator_builder.append(op);
				advance();

				// Handle multi-character operators like >>=, <<=, etc.
				while (!peek().is_eof()) {
					std::string_view next = peek_info().value();
					if (next == "=" || next == ">" || next == "<") {
						// Could be part of >>=, <<=, etc.
						if (op == ">" && (next == ">" || next == "=")) {
							operator_builder.append(next);
							advance();
							op = next;
						} else if (op == "<" && (next == "<" || next == "=")) {
							operator_builder.append(next);
							advance();
							op = next;
						} else if ((op == ">" || op == "<" || op == "!" || op == "=") && next == "=") {
							operator_builder.append(next);
							advance();
							break;
						} else {
							break;
						}
					} else {
						break;
					}
				}

				// Create a token with the full operator name
				std::string_view operator_symbol = operator_builder.commit();
				function_name_token = Token(Token::Type::Identifier, operator_symbol, function_name_token.line(), function_name_token.column(),
					function_name_token.file_index());
			} else {
				return error(DiagnosticId::OutOfLineDefinitionMalformedTarget, peek_info(),
					"Expected a function name or 'operator' after '::' in an out-of-line definition");
			}
		}

		// Find the struct in the type registry
		auto struct_iter = getTypesByNameMap().find(class_name);
		if (struct_iter == getTypesByNameMap().end()) {
			return error(DiagnosticId::OutOfLineDefinitionUnknownClass, class_error_token, StringBuilder()
				.append("Unknown class '").append(class_name.view()).append("' in an out-of-line member definition").commit());
		}

		TypeInfo* type_info = struct_iter->second;
		StructTypeInfo* struct_info = type_info->getStructInfo();
		if (!struct_info) {
			// Type alias resolution: follow type_index_ to find the actual struct type
			// e.g., using Alias = SomeStruct; then Alias::member() needs to resolve to SomeStruct
			if (TypeInfo* resolved_type_info = tryGetTypeInfoMut(type_info->type_index_);
				resolved_type_info && resolved_type_info != type_info) {
				TypeInfo& resolved_type = *resolved_type_info;
				struct_info = resolved_type.getStructInfo();
			}
		}
		if (!struct_info) {
			return error(DiagnosticId::OutOfLineDefinitionNotAClass, class_error_token, StringBuilder().append("'").append(class_name.view())
				.append("' is not a class type in an out-of-line member definition").commit());
		}

		// The carried OwnerId is the declarator owner's identity. The spelling
		// only found the TypeInfo, so the two must name the same class entity
		// when both are available. A dependent or unpublished owner has no
		// identity yet and keeps the spelling-only lookup.
		const OwnerId resolved_owner_id = ownerIdFromClassEntity(struct_info->typeEntity());
		if (decl_node.has_qualified_declarator_owner_id() && resolved_owner_id && decl_node.qualified_declarator_owner_id() != resolved_owner_id) {
			throw InternalError(std::string("out-of-line declarator owner '") + std::string(class_name.view()) +
				"' resolved to a different class entity than its carried OwnerId");
		}
		if (!decl_node.has_qualified_declarator_owner_id() && resolved_owner_id) {
			decl_node.set_qualified_declarator_owner_id(resolved_owner_id);
		}

		// Check if this is an out-of-line static member variable definition with parenthesized initializer
		// Pattern: inline constexpr Type ClassName::member_name(initializer);
		// This must be checked BEFORE assuming it's a function definition
		StringHandle member_name_handle = function_name_token.handle();
		StructStaticMember* static_member = struct_info->findStaticMember(member_name_handle);
		if (static_member != nullptr) {
			decl_node.set_mangled_name(
				StringBuilder()
					.append(StringTable::getStringView(struct_info->getName()))
					.append("::"sv)
					.append(function_name_token.value())
					.commit());
			// The qualified declarator-id path stops at the member name, so an
			// out-of-line array definition carries its bounds here:
			//   int S::data[3];  int S::data[3] = { ... };
			if (peek() == "["_tok) {
				ParseResult array_result = parseArrayDeclaratorSuffix(decl_node.type_specifier_node(), nullptr, ArrayDeclaratorContext::Ordinary);
				if (array_result.is_error()) {
					return array_result;
				}
			}
			const bool defines_static_member = peek() == "("_tok || peek() == "{"_tok || peek() == "="_tok || peek() == ";"_tok;
			if (defines_static_member && !staticMemberDefinitionTypeMatches(*static_member, decl_node, is_constexpr)) {
				return error(DiagnosticId::OutOfLineDefinitionMismatch, function_name_token, StringBuilder().append("Definition of static data member '")
					.append(StringTable::getStringView(struct_info->getName())).append("::").append(function_name_token.value())
					.append("' conflicts with its in-class declaration").commit());
			}
		}
		if (static_member != nullptr && peek() == "("_tok) {
			// This is a static member variable definition with parenthesized initializer
			FLASH_LOG(Parser, Debug, "Found out-of-line static member variable definition: ",
					  class_name.view(), "::", function_name_token.value());

			advance();  // consume '('

			// Parse the initializer expression
			auto init_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
			if (init_result.is_error() || !init_result.node().has_value()) {
				return error(DiagnosticId::StaticMemberInitializerMalformed, function_name_token,
					StringBuilder()
						.append("Failed to parse the initializer for static member variable '")
						.append(class_name.view())
						.append("::")
						.append(function_name_token.value())
						.append("'")
						.commit());
			}

			// Expect closing parenthesis
			if (!consume(")"_tok)) {
				return error(DiagnosticId::ExpectedCloseParenAfterStaticMemberInitializer, peek_info(),
					"Expected ')' after the static member variable initializer");
			}

			// Expect semicolon
			if (!consume(";"_tok)) {
				return error(DiagnosticId::MissingSemicolon, peek_info(),
					"Expected ';' after static member variable definition");
			}

			return finalize_static_member_init(static_member, *init_result.node(), decl_node, function_name_token, saved_position);
		}

		TypeSpecifierNode& type_spec = decl_node.type_specifier_node();
		auto push_static_member_parse_context = [&]() {
			member_function_context_stack_.push_back({class_name, type_info->type_index_, nullptr, struct_info});
		};
		auto pop_static_member_parse_context = [&]() {
			member_function_context_stack_.pop_back();
		};

		// Check if this is an out-of-line static member variable definition with brace initializer
		// Pattern: inline Type ClassName::member_name{};  or  ClassName::member_name{value};
		if (static_member != nullptr && peek() == "{"_tok) {
			FLASH_LOG(Parser, Debug, "Found out-of-line static member variable definition with brace init: ",
					  class_name.view(), "::", function_name_token.value());
			push_static_member_parse_context();
			ParseResult init_result = parse_brace_initializer(type_spec);
			pop_static_member_parse_context();
			if (init_result.is_error()) {
				FLASH_LOG(Parser, Error, "Failed to parse brace initializer for static member variable '",
						  class_name.view(), "::", function_name_token.value(), "'");
				return init_result;
			}

			// Expect semicolon
			if (!consume(";"_tok)) {
				return error(DiagnosticId::MissingSemicolon, peek_info(),
					"Expected ';' after static member variable brace initializer");
			}

			// Finalize the static member initializer (handling empty brace-init) and return the variable node
			return finalize_static_member_init(static_member, init_result.node(), decl_node, function_name_token, saved_position);
		}

		// Check if this is an out-of-line static member variable definition with copy initializer
		// Pattern: Type ClassName::member_name = expr;
		if (static_member != nullptr && peek() == "="_tok) {
			FLASH_LOG(Parser, Debug, "Found out-of-line static member variable definition with = init: ",
					  class_name.view(), "::", function_name_token.value());
			push_static_member_parse_context();
			auto init_result = parse_copy_initialization(decl_node, type_spec);
			pop_static_member_parse_context();
			if (init_result.is_error()) {
				return init_result;
			}
			if (!init_result.node().has_value()) {
				return error(DiagnosticId::StaticMemberInitializerMalformed, function_name_token,
					StringBuilder()
						.append("Failed to parse the initializer for static member variable '")
						.append(class_name.view())
						.append("::")
						.append(function_name_token.value())
						.append("'")
						.commit());
			}

			// Expect semicolon
			if (!consume(";"_tok)) {
				return error(DiagnosticId::MissingSemicolon, peek_info(),
					"Expected ';' after static member variable definition");
			}

			return finalize_static_member_init(static_member, init_result.node(), decl_node, function_name_token, saved_position);
		}

		// Out-of-line static member variable definition without an initializer:
		//   int S::data;  int S::data[3];
		// The in-class declaration already carries the entity and its storage is
		// emitted from the struct's static-member table, so the definition only
		// completes the existing declaration instead of creating a new one.
		if (static_member != nullptr && peek() == ";"_tok) {
			advance();	// consume ';'
			FLASH_LOG(Parser, Debug, "Found out-of-line static member definition without initializer: ", StringTable::getStringView(struct_info->getName()),
					  "::", function_name_token.value());
			return saved_position.success();
		}

		// Create a new declaration node with the function name
		ASTNode return_type_node = decl_node.type_node();
		auto [func_decl_node, func_decl_ref] = emplace_node_ref<DeclarationNode>(return_type_node, function_name_token);
		// The function's declaration node is the persistent form of the same
		// out-of-line declarator-id, so it keeps the owner identity and spelling.
		if (decl_node.has_qualified_declarator_owner_id()) {
			func_decl_ref.set_qualified_declarator_owner_id(decl_node.qualified_declarator_owner_id());
		}
		if (decl_node.has_qualified_declarator_owner()) {
			func_decl_ref.set_qualified_declarator_owner(decl_node.qualified_declarator_owner());
		}

		// Create the FunctionDeclarationNode with parent struct name (marks it as member function)
		auto [func_node, func_ref] = emplace_node_ref<FunctionDeclarationNode>(func_decl_ref, class_name);

		// Parse the function parameters using unified parameter list parsing (Phase 1)
		FlashCpp::ParsedParameterList params;
		auto param_result = parse_parameter_list(params, attr_info.calling_convention);
		if (param_result.is_error()) {
			FLASH_LOG(Parser, Error, "Error parsing parameter list");
			return param_result;
		}

		// Skip optional qualifiers after parameter list using existing helper
		// Note: skip_function_trailing_specifiers() doesn't skip override/final as they have semantic meaning
		// For out-of-line definitions, we also skip override/final as they're already recorded in the declaration
		FlashCpp::MemberQualifiers member_quals;
		skip_function_trailing_specifiers(member_quals);
		func_ref.set_is_const_member_function(member_quals.is_const());
		func_ref.set_is_volatile_member_function(member_quals.is_volatile());
		func_ref.set_function_reference_qualifier(member_quals.ref_qualifier);

		// Also skip override/final for out-of-line definitions
		while (!peek().is_eof()) {
			auto next_val = peek_info().value();
			if (next_val == "override" || next_val == "final") {
				advance();
			} else {
				break;
			}
		}

		// Skip trailing requires clause for out-of-line definitions
		// (the constraint was already recorded during the in-class declaration)
		skip_trailing_requires_clause();

		// Apply parsed parameters to the function
		for (const auto& param : params.parameters) {
			func_ref.add_parameter_node(param);
		}
		func_ref.set_is_variadic(params.is_variadic);

		// Apply attributes
		func_ref.set_calling_convention(attr_info.calling_convention);
		if ((attr_info.linkage == Linkage::DllImport || attr_info.linkage == Linkage::DllExport) &&
			func_ref.linkage() == Linkage::None) {
			func_ref.set_linkage(attr_info.linkage);
		}

		// Handle '= default' / '= delete' on an out-of-line member function
		// definition. Returns nullopt when the next token is not '='; throws for
		// the diagnostic cases (non-defaultable function, deleted definition
		// that is not the first declaration).
		auto handle_out_of_line_default_delete =
			[&](FunctionDeclarationNode& target_func) -> std::optional<ParseResult> {
			if (peek() != "="_tok) {
				return std::nullopt;
			}
			advance(); // consume '='
			if (peek() == "default"_tok) {
				advance(); // consume 'default'
				if (!consume(";"_tok)) {
					return ParseResult::error("Expected ';' after '= default'", peek_info());
				}
				// Only special member functions and comparison operators may be
				// defaulted ([dcl.fct.def.default]/1).
				if (!isDefaultableMemberFunction(target_func, class_name.view())) {
					throw makeStructuredCompileError(
						context_.diagnostics(),
						DiagnosticId::DefaultedFunctionNotSpecialMember,
						DiagnosticSeverity::Error,
						lexer_.getSourceLocation(current_token_),
						"Only special member functions and comparison operators may be defaulted",
						{});
				}
				target_func.set_is_implicit(true);
				// This is an out-of-line `= default`, so the function is still
				// user-provided ([dcl.fct.def.default]/5); first-declaration
				// defaulting is recorded separately from explicit defaulting.
				target_func.set_is_explicitly_defaulted(true);
				target_func.set_is_inline(true);
				target_func.set_definition(
					create_defaulted_member_function_body(target_func));
				finalize_function_after_definition(target_func, true);
				return ParseResult::success();
			}
			if (peek() == "delete"_tok) {
				// An out-of-line member definition is never the first
				// declaration ([dcl.fct.def.delete]/1).
				throw makeStructuredCompileError(
					context_.diagnostics(),
					DiagnosticId::DeletedDefinitionNotFirstDeclaration,
					DiagnosticSeverity::Error,
					lexer_.getSourceLocation(current_token_),
					"Deleted definition must be the first declaration",
					{});
			}
			return ParseResult::error("Expected 'default' or 'delete' after '='", peek_info());
		};
		func_ref.set_is_constexpr(is_constexpr);
		func_ref.set_is_constinit(is_constinit);
		func_ref.set_is_consteval(is_consteval);
		func_ref.set_is_inline(is_inline);

		// Search for an existing member function declaration with matching name, cv/ref-qualifiers, and parameter count.
		StructMemberFunction* existing_member = find_member_function_by_signature(
			*struct_info, function_name_token.handle(), member_quals,
			func_ref.parameter_nodes().size());

		if (!existing_member) {
			// Check if there's a declaration with the same name but different signature
			// (e.g., const mismatch or parameter count mismatch for overloads)
			bool has_name_match = false;
			bool has_qualifier_match = false;
			for (const auto& member : struct_info->member_functions) {
				if (member.getName() == function_name_token.handle()) {
					has_name_match = true;
					if (member.is_const() == member_quals.is_const() &&
						member.is_volatile() == member_quals.is_volatile() &&
						member.ref_qualifier == member_quals.ref_qualifier) {
						has_qualifier_match = true;
					}
				}
			}
			if (has_name_match && !has_qualifier_match) {
				// The name matches, but the cv/ref-qualifiers don't match.
				return error(DiagnosticId::OutOfLineDefinitionMismatch, function_name_token,
					StringBuilder()
						.append("Out-of-line definition of '")
						.append(class_name.view())
						.append("::")
						.append(function_name_token.value())
						.append("' does not match any declaration in the class (cv/ref qualifier mismatch)")
						.commit());
			}
			if (has_name_match && has_qualifier_match) {
				// Name and qualifiers match but parameter count differs (overload not found)
				return error(DiagnosticId::OutOfLineDefinitionMismatch, function_name_token,
					StringBuilder()
						.append("Out-of-line definition of '")
						.append(class_name.view())
						.append("::")
						.append(function_name_token.value())
						.append("' does not match any declaration in the class (parameter count mismatch)")
						.commit());
			}

			// No declaration at all for this name. This can happen for:
			// 1. Template specializations where the body parser doesn't register in StructTypeInfo
			// 2. Out-of-line definitions that serve as the first declaration
			// Create the member function as a new entry (combined declaration+definition)
			FLASH_LOG(Parser, Debug, "No matching in-class declaration for '", class_name.view(), "::", function_name_token.value(),
					  "' - creating new member function entry");

			// Keep the parsed qualifiers on the node so StructTypeInfo can preserve them.
			struct_info->addMemberFunction(function_name_token.handle(), func_node,
										   AccessSpecifier::Public,
										   /*is_virtual=*/false,
										   /*is_pure_virtual=*/false,
										   /*is_override=*/false,
										   /*is_final_func=*/false);
			// cv_qualifier is now auto-derived by propagateAstProperties

			if (auto special = handle_out_of_line_default_delete(func_ref);
				special.has_value()) {
				if (special->is_error()) {
					return *special;
				}
				appendUserNode(func_node);
				return saved_position.success(func_node);
			}

			// Check for declaration only (;) or function definition ({)
			if (consume(";"_tok)) {
				appendUserNode(func_node);
				return saved_position.success(func_node);
			}

			// Parse function body
			if (peek() != "{"_tok && peek() != "try"_tok) {
				return error(DiagnosticId::ExpectedFunctionBodyOrSemicolon, peek_info(),
					"Expected '{' or ';' after a function declaration");
			}

			// Parse body using delayed parsing (skip_function_body handles try-blocks too).
			// No scope/context setup is needed here: the body is only skipped (token-level),
			// not parsed, so inserting 'this'/params into the symbol table would be dead code
			// (the symbols would be inserted and immediately discarded when the scope exits).
			// The actual parsing with FunctionParsingScopeGuard happens later in
			// parse_delayed_function_body().
			SaveHandle body_start = save_token_position();
			skip_function_body();

			delayed_function_bodies_.push_back({
				&func_ref,				   // func_node
				body_start,					// body_start
				{},						 // initializer_list_start (not used)
				class_name,					// struct_name
				type_info->type_index_,		// struct_type_index
				nullptr,					 // struct_node (not available for out-of-line defs)
				false,					   // has_initializer_list
				false,					   // is_constructor
				false,					   // is_destructor
				nullptr,					 // ctor_node
				nullptr,					 // dtor_node
				{}						  // template_param_names (empty for non-template)
			});

			appendUserNode(func_node);
			return saved_position.success(func_node);
		}

		// Validate that the existing declaration is a FunctionDeclarationNode
		if (!existing_member->function_decl.is<FunctionDeclarationNode>()) {
			return error(DiagnosticId::OutOfLineDefinitionNotAFunction, function_name_token,
				StringBuilder()
					.append("Out-of-line definition of '")
					.append(class_name.view())
					.append("::")
					.append(function_name_token.value())
					.append("' names a non-function member")
					.commit());
		}

		FunctionDeclarationNode& existing_func_ref = existing_member->function_decl.as<FunctionDeclarationNode>();

		// Phase 7: Use unified signature validation
		auto validation_result = validate_signature_match(existing_func_ref, func_ref);
		if (!validation_result.is_match()) {
			return error(DiagnosticId::OutOfLineDefinitionMismatch, function_name_token,
				StringBuilder()
					.append(validation_result.error_message)
					.append(" in out-of-line definition of '")
					.append(class_name.view())
					.append("::")
					.append(function_name_token.value())
					.append("'")
					.commit());
		}

		if (auto special = handle_out_of_line_default_delete(existing_func_ref);
			special.has_value()) {
			if (special->is_error()) {
				return *special;
			}
			return saved_position.success();
		}

		// Check for declaration only (;) or function definition ({)
		if (consume(";"_tok)) {
			// Declaration only
			return saved_position.success(func_node);
		}

		// Parse function body
		if (peek() != "{"_tok && peek() != "try"_tok) {
			return error(DiagnosticId::ExpectedFunctionBodyOrSemicolon, peek_info(),
				"Expected '{' or ';' after a function declaration");
		}

		// FunctionParsingScopeGuard owns all per-function entry/exit work:
		// scope enter/exit, member-context push/pop, 'this' injection (with correct
		// pointer-size 64 bits), and parameter registration from the DEFINITION
		// (C++ allows declaration and definition to use different parameter names).
		FlashCpp::FunctionParsingScopeGuard func_guard(*this, true, true,
													   nullptr, class_name, type_info->type_index_,
													   func_ref.parameter_nodes(), nullptr);

		// Parse function body
		ParseResult body_result = parse_function_body();

		if (body_result.is_error()) {
			return body_result;
		}

		// existing_func_ref is already defined earlier after validation
		if (body_result.node().has_value()) {
			if (!existing_func_ref.set_definition(*body_result.node())) {
				return error(DiagnosticId::OutOfLineDefinitionAlreadyDefined, function_name_token,
					StringBuilder()
						.append("Out-of-line definition of '")
						.append(class_name.view())
						.append("::")
						.append(function_name_token.value())
						.append("' duplicates an existing definition")
						.commit());
			}
			// Update parameter nodes to use definition's parameter names
			// C++ allows declaration and definition to have different parameter names
			existing_func_ref.update_parameter_nodes_from_definition(func_ref.parameter_nodes());
			if (is_inline) {
				existing_func_ref.set_is_inline(true);
			}
			finalize_function_after_definition(existing_func_ref, true);
		}

		// Return success without a node - the existing declaration already has the definition attached
		// Don't return the node because it's already in the AST from the struct declaration
		return saved_position.success();
	}

	// First, try to parse as a function definition
	// Save position before attempting function parse so we can backtrack if it's actually a variable
	FLASH_LOG_FORMAT(Parser, Debug, "parse_declaration_or_function_definition: About to try parse_function_declaration. current_token={}, peek={}",
					 std::string(current_token_.value()),
					 !peek().is_eof() ? std::string(peek_info().value()) : "N/A");
	std::optional<SaveHandle> before_function_parse;
	if (!preparsed_function_decl) {
		before_function_parse = save_token_position();
	}
	ParseResult function_definition_result = preparsed_function_decl
		? type_and_name_result
		: parse_function_declaration(decl_node, attr_info.calling_convention);
	// When parse_declarator already produced a FunctionDeclarationNode (e.g. for
	// function-pointer return types like "int (*get())(int)"), we bypassed
	// parse_function_declaration which normally sets the calling convention.
	// Apply it here so __cdecl / __stdcall / etc. are not silently lost.
	if (preparsed_function_decl) {
		if (declarator_calling_convention != CallingConvention::Default) {
			preparsed_function_decl->set_calling_convention(declarator_calling_convention);
		}
	} else if (auto function_node = function_definition_result.node();
		function_node.has_value() &&
		function_node->is<FunctionDeclarationNode>() &&
		declarator_calling_convention != CallingConvention::Default) {
		function_node->as<FunctionDeclarationNode>().set_calling_convention(
			declarator_calling_convention);
	}
	FLASH_LOG_FORMAT(Parser, Debug, "parse_declaration_or_function_definition: parse_function_declaration returned. is_error={}, current_token={}, peek={}",
					 function_definition_result.is_error(),
					 std::string(current_token_.value()),
					 !peek().is_eof() ? std::string(peek_info().value()) : "N/A");
	if (!function_definition_result.is_error()) {
		// It was successfully parsed as a function definition
		// Apply attribute linkage if present (calling convention already set in parse_function_declaration)
		if (auto func_node_ptr = function_definition_result.node()) {
			FunctionDeclarationNode& func_node = func_node_ptr->as<FunctionDeclarationNode>();
			if ((attr_info.linkage == Linkage::DllImport || attr_info.linkage == Linkage::DllExport) &&
				func_node.linkage() == Linkage::None) {
				func_node.set_linkage(attr_info.linkage);
			}
			func_node.set_is_constexpr(is_constexpr);
			func_node.set_is_constinit(is_constinit);
			func_node.set_is_consteval(is_consteval);
			func_node.set_is_inline(is_inline);
			func_node.set_is_static(specs.storage_class == StorageClass::Static);
			if (specs.is_noreturn) {
				func_node.set_is_noreturn(true);
			}
		}

		// Continue with function-specific logic
		TypeSpecifierNode& type_specifier = decl_node.type_specifier_node();

		// Parse trailing specifiers using Phase 2 unified method (instead of just skipping them)
		// For free functions: noexcept is applied, const/volatile/&/&&/override/final are ignored
		FlashCpp::MemberQualifiers member_quals;
		FlashCpp::FunctionSpecifiers func_specs;
		FLASH_LOG_FORMAT(Parser, Debug, "parse_declaration_or_function_definition: About to parse_function_trailing_specifiers. current_token={}, peek={}",
						 std::string(current_token_.value()),
						 !peek().is_eof() ? std::string(peek_info().value()) : "N/A");
		std::span<const ASTNode> free_function_params;
		if (auto func_node_ptr = function_definition_result.node()) {
			free_function_params = func_node_ptr->as<FunctionDeclarationNode>().parameter_nodes();
		}
		auto specs_result = parse_function_trailing_specifiers(
			member_quals,
			func_specs,
			free_function_params);
		FLASH_LOG_FORMAT(Parser, Debug, "parse_declaration_or_function_definition: parse_function_trailing_specifiers returned. is_error={}, current_token={}, peek={}",
						 specs_result.is_error(),
						 std::string(current_token_.value()),
						 !peek().is_eof() ? std::string(peek_info().value()) : "N/A");
		if (specs_result.is_error()) {
			discard_saved_token(declaration_start);
			return specs_result;
		}

		// Apply noexcept specifier to free functions
		if (auto func_node_ptr = function_definition_result.node()) {
			FunctionDeclarationNode& func_decl = func_node_ptr->as<FunctionDeclarationNode>();
			applyParsedNoexcept(func_decl, func_specs);
			func_decl.set_is_deleted(func_specs.is_deleted());
		}
		if (func_specs.asm_symbol_name.has_value()) {
			if (auto func_node_ptr = function_definition_result.node()) {
				FunctionDeclarationNode& func_node = func_node_ptr->as<FunctionDeclarationNode>();
				func_node.set_mangled_name(*func_specs.asm_symbol_name);
			}
		}

		if (isPlaceholderAutoType(type_specifier.type())) {
			const bool is_trailing_return_type = (peek() == "->"_tok);
			if (is_trailing_return_type) {
				// Build param list for the helper
				std::span<const ASTNode> param_nodes;
				if (auto func_node_ptr2 = function_definition_result.node()) {
					param_nodes = func_node_ptr2->as<FunctionDeclarationNode>().parameter_nodes();
				}
				auto trailing_result = parse_trailing_return_type_with_params(
					param_nodes);
				if (trailing_result.is_error())
					return trailing_result;

				type_specifier = as<TypeSpecifierNode>(trailing_result);
			}
		}

		const Token& identifier_token = decl_node.identifier_token();
		StringHandle func_name = identifier_token.handle();

		// C++20 Abbreviated Function Templates: Check if any parameter has auto type
		// If so, convert this function to an implicit function template
		if (auto func_node_ptr = function_definition_result.node()) {
			FunctionDeclarationNode& func_decl = func_node_ptr->as<FunctionDeclarationNode>();

			// Count auto parameters and collect their info including concept constraints
			struct AutoParamInfo {
				size_t index;
				Token token;
				std::string_view concept_name;  // Empty if unconstrained
			};
			std::vector<AutoParamInfo> auto_params;
			const auto& params = func_decl.parameter_nodes();
			for (size_t i = 0; i < params.size(); ++i) {
				if (params[i].is<DeclarationNode>()) {
					const DeclarationNode& param_decl = params[i].as<DeclarationNode>();
					const TypeSpecifierNode& param_type = param_decl.type_specifier_node();
					// Only plain `auto` forms abbreviated function template parameters.
					// `decltype(auto)` is not permitted here by C++20 [dcl.spec.auto]/3.
					if (param_type.category() == TypeCategory::Auto) {
						std::string_view concept_constraint = param_type.has_concept_constraint() ? param_type.concept_constraint() : std::string_view{};
						auto_params.push_back({i, param_decl.identifier_token(), concept_constraint});
					}
				}
			}

			// If we have auto parameters, convert to abbreviated function template
			if (!auto_params.empty()) {
				// Create synthetic template parameters for each auto parameter
				// Each auto becomes a unique template type parameter: _T0, _T1, etc.
				TemplateParameterVector template_params;
				TemplateParamNameVector template_param_names;

				for (size_t i = 0; i < auto_params.size(); ++i) {
					// Generate synthetic parameter name like "_T0", "_T1", etc.
					// Using underscore prefix to avoid conflicts with user-defined names
					// StringBuilder.commit() returns a persistent string_view
					StringHandle param_name = StringTable::getOrInternStringHandle(StringBuilder().append("_T"sv).append(static_cast<int64_t>(i)));

					// Use the auto parameter's token for position/error reporting
					Token param_token = auto_params[i].token;

					// Create a type template parameter node
					auto param_node = emplace_node<TemplateParameterNode>(param_name, param_token);

					// Set concept constraint if the auto parameter was constrained (e.g., IsInt auto x)
					if (!auto_params[i].concept_name.empty()) {
						param_node.as<TemplateParameterNode>().set_concept_constraint(auto_params[i].concept_name);
					}

					template_params.push_back(param_node.as<TemplateParameterNode>());
					template_param_names.push_back(param_name);
				}

				// Create the TemplateFunctionDeclarationNode wrapping the function
				func_decl.set_is_template_pattern(true);
				auto template_func_node = emplace_node<TemplateFunctionDeclarationNode>(
					std::move(template_params),
					*func_node_ptr,
					std::nullopt	 // No requires clause for abbreviated templates
				);
				func_decl.set_template_declaration_position(declaration_start);

				// Register the template in the template registry
				gTemplateRegistry.registerTemplate(func_name, template_func_node);

				// Also register the template parameter names for lookup
				gTemplateRegistry.registerTemplateParameters(func_name, template_param_names);

				// Add the template function to the symbol table
				gSymbolTable.insert(func_name, template_func_node);

				// Set template param names for parsing body (for template parameter recognition)
				setCurrentTemplateParamNames(template_param_names);

				// Check if this is just a declaration (no body)
				if (peek() == ";"_tok) {
					advance();  // consume ';'
					clearCurrentTemplateParameters();
					if (before_function_parse.has_value()) {
						discard_saved_token(*before_function_parse);
					}
					return saved_position.success(template_func_node);
				}

				// Has a body - save position at the '{' or 'try' for delayed parsing during instantiation
				// Note: set_template_body_position is on FunctionDeclarationNode, which is the
				// underlying node inside TemplateFunctionDeclarationNode - this is consistent
				// with how regular template functions store their body position
				if (peek() == "{"_tok || peek() == "try"_tok) {
					SaveHandle body_start = save_token_position();
					func_decl.set_template_body_position(body_start);
					skip_function_body();  // handles both '{' and 'try{...}catch...'
				}

				clearCurrentTemplateParameters();
				if (before_function_parse.has_value()) {
					discard_saved_token(*before_function_parse);
				}
				return saved_position.success(template_func_node);
			}
		}

		// Successfully parsed as a non-template function - discard saved position
		if (before_function_parse.has_value()) {
			discard_saved_token(*before_function_parse);
		}
		discard_saved_token(declaration_start);

		// Insert the FunctionDeclarationNode (which contains parameter info for overload resolution)
		// instead of just the DeclarationNode
		if (auto func_node = function_definition_result.node()) {
			FrontendContext& front_end = requireFrontendContext();
			const bool wired_free_function =
				shouldPublishParserFreeFunction(
					func_node->as<FunctionDeclarationNode>(),
					gSymbolTable.get_current_scope_type());
			if (!gSymbolTable.insert(func_name, *func_node)) {
				// Note: With overloading support, insert() now allows multiple functions with same name
				// It only returns false for non-function duplicate symbols
				return error(DiagnosticId::DuplicateDeclaration, identifier_token, "Redefined symbol with different value");
			}

			if (wired_free_function) {
				FunctionDeclarationNode& func_decl = func_node->as<FunctionDeclarationNode>();
				const bool is_definition = peek() != ";"_tok;
				const PublishResult publish_result = commitParserFreeFunctionPublication(
					front_end.declarationBuilder(),
					func_decl,
					gSymbolTable.lastDeclaringScopeId(),
					is_definition,
					gSymbolTable);
				// Publication reject does not erase the SymbolTable insertion.
				// Lookup remains authoritative until boundary 3A canonical types;
				// diagnosing from the telemetry TypeId interner would reject
				// distinct overloads that currently intern to one signature.
				if (publish_result.status == PublishStatus::Created ||
					publish_result.status == PublishStatus::MergedRedeclaration) {
					recordDeclarationBuilderPublish();
				}
			}
		}

		// Is only function declaration
		FLASH_LOG_FORMAT(Parser, Debug, "parse_declaration_or_function_definition: Checking for ';' vs function body. current_token={}, peek={}",
						 std::string(current_token_.value()),
						 !peek().is_eof() ? std::string(peek_info().value()) : "N/A");
		if (consume(";"_tok)) {
			// Return the function declaration node (needed for templates)
			if (auto func_node = function_definition_result.node()) {
				// Pre-compute and store the mangled name for declaration-only functions.
				// Functions with bodies get their mangled name set by finalize_function_after_definition,
				// but declaration-only functions need this done here so that codegen can look up
				// has_mangled_name() and find the correct namespace-qualified name.
				if (func_node->is<FunctionDeclarationNode>()) {
					FunctionDeclarationNode& func_decl = func_node->as<FunctionDeclarationNode>();
					if (!func_decl.has_template_body_position() && !func_decl.has_template_declaration_position()) {
						compute_and_set_mangled_name(func_decl);
					}
				}
				return saved_position.success(*func_node);
			}
			return saved_position.success();
		}

		// Add function parameters to the symbol table within a function scope (Phase 3: RAII)
		FLASH_LOG_FORMAT(Parser, Debug, "parse_declaration_or_function_definition: About to parse function body. current_token={}, peek={}",
						 std::string(current_token_.value()),
						 !peek().is_eof() ? std::string(peek_info().value()) : "N/A");

		// FunctionParsingScopeGuard owns scope, current_function_ save/restore, and parameter registration.
		if (auto funcNode = function_definition_result.node()) {
			const auto& func_decl = funcNode->as<FunctionDeclarationNode>();
			FlashCpp::FunctionParsingScopeGuard func_guard(*this, false, false,
														   nullptr, StringHandle{}, TypeIndex{0},
														   func_decl.parameter_nodes(), &func_decl);

			// Note: trailing specifiers were already skipped after parse_function_declaration()

			// Parse function body
			FLASH_LOG_FORMAT(Parser, Debug, "parse_declaration_or_function_definition: About to call parse_block. current_token={}, peek={}",
							 std::string(current_token_.value()),
							 !peek().is_eof() ? std::string(peek_info().value()) : "N/A");
			auto block_result = parse_function_body();
			if (block_result.is_error()) {
				return block_result;
			}

			if (auto node = function_definition_result.node()) {
				if (auto block = block_result.node()) {
					FunctionDeclarationNode& final_func_decl = node->as<FunctionDeclarationNode>();
					final_func_decl.set_definition(*block);
					finalize_function_after_definition(final_func_decl);
					return saved_position.success(*node);
				}
			}
			// If we get here, something went wrong but we should still commit
			// because we successfully parsed a function
			return saved_position.success();
		}
	} else {
		FlashCpp::ScopedState failed_function_fallback_guard(
			parsing_failed_function_fallback_);
		if (specs.is_noreturn || decl_node.is_noreturn_attribute()) {
			return error(DiagnosticId::InvalidNoreturnAttribute, decl_node.identifier_token(), "noreturn applies only to a function declaration");
		}
		parsing_failed_function_fallback_ = true;
		// Function parsing failed - restore position to try variable declaration
		if (before_function_parse.has_value()) {
			restore_token_position(*before_function_parse);
		}
		discard_saved_token(declaration_start);

		// If the error is a semantic error (not a syntax error about expecting '('),
		// return it directly instead of trying variable declaration parsing
		std::string error_msg = function_definition_result.error_message();
		// A structured declaration rejection originates from a rule that already
		// reported its diagnostic. Retrying the line as a variable/expression
		// declaration would replace that diagnostic with an unrelated retry error,
		// so surface the originating rejection unchanged.
		if (function_definition_result.diagnostic_id() != DiagnosticId::None) {
			return function_definition_result;
		}
		if (error_msg.find("Variadic") != std::string::npos ||
			error_msg.find("calling convention") != std::string::npos) {
			return function_definition_result;
		}

		// Otherwise, try parsing as a variable declaration
		// Attempt to parse a simple declaration (global variable or typedef)
		// Check for initialization
		std::optional<ASTNode> initializer;

		// Skip declaration suffixes between declarator and initializer/semicolon.
		// Per [dcl.attr.grammar], attributes can appear after a declarator.
		parse_variable_declarator_suffixes(decl_node);

		// A variable's point of declaration is immediately after its declarator and
		// before its initializer is parsed, so register the declaration first.
		auto [global_var_node, global_decl_node] = emplace_node_ref<VariableDeclarationNode>(
			type_and_name_result.node().value(),
			std::nullopt,
			specs.storage_class);
		global_decl_node.set_is_thread_local(specs.is_thread_local);
		global_decl_node.set_is_constexpr(is_constexpr);
		global_decl_node.set_is_constinit(is_constinit);
		global_decl_node.set_linkage(current_linkage_ != Linkage::None ? current_linkage_ : specs.linkage);
		global_decl_node.set_is_linkage_specification_declaration(direct_linkage_specification_declaration_);
		global_decl_node.set_is_selectany(specs.is_selectany);

		// Validate: constexpr/constinit are incompatible with dllimport
		if (specs.linkage == Linkage::DllImport && (is_constexpr || is_constinit)) {
			context_.diagnostics().report(
				DiagnosticId::DllImportConstexprConflict,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(global_decl_node.declaration().identifier_token()),
				"'constexpr' and '__declspec(dllimport)' are incompatible",
				{});
			return ParseResult::error("'constexpr' and '__declspec(dllimport)' are incompatible", global_decl_node.declaration().identifier_token());
		}

		// Parse the initializer against the registered declaration node so later
		// unsized-array inference updates the same AST object already stored in the
		// symbol table and returned VariableDeclarationNode.
		DeclarationNode& registered_decl = global_decl_node.declaration();
		TypeSpecifierNode& type_specifier = registered_decl.type_specifier_node();
		const Token& identifier_token = registered_decl.identifier_token();
		// Materialize explicit array bounds before the declaration is inserted so
		// redeclaration matching can compare complete object types. Keep the
		// first ordinary global declaration on the legacy preparation path.
		if (specs.storage_class == StorageClass::Extern ||
			gSymbolTable.contains(identifier_token.value()) ||
			registered_decl.is_unsized_array()) {
			prepareArrayTypeForBraceInitializer(registered_decl, type_specifier);
			if (registered_decl.is_unsized_array()) {
				type_specifier.set_unsized_outer_array_dimension(true);
			}
		}
		if (!gSymbolTable.inheritVariableArrayBound(identifier_token.value(), global_var_node)) {
			return duplicateVariableDeclarationError(identifier_token);
		}
		if (!gSymbolTable.insert(identifier_token.value(), global_var_node)) {
			return duplicateVariableDeclarationError(identifier_token);
		}

		// Phase 3 Consolidation: Use shared copy initialization helper for = and = {} forms
		if (peek() == "="_tok) {
			auto init_result = parse_copy_initialization(registered_decl, type_specifier);
			if (init_result.is_error()) {
				return init_result;
			}
			if (init_result.node().has_value()) {
				initializer = init_result.node();
			} else {
				return ParseResult::error("Failed to parse initializer expression", current_token_);
			}
		} else if (peek() == "{"_tok) {
			// Direct list initialization: Type var{args}
			prepareArrayTypeForBraceInitializer(registered_decl, type_specifier);
			ParseResult init_list_result = parse_brace_initializer(type_specifier);
			if (init_list_result.is_error()) {
				return init_list_result;
			}
			initializer = init_list_result.node();
			inferUnsizedArraySizeFromInitializer(registered_decl, type_specifier, initializer);
		} else if (peek() == "("_tok) {
			// Direct initialization: Type var(args)
			// At global scope with struct types, use ConstructorCallNode for constexpr evaluation.
			// At block scope, use InitializerListNode consistent with parse_variable_declaration.
			bool is_global_scope = (gSymbolTable.get_current_scope_type() == ScopeType::Global);
			if (is_global_scope && (type_specifier.category() == TypeCategory::Struct ||
									((type_specifier.category() == TypeCategory::UserDefined || type_specifier.category() == TypeCategory::TypeAlias) && type_specifier.type_index().is_valid()))) {
				Token paren_token = peek_info();
				advance(); // consume '('
				ChunkedVector<ASTNode> arguments;
				while (!peek().is_eof() && peek() != ")"_tok) {
					auto arg_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
					if (arg_result.is_error()) {
						return arg_result;
					}
					if (auto arg_node = arg_result.node()) {
						arguments.push_back(*arg_node);
					}
					if (peek() == ","_tok) {
						advance();
					} else {
						break;
					}
				}
				if (!consume(")"_tok)) {
					return ParseResult::error("Expected ')' after constructor arguments", current_token_);
				}
				ASTNode type_node_copy = registered_decl.type_node();
				// Wrap ConstructorCallNode in ExpressionNode, matching the convention used
				// everywhere else in the codebase, so IR path checks work correctly.
				initializer = ASTNode::emplace_node<ExpressionNode>(
					ConstructorCallNode(type_node_copy, std::move(arguments), paren_token));
			} else {
				auto init_result = parse_direct_initialization();
				if (init_result.is_error()) {
					return init_result;
				}
				if (init_result.node().has_value()) {
					initializer = init_result.node();
				} else {
					return ParseResult::error("Expected ')' after direct initialization arguments", current_token_);
				}
			}
		}

		global_decl_node.set_initializer(initializer);
		if (!gSymbolTable.completeVariableDeclaration(
				identifier_token.value(), global_var_node)) {
			return duplicateVariableDeclarationError(identifier_token);
		}

		// Validate: __declspec(dllimport) data must not have a definition (initializer)
		if (specs.linkage == Linkage::DllImport && initializer.has_value()) {
			context_.diagnostics().report(
				DiagnosticId::DllImportDataDefinition,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(identifier_token),
				"definition of dllimport data is not allowed",
				{});
			return ParseResult::error("definition of dllimport data is not allowed", identifier_token);
		}

		// Semantic checks for constexpr/constinit - only enforce for global/static variables
		// For local constexpr variables, they can fall back to runtime initialization (like const)
		bool is_global_scope = (gSymbolTable.get_current_scope_type() == ScopeType::Global);

		if ((is_constexpr || is_constinit) && is_global_scope) {
			const char* keyword_name = is_constexpr ? "constexpr" : "constinit";

			// Both constexpr and constinit require an initializer
			if (!initializer.has_value()) {
				return ParseResult::error(
					std::string(keyword_name) + " variable must have an initializer",
					identifier_token);
			}

			// Validate the initializer is a constant expression.
			// For InitializerListNode (aggregate/array init), validate each element individually
			// since the evaluator works on expression nodes, not initializer lists directly.
			ConstExpr::EvaluationContext eval_ctx(gSymbolTable, *this);
			eval_ctx.storage_duration = ConstExpr::StorageDuration::Global;
			eval_ctx.is_constinit = is_constinit;

			// Helper lambda: recursively validate a single initializer node
			// Returns std::nullopt on success, failing evaluation result on failure.
			constexpr size_t kValidateSingleMaxDepth = 64;
			std::function<std::optional<ConstExpr::EvalResult>(const ASTNode&, size_t)> validate_single =
				[&](const ASTNode& node, size_t depth) -> std::optional<ConstExpr::EvalResult> {
				if (depth >= kValidateSingleMaxDepth)
					return ConstExpr::EvalResult::error(
						"initializer list nesting exceeds maximum depth",
						ConstExpr::EvalErrorType::Other);
				if (node.is<InitializerListNode>()) {
					const InitializerListNode& il = node.as<InitializerListNode>();
					for (const auto& elem : il.initializers()) {
						auto failure = validate_single(elem, depth + 1);
						if (failure.has_value())
							return failure;
					}
					return std::nullopt;
				}
				auto elem_result = ConstExpr::Evaluator::evaluate(node, eval_ctx);
				if (!elem_result.success())
					return elem_result;
				return std::nullopt;
			};

			auto validation_error = validate_single(initializer.value(), 0);
			// C++ semantics distinction between constexpr and constinit:
			// - constexpr: variable CAN be used in constant expressions if initialized with a
			//   constant expression. Reject cases the evaluator has classified as genuine
			//   non-constant expressions, but keep deferring evaluator-gap failures.
			// - constinit: variable MUST be initialized with a constant expression (C++20).
			//   Failure to evaluate at compile time is always an error.
			const bool should_reject_validation_error =
				validation_error.has_value() &&
				(is_constinit || (is_constexpr &&
								  validation_error->error_type == ConstExpr::EvalErrorType::NotConstantExpression));
			if (should_reject_validation_error) {
				const std::string rejection_message =
					std::string(keyword_name) + " variable initializer must be a constant expression: " + validation_error->error_message;
				if (is_constinit) {
					ConstExpr::reportConstinitDiagnostic(
						context_.diagnostics(),
						lexer_.getSourceLocation(identifier_token),
						rejection_message);
				} else {
					ConstExpr::reportConstantExpressionDiagnostic(
						context_.diagnostics(),
						validation_error->diagnostic_id,
						lexer_.getSourceLocation(identifier_token),
						rejection_message);
				}
				return ParseResult::error(rejection_message, identifier_token);
			}

			// Note: The evaluated value could be stored in the VariableDeclarationNode for later use
			// For now, we just validate that it can be evaluated
		}

		// For local constexpr variables, treat them like const - no validation, just runtime initialization
		// This follows C++ standard: constexpr means "can be used in constant expressions"
		// but doesn't require compile-time evaluation for local variables

		// Handle comma-separated declarations (e.g., int x, y, z;)
		// When there are additional variables, collect them all in a BlockNode
		if (peek() == ","_tok) {
			// Create a block to hold all declarations
			auto [block_node, block_ref] = emplace_node_ref<BlockNode>();
			block_ref.set_synthetic_decl_list(true);

			// Add the first declaration to the block
			block_ref.add_statement_node(global_var_node);

			while (peek() == ","_tok) {
				advance(); // consume ','

				// Parse the next variable name
				auto next_identifier_token = advance();
				if (!next_identifier_token.kind().is_identifier()) {
					return ParseResult::error("Expected identifier after comma in declaration list", current_token_);
				}

				// Create a new DeclarationNode with the same type
				ASTNode next_decl_node = emplace_node<DeclarationNode>(
					type_specifier,
					next_identifier_token);
				DeclarationNode& next_decl = next_decl_node.as<DeclarationNode>();
				TypeSpecifierNode& next_type_spec = next_decl.type_specifier_node();

				// Pre-register the variable before parsing its initializer (point-of-declaration)
				auto [next_var_node, next_var_decl] = emplace_node_ref<VariableDeclarationNode>(
					next_decl_node,
					std::nullopt,
					specs.storage_class);
				next_var_decl.set_is_thread_local(specs.is_thread_local);
				next_var_decl.set_is_constexpr(is_constexpr);
				next_var_decl.set_is_constinit(is_constinit);
				next_var_decl.set_linkage(current_linkage_ != Linkage::None ? current_linkage_ : specs.linkage);
				next_var_decl.set_is_linkage_specification_declaration(direct_linkage_specification_declaration_);
				next_var_decl.set_is_selectany(specs.is_selectany);

				// Validate: constexpr/constinit are incompatible with dllimport
				if (specs.linkage == Linkage::DllImport && (is_constexpr || is_constinit)) {
					context_.diagnostics().report(
						DiagnosticId::DllImportConstexprConflict,
						DiagnosticSeverity::Error,
						lexer_.getSourceLocation(next_identifier_token),
						"'constexpr' and '__declspec(dllimport)' are incompatible",
						{});
					return ParseResult::error("'constexpr' and '__declspec(dllimport)' are incompatible", next_identifier_token);
				}

				if (!gSymbolTable.insert(next_identifier_token.value(), next_var_node)) {
					return error(DiagnosticId::DuplicateDeclaration, next_identifier_token, "Redefined symbol with different value");
				}

				// Phase 3 Consolidation: Use shared copy initialization helper
				std::optional<ASTNode> next_initializer;
				if (peek() == "="_tok) {
					auto init_result = parse_copy_initialization(next_decl, next_type_spec);
					if (init_result.is_error()) {
						return init_result;
					}
					if (init_result.node().has_value()) {
						next_initializer = init_result.node();
					} else {
						return ParseResult::error("Failed to parse initializer expression", current_token_);
					}
				} else if (peek() == "("_tok) {
					// Direct initialization for comma-separated declaration: Type var1, var2(args)
					auto init_result = parse_direct_initialization();
					if (init_result.is_error()) {
						return init_result;
					}
					if (init_result.node().has_value()) {
						next_initializer = init_result.node();
					} else {
						return ParseResult::error("Expected ')' after direct initialization arguments", current_token_);
					}
				} else if (peek() == "{"_tok) {
					// Direct list initialization for comma-separated declaration: Type var1, var2{args}
					prepareArrayTypeForBraceInitializer(next_decl, next_type_spec);
					ParseResult init_list_result = parse_brace_initializer(next_type_spec);
					if (init_list_result.is_error()) {
						return init_list_result;
					}
					next_initializer = init_list_result.node();
					inferUnsizedArraySizeFromInitializer(next_decl, next_type_spec, next_initializer);
				}

				next_var_decl.set_initializer(next_initializer);

				// Validate: __declspec(dllimport) data must not have a definition (initializer)
				if (specs.linkage == Linkage::DllImport && next_initializer.has_value()) {
					context_.diagnostics().report(
						DiagnosticId::DllImportDataDefinition,
						DiagnosticSeverity::Error,
						lexer_.getSourceLocation(next_identifier_token),
						"definition of dllimport data is not allowed",
						{});
					return ParseResult::error("definition of dllimport data is not allowed", next_identifier_token);
				}

				// Add to block
				block_ref.add_statement_node(next_var_node);
			}

			// Expect semicolon after all declarations
			if (!consume(";"_tok)) {
				return ParseResult::error("Expected ';' after declaration", current_token_);
			}

			return saved_position.success(block_node);
		}

		// Single declaration - expect semicolon
		if (!consume(";"_tok)) {
			return ParseResult::error("Expected ';' after declaration", current_token_);
		}

		return saved_position.success(global_var_node);
	}

	// This should not be reached
	return ParseResult::error("Unexpected parsing state", current_token_);
}

// Parse out-of-line constructor or destructor definition
// Pattern: ClassName::ClassName(...) { ... } or ClassName::~ClassName() { ... }
ParseResult Parser::parse_out_of_line_constructor_or_destructor(std::string_view class_name, bool is_destructor, const FlashCpp::DeclarationSpecifiers& specs) {
	ScopedTokenPosition saved_position(*this);

	FLASH_LOG_FORMAT(Parser, Debug, "parse_out_of_line_constructor_or_destructor: class={}, is_destructor={}",
					 std::string(class_name), is_destructor);

	// Consume ClassName::~?ClassName
	Token class_name_token = peek_info();
	advance();  // consume first class name

	if (!consume("::"_tok)) {
		return ParseResult::error("Expected '::' in out-of-line constructor/destructor definition", current_token_);
	}

	if (is_destructor) {
		// Check for ~ (might be operator type, not punctuator)
		if (peek() != "~"_tok) {
			return ParseResult::error("Expected '~' for destructor definition", current_token_);
		}
		advance();  // consume ~
	}

	// Consume the second class name (constructor/destructor name)
	Token func_name_token = peek_info();
	advance();

	// Find the struct in the type registry
	StringHandle class_name_handle = StringTable::getOrInternStringHandle(class_name);
	auto struct_iter = getTypesByNameMap().find(class_name_handle);
	if (struct_iter == getTypesByNameMap().end()) {
		return error(DiagnosticId::OutOfLineDefinitionUnknownClass, class_name_token,
			StringBuilder()
				.append("Unknown class '")
				.append(class_name)
				.append("' in an out-of-line constructor/destructor definition")
				.commit());
	}

	TypeInfo* type_info = struct_iter->second;
	StructTypeInfo* struct_info = type_info->getStructInfo();
	if (!struct_info) {
		return error(DiagnosticId::OutOfLineDefinitionNotAClass, class_name_token,
			StringBuilder()
				.append("'")
				.append(class_name)
				.append("' is not a class type in an out-of-line constructor/destructor definition")
				.commit());
	}

	// Parse parameter list
	FlashCpp::ParsedParameterList params;
	auto param_result = parse_parameter_list(params, specs.calling_convention);
	if (param_result.is_error()) {
		return param_result;
	}

	// Skip optional qualifiers (noexcept, const, etc.) using existing helper
	FlashCpp::MemberQualifiers member_quals;
	skip_function_trailing_specifiers(member_quals);

	// Skip trailing requires clause for out-of-line constructor/destructor definitions
	skip_trailing_requires_clause();

	// Find the matching constructor/destructor declaration in the struct
	StructMemberFunction* existing_member = find_ctor_dtor_for_definition(*struct_info, is_destructor, params);

	if (!existing_member) {
		return error(DiagnosticId::OutOfLineDefinitionMismatch, func_name_token,
			StringBuilder()
				.append("Out-of-line definition of '")
				.append(class_name)
				.append(is_destructor ? "::~" : "::")
				.append(class_name)
				.append("' does not match any declaration in the class")
				.commit());
	}

	// = default / = delete out-of-line definition of a constructor/destructor.
	if (peek() == "="_tok) {
		advance(); // consume '='
		if (peek() == "default"_tok) {
			advance(); // consume 'default'
			if (!consume(";"_tok)) {
				return ParseResult::error("Expected ';' after '= default'", peek_info());
			}
			// Constructors and destructors are special member functions, so an
			// out-of-line defaulted definition is valid. Reuse the in-class
			// shape: empty body and implicit inline.
			ASTNode& member_decl = existing_member->function_decl;
			if (member_decl.is<ConstructorDeclarationNode>()) {
				ConstructorDeclarationNode& ctor_decl =
					member_decl.as<ConstructorDeclarationNode>();
				ctor_decl.set_is_implicit(true);
				ctor_decl.set_is_explicitly_defaulted(true);
				ctor_decl.set_is_inline(true);
				auto [block_node, block_ref] = create_node_ref(BlockNode());
				(void)block_ref;
				NameMangling::MangledName mangled =
					NameMangling::generateMangledNameFromNode(
						ctor_decl, {}, NameMangling::ConstructorVariant::Complete);
				ctor_decl.set_mangled_name(mangled.view());
				ctor_decl.set_definition(block_node);
			} else if (member_decl.is<DestructorDeclarationNode>()) {
				DestructorDeclarationNode& dtor_decl =
					member_decl.as<DestructorDeclarationNode>();
				dtor_decl.set_is_inline(true);
				auto [block_node, block_ref] = create_node_ref(BlockNode());
				(void)block_ref;
				NameMangling::MangledName mangled =
					NameMangling::generateMangledNameFromNode(dtor_decl);
				dtor_decl.set_mangled_name(mangled);
				dtor_decl.set_definition(block_node);
			} else {
				return ParseResult::error(
					"Defaulted out-of-line definition does not match a constructor or destructor",
					func_name_token);
			}
			return saved_position.success();
		}
		if (peek() == "delete"_tok) {
			// An out-of-line constructor/destructor is never the first
			// declaration ([dcl.fct.def.delete]/1).
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::DeletedDefinitionNotFirstDeclaration,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(current_token_),
				"Deleted definition must be the first declaration",
				{});
		}
		return ParseResult::error("Expected 'default' or 'delete' after '='", peek_info());
	}

	// Get mutable reference to constructor for adding member initializers
	ConstructorDeclarationNode* ctor_ref = nullptr;
	if (!is_destructor && existing_member->function_decl.is<ConstructorDeclarationNode>()) {
		ctor_ref = &existing_member->function_decl.as<ConstructorDeclarationNode>();
	}

	// FunctionParsingScopeGuard owns all per-function entry/exit work:
	// scope enter/exit, member-context push/pop, 'this' injection (with correct
	// pointer-size 64 bits), and parameter registration from the DEFINITION
	// (C++ allows declaration and definition to use different parameter names).
	// Constructed before the initializer list so that parameter names are in scope
	// for expressions inside the initializer list.
	FlashCpp::FunctionParsingScopeGuard func_guard(*this, true, true,
												   nullptr, class_name_handle, type_info->type_index_,
												   params.parameters, nullptr);

	// For constructors, parse member initializer list
	// Handle function-try-block form: Foo() try : m(v) { ... } catch(...) { ... }
	// The 'try' keyword may precede the ':' initializer list.
	bool has_function_try = !is_destructor && peek() == "try"_tok;
	if (has_function_try) {
		advance();  // consume 'try'
	}
	if (!is_destructor && peek() == ":"_tok) {
		advance();  // consume ':'

		while (!peek().is_eof() &&
			   peek() != "{"_tok &&
			   peek() != ";"_tok) {
			auto init_name_token = advance();
			if (!init_name_token.kind().is_identifier()) {
				return ParseResult::error("Expected member name in initializer list", init_name_token);
			}

			std::string_view init_name = init_name_token.value();

			// Check for template arguments: Base<T>(...) in base class initializer
			if (peek() == "<"_tok) {
				skip_template_arguments();
			}

			bool is_paren = peek() == "("_tok;
			bool is_brace = peek() == "{"_tok;

			if (!is_paren && !is_brace) {
				return ParseResult::error("Expected '(' or '{' after initializer name", peek_info());
			}

			advance();  // consume '(' or '{'
			TokenKind close_kind = [is_paren]() { if (is_paren) return ")"_tok; return "}"_tok; }();

			std::vector<ASTNode> init_args;
			if (peek() != close_kind) {
				do {
					ParseResult arg_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
					if (arg_result.is_error()) {
						return arg_result;
					}
					if (auto arg_node = arg_result.node()) {
						init_args.push_back(*arg_node);
					}
				} while (peek() == ","_tok && (advance(), true));
			}

			if (!consume(close_kind)) {
				return ParseResult::error(is_paren ? "Expected ')' after initializer arguments" : "Expected '}' after initializer arguments", peek_info());
			}

			// Determine if this is a delegating, base class, or member initializer
			if (ctor_ref) {
				bool is_delegating = (init_name == class_name);
				bool is_base_init = false;

				if (is_delegating) {
					// Delegating constructor: ClassName() : ClassName(0, 0) {}
					// In C++11, if a constructor delegates, it CANNOT have other initializers
					if (!ctor_ref->member_initializers().empty() || !ctor_ref->base_initializers().empty()) {
						return ParseResult::error("Delegating constructor cannot have other member or base initializers", init_name_token);
					}
					ctor_ref->set_delegating_initializer(std::move(init_args));
				} else {
					// Check if it's a base class initializer
					for (const auto& base : struct_info->base_classes) {
						if (base.name == init_name) {
							is_base_init = true;
							StringHandle base_name_handle = StringTable::getOrInternStringHandle(init_name);
							ctor_ref->add_base_initializer(base_name_handle, std::move(init_args));
							break;
						}
					}
					if (!is_base_init) {
						StringHandle alias_base_name = resolveAliasBaseInitializerName(
							struct_info,
							StringTable::getOrInternStringHandle(init_name),
							type_info->type_index_);
						if (alias_base_name.isValid()) {
							is_base_init = true;
							ctor_ref->add_base_initializer(alias_base_name, std::move(init_args));
						}
					}
					if (!is_base_init && isReachableVirtualBaseInitializer(struct_info, init_name)) {
						is_base_init = true;
						StringHandle base_name_handle = StringTable::getOrInternStringHandle(init_name);
						ctor_ref->add_base_initializer(base_name_handle, std::move(init_args));
					}

					if (!is_base_init) {
						// Member initializer with brace-init wrapping
						if (is_brace && init_args.empty()) {
							// Empty brace-init (e.g., arr{}): C++ requires value-initialization
							// (zero-init for scalars/arrays). Store an empty InitializerListNode so
							// the constexpr evaluator and IR generator can zero-fill correctly.
							auto [init_list_node, init_list_ref] = create_node_ref(InitializerListNode());
							ctor_ref->add_member_initializer(init_name, init_list_node);
						} else if (is_brace && init_args.size() > 1) {
							// Multiple brace-init args (e.g., arr{a, b, c}): wrap in InitializerListNode
							// so the constexpr evaluator can materialize array/struct members correctly.
							auto [init_list_node, init_list_ref] = create_node_ref(InitializerListNode());
							for (auto& arg : init_args) {
								init_list_ref.add_initializer(arg);
							}
							ctor_ref->add_member_initializer(init_name, init_list_node);
						} else if (!init_args.empty()) {
							ctor_ref->add_member_initializer(init_name, init_args[0]);
						}
					}
				}
			}

			if (!consume(","_tok)) {
				break;
			}
		}
	}

	// Parse function body
	if (peek() != "{"_tok && peek() != "try"_tok) {
		return ParseResult::error("Expected '{' in constructor/destructor definition", current_token_);
	}

	// Parse function body.
	// For the normal try-block form (no initializer list), parse_function_body() handles
	// 'try' directly: it sees 'try', parses the body, then parses the catch clauses.
	// For the 'try :' form (has_function_try && initializer list already consumed),
	// peek() is now at '{', so parse just the block, then manually parse catch clauses.
	// In both cases this is a constructor/destructor, so the TryStatementNode is marked with
	// is_ctor_dtor_function_try so the IR generator emits the C++20 implicit rethrow.
	ParseResult body_result;
	if (has_function_try) {
		// 'try' was already consumed above (before the ':' initializer list).
		// parse_function_body() sees '{', parses the block. Passing true for is_ctor_or_dtor
		// is a no-op here (peek is '{', so parse_block is called) but makes intent explicit.
		body_result = parse_function_body(true /* is_ctor_or_dtor */);
		// Now parse catch clauses and wrap in a TryStatementNode (marked ctor/dtor).
		if (!body_result.is_error() && body_result.node().has_value()) {
			std::vector<ASTNode> catch_clauses;
			while (peek() == "catch"_tok) {
				auto clause_result = parse_one_catch_clause(catch_clauses);
				if (clause_result.is_error()) {
					return clause_result;
				}
			}
			if (catch_clauses.empty()) {
				return ParseResult::error("Expected at least one 'catch' clause after function-try-block", current_token_);
			}
			ASTNode try_block = make_try_block_body(*body_result.node(), std::move(catch_clauses), Token(), true /* is_ctor_or_dtor */);
			body_result = ParseResult::success(try_block);
		}
	} else {
		// Always a ctor/dtor, so pass true so any function-try-block gets the implicit-rethrow flag.
		body_result = parse_function_body(true /* is_ctor_or_dtor */);
	}

	if (body_result.is_error()) {
		return body_result;
	}

	// Set the definition on the existing declaration
	if (body_result.node().has_value()) {
		if (is_destructor && existing_member->function_decl.is<DestructorDeclarationNode>()) {
			DestructorDeclarationNode& dtor = existing_member->function_decl.as<DestructorDeclarationNode>();
			if (!dtor.set_definition(*body_result.node())) {
				return error(DiagnosticId::OutOfLineDefinitionAlreadyDefined, func_name_token,
					StringBuilder()
						.append("Out-of-line definition of '")
						.append(class_name)
						.append("::~")
						.append(class_name)
						.append("' duplicates an existing definition")
						.commit());
			}
			if (specs.is_inline) {
				dtor.set_is_inline(true);
			}
			// Note: Destructors have no parameters, so no need to update parameter nodes
		} else if (ctor_ref) {
			if (!ctor_ref->set_definition(*body_result.node())) {
				return error(DiagnosticId::OutOfLineDefinitionAlreadyDefined, func_name_token,
					StringBuilder()
						.append("Out-of-line definition of '")
						.append(class_name)
						.append("::")
						.append(class_name)
						.append("' duplicates an existing definition")
						.commit());
			}
			if (specs.is_inline) {
				ctor_ref->set_is_inline(true);
			}
			// Update parameter nodes to use definition's parameter names
			// C++ allows declaration and definition to have different parameter names
			ctor_ref->update_parameter_nodes_from_definition(params.parameters);
		}
	}

	FLASH_LOG_FORMAT(Parser, Debug, "parse_out_of_line_constructor_or_destructor: Successfully parsed {}::{}{}()",
					 std::string(class_name), is_destructor ? "~" : "", std::string(class_name));

	// Return success - the existing declaration already has the definition attached
	return saved_position.success();
}

// Helper function to parse and register a type alias (typedef or using) inside a struct/template
// Handles both "typedef Type Alias;" and "using Alias = Type;" syntax
// Also handles inline definitions: "typedef struct { ... } Alias;"
// Also handles using-declarations: "using namespace::name;" (member access import)
// Returns ParseResult with no node on success, error on failure
ParseResult Parser::finalize_static_member_init(StructStaticMember* static_member,
												std::optional<ASTNode> init_expr,
												DeclarationNode& decl_node,
												const Token& name_token,
												ScopedTokenPosition& saved_position) {
	ASTNode return_type_node = decl_node.type_node();
	auto [var_decl_node, var_decl_ref] = emplace_node_ref<DeclarationNode>(return_type_node, name_token);
	if (decl_node.has_mangled_name()) {
		var_decl_ref.set_mangled_name(decl_node.mangled_name());
	}
	// The replacement declaration represents the same out-of-line declarator-id,
	// so it keeps the owner identity and its spelling lookup key.
	if (decl_node.has_qualified_declarator_owner_id()) {
		var_decl_ref.set_qualified_declarator_owner_id(decl_node.qualified_declarator_owner_id());
	}
	if (decl_node.has_qualified_declarator_owner()) {
		var_decl_ref.set_qualified_declarator_owner(decl_node.qualified_declarator_owner());
	}

	if (init_expr.has_value()) {
		static_member->initializer = *init_expr;
		auto [var_node, var_ref] = emplace_node_ref<VariableDeclarationNode>(var_decl_node, *init_expr);
		return saved_position.success(var_node);
	}

	// Empty brace init - create a zero literal matching the static member's type
	TypeCategory member_type = static_member->memberType();
	unsigned char member_size_bits = static_cast<unsigned char>(static_member->size * 8);
	if (member_size_bits == 0) {
		member_size_bits = 32;
	}
	NumericLiteralValue zero_value;
	std::string_view zero_str;
	if (isFloatingPointType(member_type)) {
		zero_value = 0.0;
		zero_str = "0.0"sv;
	} else {
		zero_value = 0ULL;
		zero_str = "0"sv;
	}
	Token zero_token(Token::Type::Literal, zero_str, 0, 0, 0);
	auto literal = emplace_node<ExpressionNode>(NumericLiteralNode(zero_token, zero_value, member_type, TypeQualifier::None, member_size_bits));
	auto [var_node, var_ref] = emplace_node_ref<VariableDeclarationNode>(var_decl_node, literal);
	return saved_position.success(var_node);
}
