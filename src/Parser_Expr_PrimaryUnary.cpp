#include "Parser.h"
#include "AstTraversal.h"
#include "CallNodeHelpers.h"
#include "ConstExprEvaluator.h"
#include "LazyMemberResolver.h"
#include "NameMangling.h"
#include "OverloadResolution.h"
#include "TypeTraitEvaluator.h"
#include "CanonicalShapeTelemetry.h"
#include <atomic>

namespace {

// Classify whether a qualified type-id placeholder (e.g. `Owner::name`) actually names a
// data member rather than a nested type/alias. The `sizeof(...)` parser path needs to
// distinguish this so it can route the operand to expression parsing instead of trusting
// the placeholder as a type-id. This replaces the previous brittle "name contains ::"
// heuristic and obviates the late-stage `tryGetConstexprQualifiedMemberSizeBytes`
// recovery in the constexpr evaluator.
//
// Returns true iff the qualified name resolves to a *data* member (static or non-static)
// of a known struct/class. Returns false if it cannot be resolved (e.g. truly a nested
// type, or a dependent name awaiting instantiation).
//
// NOTE: `Parser_Expr_QualLookup.cpp` (around the `QualifiedIdentifierNode` branch of
// `get_expression_type`) performs a structurally similar lookup but builds a full
// `TypeSpecifierNode` for the resolved member rather than a yes/no classification. The
// two helpers are kept separate intentionally — they have different return shapes and
// the parser-side classifier here is intentionally minimal so it can stay in this
// translation unit and avoid pulling extra headers into the qualified-id resolution path.
bool qualifiedNameNamesDataMember(std::string_view qualified_name) {
	const size_t sep_pos = qualified_name.rfind("::");
	if (sep_pos == std::string_view::npos) {
		return false;
	}

	const std::string_view struct_name = qualified_name.substr(0, sep_pos);
	const std::string_view member_name = qualified_name.substr(sep_pos + 2);
	if (struct_name.empty() || member_name.empty()) {
		return false;
	}

	const StringHandle struct_name_handle = StringTable::getOrInternStringHandle(struct_name);
	const auto& types_by_name = getTypesByNameMap();
	auto struct_type_it = types_by_name.find(struct_name_handle);
	if (struct_type_it == types_by_name.end() || !struct_type_it->second->isStruct()) {
		return false;
	}

	const StructTypeInfo* struct_info = struct_type_it->second->getStructInfo();
	if (struct_info == nullptr) {
		return false;
	}

	const StringHandle member_name_handle = StringTable::getOrInternStringHandle(member_name);

	if (auto [static_member, owner_struct] = struct_info->findStaticMemberRecursive(member_name_handle);
		static_member != nullptr && owner_struct != nullptr) {
		return true;
	}

	if (auto member_result = FlashCpp::gLazyMemberResolver.resolve(
			struct_type_it->second->type_index_, member_name_handle);
		member_result) {
		return true;
	}

	return false;
}

} // namespace

std::optional<StringHandle> SemanticValidation::findInvalidSizeofTypeOperand(const TypeSpecifierNode& type_spec, SizeofOperandDependence dependence) {
	if (type_spec.runtime_pointer_depth() > 0) {
		return std::nullopt;
	}

	auto invalid_name = [&]() -> std::optional<StringHandle> {
		StringHandle structured_name = getStructuredTypeName(type_spec);
		return structured_name.isValid() ? structured_name : type_spec.token().handle();
	};

	if (typeSpecStillUsesDependentPlaceholder(type_spec)) {
		return dependence == SizeofOperandDependence::Reject ? invalid_name() : std::nullopt;
	}

	const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(type_spec.type_index());
	const TypeCategory category = resolved_alias.type_index.is_valid() ? resolved_alias.typeEnum() : type_spec.category();
	if (category == TypeCategory::Void || category == TypeCategory::Function || type_spec.has_unsized_outer_array_dimension()) {
		return invalid_name();
	}
	if (FrontendContext* active = FrontendContext::active()) {
		noteCanonicalShapeImport(active->canonicalTypes(), type_spec, CanonicalShapeSite::Parser_Expr_PrimaryUnary_Derived);
	}
	for (size_t extent : type_spec.array_dimensions()) {
		if (extent == 0) {
			return invalid_name();
		}
	}
	// An interleaved ordered declarator has no complete flat array projection
	// to inspect; its object size is the canonical answer the sizeof path uses.
	// A shape that cannot be sized there has no object size here either.
	if (type_spec.has_ordered_declarator() && getTypeSpecSizeBits(type_spec) <= 0) {
		return invalid_name();
	}

	const TypeInfo* terminal_type_info = resolved_alias.terminal_type_info;
	if (terminal_type_info == nullptr && resolved_alias.type_index.is_valid()) {
		terminal_type_info = tryGetTypeInfo(resolved_alias.type_index);
	}
	if (terminal_type_info != nullptr && terminal_type_info->isStruct()) {
		const StructTypeInfo* struct_info = terminal_type_info->getStructInfo();
		if (struct_info == nullptr || !struct_info->hasCompleteObjectLayout()) {
			return invalid_name();
		}
	}

	return std::nullopt;
}

std::optional<StringHandle> SemanticValidation::findInvalidConcreteSizeofTypeOperand(const ASTNode& root, SizeofOperandDependence dependence) {
	std::optional<StringHandle> invalid_type_name;
	AstTraversal::visitASTWithDecisions(root, [&](const ASTNode& current) {
		const SizeofExprNode* sizeof_expression = nullptr;
		if (current.is<SizeofExprNode>()) {
			sizeof_expression = &current.as<SizeofExprNode>();
		} else if (current.is<ExpressionNode>()) {
			sizeof_expression = std::get_if<SizeofExprNode>(&current.as<ExpressionNode>());
		}
		if (sizeof_expression == nullptr || !sizeof_expression->is_type() ||
			!sizeof_expression->type_or_expr().is<TypeSpecifierNode>()) {
			return AstTraversal::VisitDecision::Continue;
		}

		invalid_type_name = findInvalidSizeofTypeOperand(sizeof_expression->type_or_expr().as<TypeSpecifierNode>(), dependence);
		return invalid_type_name.has_value() ? AstTraversal::VisitDecision::Stop : AstTraversal::VisitDecision::Continue;
	});
	return invalid_type_name;
}

ParseResult Parser::parse_return_statement() {
	auto current_token_opt = peek_info();
	if (current_token_opt.type() != Token::Type::Keyword ||
		current_token_opt.value() != "return") {
		return error(DiagnosticId::UnexpectedToken, current_token_opt,
					 "Expected 'return' keyword");
	}
	Token return_token = current_token_opt;
	FLASH_LOG_FORMAT(Parser, Debug, "parse_return_statement: About to consume 'return'. current_token={}, peek={}",
					 std::string(current_token_.value()),
					 !peek().is_eof() ? std::string(peek_info().value()) : "N/A");
	advance(); // Consume the 'return' keyword

	FLASH_LOG_FORMAT(Parser, Debug, "parse_return_statement: Consumed 'return'. current_token={}, peek={}",
					 std::string(current_token_.value()),
					 !peek().is_eof() ? std::string(peek_info().value()) : "N/A");

	// Parse the return expression (if any)
	ParseResult return_expr_result;
	auto next_token_opt = peek_info();
	if ((next_token_opt.type() != Token::Type::Punctuator ||
		 next_token_opt.value() != ";")) {
		FLASH_LOG_FORMAT(Parser, Debug, "parse_return_statement: About to parse_expression. current_token={}, peek={}",
						 std::string(current_token_.value()),
						 !peek().is_eof() ? std::string(peek_info().value()) : "N/A");
		return_expr_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (return_expr_result.is_error()) {
			return return_expr_result;
		}
	}

	// Consume the semicolon
	if (!consume(";"_tok)) {
		return error(DiagnosticId::MissingSemicolon, peek_info(),
					 "Missing semicolon(;) after return statement");
	}

	if (return_expr_result.has_value()) {
		return ParseResult::success(
			emplace_node<ReturnStatementNode>(return_expr_result.node(), return_token));
	} else {
		return ParseResult::success(emplace_node<ReturnStatementNode>(std::nullopt, return_token));
	}
}

// Helper function for parsing C++ cast operators: static_cast, dynamic_cast, const_cast, reinterpret_cast
// Consolidates the duplicated parsing logic for all four cast types
ParseResult Parser::parse_cpp_cast_expression(CppCastKind kind, std::string_view cast_name, const Token& cast_token) {
	// Expect '<'
	if (peek() != "<"_tok) {
		return ParseResult::error(std::string(StringBuilder().append("Expected '<' after '").append(cast_name).append("'").commit()), current_token_);
	}
	advance(); // consume '<'

	// Parse the target type
	ParseResult type_result = parse_type_specifier();
	if (type_result.is_error() || !type_result.node().has_value()) {
		return ParseResult::error(std::string(StringBuilder().append("Expected type in ").append(cast_name).commit()), current_token_);
	}

	// Parse pointer/reference declarators: *, **, &, && (ptr-operator in C++20 grammar)
	TypeSpecifierNode& type_spec = type_result.node()->as<TypeSpecifierNode>();
	consume_cast_type_id_postfix_modifiers(type_spec);

	// Handle member object pointer type: T ClassName::* or T ClassTemplate<Args>::*
	// e.g., static_cast<int S::*>(nullptr)
	if (peek().is_identifier()) {
		SaveHandle mop_save = save_token_position();
		Token mop_class_token = peek_info();
		advance(); // consume potential class name
		const MemberPointerOwnerParse owner = parseMemberPointerOwnerAfterName(mop_class_token);
		if (peek() == "::"_tok) {
			advance(); // consume '::'
			if (peek() == "*"_tok) {
				advance(); // consume '*'
				// The flat MemberObjectPointer category cannot carry the pointee.
				// Keep the pre-rewrite pointee specifier as syntax so the canonical
				// adapter can import a structural member object pointer.
				TypeSpecifierNode pointee_syntax = type_spec;
				ASTNode pointee_node = emplace_node<TypeSpecifierNode>(std::move(pointee_syntax));
				type_spec.set_type_index(nativeTypeIndex(TypeCategory::MemberObjectPointer));
				type_spec.set_size_in_bits(64);
				type_spec.limit_pointer_depth(0);
				applyMemberPointerOwner(type_spec, owner);
				type_spec.set_member_object_pointee(&pointee_node.as<TypeSpecifierNode>());
				discard_saved_token(mop_save);
			} else {
				restore_token_position(mop_save);
			}
		} else {
			restore_token_position(mop_save);
		}
	}

	// Handle member function pointer type inside parens: (ClassName::*)(params...)
	// e.g., static_cast<int (S::*)()>(nullptr)
	if (!type_spec.is_member_object_pointer() && peek() == "("_tok) {
		SaveHandle mfp_save = save_token_position();
		advance(); // consume '('
		if (peek().is_identifier()) {
			Token mfp_class_token = peek_info();
			advance(); // consume class name
			const MemberPointerOwnerParse owner = parseMemberPointerOwnerAfterName(mfp_class_token);
			if (peek() == "::"_tok) {
				advance(); // consume '::'
				if (peek() == "*"_tok) {
					advance(); // consume '*'
					if (peek() == ")"_tok) {
						advance(); // consume ')'
						if (peek() == "("_tok) {
							advance(); // consume '('
							std::vector<FunctionType> mfp_params;
							bool mfp_is_variadic = false;
							bool param_ok = parse_function_type_parameter_list(mfp_params, mfp_is_variadic);
							if (param_ok && peek() == ")"_tok) {
								advance(); // consume ')'
								FlashCpp::MemberQualifiers qualifiers;
								FlashCpp::FunctionSpecifiers specifiers;
								ParseResult qualifier_result =
									parse_function_type_qualifiers(qualifiers, specifiers);
								if (qualifier_result.is_error()) {
									return qualifier_result;
								}
								FunctionSignature mfp_sig;
								mfp_sig.setReturnType(makeFunctionType(type_spec));
								mfp_sig.return_type_index = type_spec.type_index();
								mfp_sig.return_pointer_depth = static_cast<int>(type_spec.runtime_pointer_depth());
								mfp_sig.return_reference_qualifier = type_spec.reference_qualifier();
								mfp_sig.setParameterTypes(std::move(mfp_params));
								mfp_sig.is_variadic = mfp_is_variadic;
								apply_parsed_function_type_qualifiers(
									mfp_sig, qualifiers, specifiers);
								type_spec.set_type_index(nativeTypeIndex(TypeCategory::MemberFunctionPointer));
								type_spec.set_size_in_bits(64);
								type_spec.limit_pointer_depth(0);
								type_spec.set_function_signature(mfp_sig);
								applyMemberPointerOwner(type_spec, owner);
								discard_saved_token(mfp_save);
							} else {
								restore_token_position(mfp_save);
							}
						} else {
							restore_token_position(mfp_save);
						}
					} else {
						restore_token_position(mfp_save);
					}
				} else {
					restore_token_position(mfp_save);
				}
			} else {
				restore_token_position(mfp_save);
			}
		} else {
			restore_token_position(mfp_save);
		}
	}

	// Parenthesized abstract-declarator group, e.g. static_cast<int(*)[3]>(v).
	// Checked after the member-pointer forms so (S::*) spellings keep their path.
	if (!type_spec.is_member_object_pointer() && !type_spec.is_member_function_pointer()) {
		consume_cast_type_id_paren_declarator(type_spec);
	}

	// Expect '>'
	if (peek() != ">"_tok) {
		return ParseResult::error(std::string(StringBuilder().append("Expected '>' after type in ").append(cast_name).commit()), current_token_);
	}
	advance(); // consume '>'

	// Expect '('
	if (!consume("("_tok)) {
		return ParseResult::error(std::string(StringBuilder().append("Expected '(' after ").append(cast_name).append("<Type>").commit()), current_token_);
	}

	// Parse the expression to cast
	ParseResult expr_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
	if (expr_result.is_error() || !expr_result.node().has_value()) {
		return ParseResult::error(std::string(StringBuilder().append("Expected expression in ").append(cast_name).commit()), current_token_);
	}

	// Expect ')'
	if (!consume(")"_tok)) {
		return ParseResult::error(std::string(StringBuilder().append("Expected ')' after ").append(cast_name).append(" expression").commit()), current_token_);
	}

	// Create the appropriate cast node based on the kind
	ASTNode cast_expr;
	switch (kind) {
	case CppCastKind::Static:
		cast_expr = emplace_node<ExpressionNode>(
			StaticCastNode(*type_result.node(), *expr_result.node(), cast_token, StaticCastNode::Form::StaticCast));
		break;
	case CppCastKind::Dynamic:
		cast_expr = emplace_node<ExpressionNode>(
			DynamicCastNode(*type_result.node(), *expr_result.node(), cast_token));
		break;
	case CppCastKind::Const:
		cast_expr = emplace_node<ExpressionNode>(
			ConstCastNode(*type_result.node(), *expr_result.node(), cast_token));
		break;
	case CppCastKind::Reinterpret:
		cast_expr = emplace_node<ExpressionNode>(
			ReinterpretCastNode(*type_result.node(), *expr_result.node(), cast_token));
		break;
	}

	// Apply postfix operators (e.g., .operator<=>(), .member, etc.)
	return apply_postfix_operators(cast_expr);
}

ParseResult Parser::parse_unary_expression(ExpressionContext context) {
#if WITH_PARSER_RUNTIME_STATS
	FLASHCPP_PARSER_RUNTIME_PHASE(UnaryExpression);
#endif

	// Check for 'static_cast' keyword
	if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "static_cast") {
		Token cast_token = current_token_;
		advance(); // consume 'static_cast'
		return parse_cpp_cast_expression(CppCastKind::Static, "static_cast", cast_token);
	}

	// Check for 'dynamic_cast' keyword
	if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "dynamic_cast") {
		Token cast_token = current_token_;
		advance(); // consume 'dynamic_cast'
		return parse_cpp_cast_expression(CppCastKind::Dynamic, "dynamic_cast", cast_token);
	}

	// Check for 'const_cast' keyword
	if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "const_cast") {
		Token cast_token = current_token_;
		advance(); // consume 'const_cast'
		return parse_cpp_cast_expression(CppCastKind::Const, "const_cast", cast_token);
	}

	// Check for 'reinterpret_cast' keyword
	if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "reinterpret_cast") {
		Token cast_token = current_token_;
		advance(); // consume 'reinterpret_cast'
		return parse_cpp_cast_expression(CppCastKind::Reinterpret, "reinterpret_cast", cast_token);
	}

	// Check for C-style cast: (Type)expression
	// This must be checked before parse_primary_expression() which handles parenthesized expressions
	if (current_token_.type() == Token::Type::Punctuator && current_token_.value() == "(") {
#if WITH_PARSER_RUNTIME_STATS
		if (runtime_stats_enabled_) {
			++runtime_stats_.unary_c_style_cast_probes;
		}
#endif
		// Save position to potentially backtrack if this isn't a cast
		SaveHandle saved_pos = save_token_position();
		advance(); // consume '('

		// Save the position and build the qualified type name for concept checking
		// This is needed because parse_type_specifier() may parse a qualified name
		// like std::__detail::__class_or_enum but only return the last component in the token
		SaveHandle pre_type_pos = save_token_position();
		StringBuilder qualified_type_name;

		// Build qualified name by collecting identifiers and :: tokens
		while (!peek().is_eof()) {
			if (peek().is_identifier()) {
				qualified_type_name.append(peek_info().value());
				advance();
				// Check for :: to continue qualified name
				if (peek() == "::"_tok) {
					qualified_type_name.append("::");
					advance();
				} else {
					break;
				}
			} else {
				break;
			}
		}
		std::string_view qualified_name_view = qualified_type_name.commit();

		// Restore position to parse the type properly
		restore_token_position(pre_type_pos);

		// Try to parse as type
		ParseResult type_result = parse_type_specifier();

		if (!type_result.is_error() && type_result.node().has_value()) {
			TypeSpecifierNode& type_spec = type_result.node()->as<TypeSpecifierNode>();

			// A cast target is a type-id (C++20 [expr.cast]/1), so it shares the
			// abstract-declarator grammar with sizeof, alignof and trait operands.
			// That grammar owns `T C::*`, `T* C::*` and `T (C::*)()`. A postfix
			// cv-qualifier on the base type is still consumed before the chain.
			type_spec.add_cv_qualifier(parse_cv_qualifiers());
			skip_noop_gnu_qualifiers();
			consume_type_id_abstract_declarators(type_spec);
			consume_type_id_parenthesized_declarator_followup(type_spec);
			normalizeCastTypeIdMemberObjectPointer(type_spec);
			if (consume(")"_tok)) {
				// Before treating this as a C-style cast, verify that the type is actually valid.
				// If type_spec is UserDefined with type_index 0, it means parse_type_specifier()
				// found an unknown identifier and created a placeholder. This is likely a variable
				// name in a parenthesized expression (e.g., "(x) < 8"), not a type cast.
				// We should backtrack and let parse_primary_expression handle it.
				bool is_valid_type = true;
				if (type_spec.category() == TypeCategory::UserDefined && !type_spec.type_index().is_valid()) {
					// Check if the token looks like a known type or is in a template context
					// In template bodies, UserDefined with index 0 can be a valid template parameter placeholder
					if (!(parsing_template_depth_ > 0)) {
						// Not in a template body, so this is likely a variable, not a type
						is_valid_type = false;
					}
				}

				// Check if this "type" is actually a concept - concepts evaluate to boolean
				// and should not be treated as C-style casts.
				// Example: (std::same_as<T, int>) && other_constraint
				// Here, same_as<T, int> is a concept, not a type to cast to.
				if (is_valid_type && type_spec.token().type() == Token::Type::Identifier) {
					std::string_view type_name = type_spec.token().value();
					auto concept_opt = gConceptRegistry.lookupConcept(type_name);
					if (!concept_opt.has_value() && !qualified_name_view.empty()) {
						// Try looking up by the full qualified name
						concept_opt = gConceptRegistry.lookupConcept(qualified_name_view);
					}
					if (concept_opt.has_value()) {
						// This is a concept, not a type - don't treat as C-style cast
						is_valid_type = false;
						FLASH_LOG_FORMAT(Parser, Debug, "Parenthesized expression is a concept '{}', not a C-style cast",
										 qualified_name_view.empty() ? type_name : qualified_name_view);
					}
				}

				if (is_valid_type) {
					// This is a C-style cast: (Type)expression
					Token cast_token = Token(Token::Type::Punctuator, "cast"sv,
											 current_token_.line(), current_token_.column(),
											 current_token_.file_index());

					// Parse the expression to cast
					ParseResult expr_result = parse_unary_expression(ExpressionContext::Normal);
					if (expr_result.is_error() || !expr_result.node().has_value()) {
						// Failed to parse expression after what looked like a cast.
						// This means (identifier) was actually a parenthesized expression,
						// not a C-style cast. Fall through to line 291 which restores position.
					} else {
						discard_saved_token(saved_pos);
#if WITH_PARSER_RUNTIME_STATS
						if (runtime_stats_enabled_) {
							++runtime_stats_.unary_c_style_cast_successes;
						}
#endif
						// Create a StaticCastNode (C-style casts behave like static_cast in most cases)
						auto cast_expr = emplace_node<ExpressionNode>(StaticCastNode(*type_result.node(), *expr_result.node(), cast_token, StaticCastNode::Form::CStyleCast));

						// Apply postfix operators (e.g., .operator<=>(), .member, etc.)
						return apply_postfix_operators(cast_expr);
					}
				}
				// If not a valid type, fall through to restore position and try as expression
			}
		}

		// Not a cast, restore position and continue to parse_primary_expression
#if WITH_PARSER_RUNTIME_STATS
		if (runtime_stats_enabled_) {
			++runtime_stats_.unary_c_style_cast_backtracks;
		}
#endif
		restore_token_position(saved_pos);
	}

	// Check for '::new' or '::delete' - globally qualified new/delete
	// This is used in standard library (e.g., concepts header) to call global operator new/delete
	[[maybe_unused]] bool is_global_scope_qualified = false;
	if (current_token_.type() == Token::Type::Punctuator && current_token_.value() == "::") {
		// Check if the NEXT token is 'new' or 'delete' (use peek_token(1) to look ahead)
		auto next = peek_info(1);
		if (next.type() == Token::Type::Keyword &&
			(next.value() == "new" || next.value() == "delete")) {
			advance(); // consume '::'
			is_global_scope_qualified = true;
			// Fall through to handle 'new' or 'delete' below
		}
	}

	// Check for 'throw' keyword - throw expressions are valid unary expressions
	// Handles patterns like: (throw bad_optional_access()) or expr ? throw : value
	if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "throw") {
		Token throw_token = current_token_;
		advance(); // consume 'throw'

		// Check if this is a rethrow (throw followed by non-expression punctuator)
		// Rethrow: throw; or throw ) or throw : etc.
		auto next = peek_info();
		if ((next.type() == Token::Type::Punctuator &&
			 (next.value() == ";" || next.value() == ")" || next.value() == ":" || next.value() == ","))) {
			// Rethrow expression - no operand
			return ParseResult::success(emplace_node<ExpressionNode>(
				ThrowExpressionNode(throw_token)));
		}

		// Parse the expression to throw
		// Use assignment precedence (2) since throw is a unary operator
		ParseResult expr_result = parse_expression(2, ExpressionContext::Normal);
		if (expr_result.is_error()) {
			return expr_result;
		}

		return ParseResult::success(emplace_node<ExpressionNode>(
			ThrowExpressionNode(*expr_result.node(), throw_token)));
	}

	// Check for 'new' keyword (handles both 'new' and '::new')
	if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "new") {
		advance(); // consume 'new'

		// Check for placement new: new (args...) Type
		// Placement new can have multiple arguments: new (arg1, arg2, ...) Type
		TemplateVector<ASTNode, 2> all_placement_args;
		if (peek() == "("_tok) {
			// This could be placement new or constructor call
			// We need to look ahead to distinguish:
			// - new (expr) Type      -> placement new (single arg)
			// - new (arg1, arg2) Type -> placement new (multiple args)
			// - new Type(args)       -> constructor call
			//
			// Strategy: Try to parse as placement new first
			// Parse comma-separated arguments until ')'
			// Then check if followed by a type keyword/identifier
			// If yes, it's placement new; otherwise, backtrack

			ScopedTokenPosition saved_position(*this);
			advance(); // consume '('

			// Parse placement arguments (comma-separated expressions)
			ChunkedVector<ASTNode, 128, 256> placement_args;
			bool parse_error = false;

			if (peek() != ")"_tok) {
				while (true) {
					ParseResult arg_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
					if (arg_result.is_error()) {
						parse_error = true;
						break;
					}

					if (auto arg_node = arg_result.node()) {
						placement_args.push_back(*arg_node);
					}

					if (peek() == ","_tok) {
						advance(); // consume ','
					} else {
						break;
					}
				}
			}

			// Check for closing ')' and then a type
			if (!parse_error &&
				peek() == ")"_tok) {
				advance(); // consume ')'

				// Check if next token looks like a type (not end of expression)
				if (!peek().is_eof() &&
					(peek().is_keyword() ||
					 peek().is_identifier())) {
					// This is placement new – store all placement arguments
					for (const auto& arg : placement_args) {
						all_placement_args.push_back(arg);
					}
					saved_position.success();  // Discard saved position

					// Emit warning if <new> header was not included
					if (!context_.hasIncludedHeader("new")) {
						FLASH_LOG(Parser, Warning, "placement new used without '#include <new>'. ",
								  "This is a compiler extension. ",
								  "Standard C++ requires: void* operator new(std::size_t, void*);");
					}
				}
				// If not a type, the destructor will restore the position
			}
			// If failed to parse, the destructor will restore the position
		}

		// Parse the type
		ParseResult type_result = parse_type_specifier();
		if (type_result.is_error()) {
			return type_result;
		}

		auto type_node = type_result.node();
		if (!type_node.has_value()) {
			return ParseResult::error("Expected type after 'new'", current_token_);
		}

		// [expr.new] new-type-id: ptr-operators belong to the allocated type.
		// new int* is one int*, and new int*[n] is an array of int*.
		if (type_node->is<TypeSpecifierNode>()) {
			TypeSpecifierNode& allocated_type = type_node->as<TypeSpecifierNode>();
			while (peek() == "*"_tok) {
				advance();
				allocated_type.add_pointer_level(parse_cv_qualifiers());
			}
		}

		std::optional<ParseResult> initializer_parse_error;
		auto parse_new_initializer_args = [&](TokenKind closing_token_kind, std::string_view expected_closing_error, bool allow_trailing_comma) -> std::optional<ChunkedVector<ASTNode, 128, 256>> {
			ChunkedVector<ASTNode, 128, 256> args;

			if (peek() != closing_token_kind) {
				while (true) {
					ParseResult arg_result;
					// Check for nested braces (aggregate initializers) when parsing brace-init
					if (allow_trailing_comma && peek() == "{"_tok) {
						arg_result = parse_brace_initializer(type_node->as<TypeSpecifierNode>());
					} else {
						arg_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
					}
					if (arg_result.is_error()) {
						initializer_parse_error = std::move(arg_result);
						return std::nullopt;
					}

					if (auto arg_node = arg_result.node()) {
						if (peek() == "..."_tok) {
							Token ellipsis_token = peek_info();
							advance(); // consume '...'

							auto pack_expr = emplace_node<ExpressionNode>(
								PackExpansionExprNode(*arg_node, ellipsis_token));
							args.push_back(pack_expr);
						} else {
							args.push_back(*arg_node);
						}
					}

					if (peek() == ","_tok) {
						advance(); // consume ','
						if (allow_trailing_comma && peek() == closing_token_kind) {
							break;
						}
					} else {
						break;
					}
				}
			}

			if (!consume(closing_token_kind)) {
				initializer_parse_error = ParseResult::error(std::string(expected_closing_error), current_token_);
				return std::nullopt;
			}

			return args;
		};

		// Check for array allocation: new Type[size] or new Type[size]{initializers}
		if (peek() == "["_tok) {
			advance(); // consume '['

			// Parse the size expression
			ParseResult size_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
			if (size_result.is_error()) {
				return size_result;
			}

			if (!consume("]"_tok)) {
				return ParseResult::error("Expected ']' after array size", current_token_);
			}

			// C++11: Check for initializer list after array size: new Type[n]{init...}
			// This allows aggregate initialization of array elements
			ChunkedVector<ASTNode, 128, 256> array_initializers;
			bool has_array_brace_init = false;
			if (peek() == "{"_tok) {
				has_array_brace_init = true;
				advance(); // consume '{'

				auto inits = parse_new_initializer_args("}"_tok, "Expected '}' after array initializer list", true);
				if (!inits.has_value()) {
					return std::move(*initializer_parse_error);
				}
				array_initializers = std::move(*inits);
			}

			// Pass array initializers to code generator
			auto new_expr = emplace_node<ExpressionNode>(
				NewExpressionNode(*type_node, /*is_array=*/true, size_result.node(), std::move(array_initializers), std::move(all_placement_args), /*has_value_init=*/has_array_brace_init, /*is_brace_init=*/has_array_brace_init));
			return ParseResult::success(new_expr);
		}
		// Check for constructor call: new Type(args)
		else if (peek() == "("_tok) {
			advance(); // consume '('

			auto args = parse_new_initializer_args(")"_tok, "Expected ')' after constructor arguments", false);
			if (!args.has_value()) {
				return std::move(*initializer_parse_error);
			}

			auto new_expr = emplace_node<ExpressionNode>(
				NewExpressionNode(*type_node, /*is_array=*/false, std::nullopt, std::move(*args), all_placement_args, /*has_value_init=*/true, /*is_brace_init=*/false));
			return ParseResult::success(new_expr);
		}
		// Check for brace initialization: new Type{args}
		else if (peek() == "{"_tok) {
			advance(); // consume '{'

			auto args = parse_new_initializer_args("}"_tok, "Expected '}' after brace initializer", true);
			if (!args.has_value()) {
				return std::move(*initializer_parse_error);
			}

			auto new_expr = emplace_node<ExpressionNode>(
				NewExpressionNode(*type_node, /*is_array=*/false, std::nullopt, std::move(*args), std::move(all_placement_args), /*has_value_init=*/true, /*is_brace_init=*/true));
			return ParseResult::success(new_expr);
		}
		// Simple new: new Type
		else {
			auto new_expr = emplace_node<ExpressionNode>(
				NewExpressionNode(*type_node, /*is_array=*/false, std::nullopt, {}, std::move(all_placement_args), /*has_value_init=*/false, /*is_brace_init=*/false));
			return ParseResult::success(new_expr);
		}
	}

	// Check for 'delete' keyword
	if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "delete") {
		advance(); // consume 'delete'

		// Check for array delete: delete[]
		bool is_array = false;
		if (peek() == "["_tok) {
			advance(); // consume '['
			if (!consume("]"_tok)) {
				return ParseResult::error("Expected ']' after 'delete['", current_token_);
			}
			is_array = true;
		}

		// Parse the expression to delete
		ParseResult expr_result = parse_unary_expression(ExpressionContext::Normal);
		if (expr_result.is_error()) {
			return expr_result;
		}

		if (auto expr_node = expr_result.node()) {
			auto delete_expr = emplace_node<ExpressionNode>(
				DeleteExpressionNode(*expr_node, is_array));
			return ParseResult::success(delete_expr);
		}
	}

	// Check for 'sizeof' keyword
	if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "sizeof"sv) {
		// Handle sizeof operator: sizeof(type) or sizeof(expression)
		// Also handle sizeof... operator: sizeof...(pack_name)
		Token sizeof_token = current_token_;
		advance(); // consume 'sizeof'

		// Check for ellipsis to determine if this is sizeof... (parameter pack)
		bool is_sizeof_pack = false;
		if (current_token_.kind() == "..."_tok) {
			advance(); // consume '...'
			is_sizeof_pack = true;
		}

		if (!consume("("_tok)) {
			return ParseResult::error("Expected '(' after 'sizeof'", current_token_);
		}

		if (is_sizeof_pack) {
			// Parse sizeof...(pack_name)
			if (!peek().is_identifier()) {
				return ParseResult::error("Expected parameter pack name after 'sizeof...('", current_token_);
			}

			Token pack_name_token = peek_info();
			std::string_view pack_name = pack_name_token.value();
			advance(); // consume pack name

			if (!consume(")"_tok)) {
				return ParseResult::error("Expected ')' after sizeof... pack name", current_token_);
			}

			auto sizeof_pack_expr = emplace_node<ExpressionNode>(SizeofPackNode(pack_name, sizeof_token));
			return ParseResult::success(sizeof_pack_expr);
		} else {
			// Try to parse as a type first
			SaveHandle saved_pos = save_token_position();

			// If 'typename' is explicit, the user has unambiguously written a type-id.
			// In that case we must trust parse_type_specifier and must NOT fall through to
			// expression parsing (which would fail for dependent types like
			// sizeof(typename holder<char, identity, T>::value_type)).
			bool has_typename_keyword = (peek() == "typename"_tok);

			// A non-type template parameter starts an expression, including during
			// body replay where only the concrete substitution may retain its kind.
			// Inspect the first token so decltype(Value) still takes the type-id path.
			bool starts_value_parameter = false;
			if (peek().is_identifier()) {
				const StringHandle operand_name = peek_info().handle();
				const auto parameter_kind = currentTemplateParamKind(operand_name);
				if (parameter_kind.has_value()) {
					starts_value_parameter = *parameter_kind == TemplateParameterKind::NonType;
				} else {
					for (const auto& substitution : template_param_substitutions_) {
						if (substitution.param_name == operand_name) {
							starts_value_parameter = substitution.is_value_param;
							break;
						}
					}
				}
			}
			ParseResult type_result;
			if (!starts_value_parameter) {
				type_result = parse_type_specifier();
			}

			// If we successfully parsed a type, check for pointer/reference declarators
			// This handles sizeof(void *), sizeof(int **), sizeof(Foo &), etc.
			bool is_complete_type = false;
			if (!type_result.is_error() && type_result.node().has_value()) {
				// Parse pointer/reference declarators (ptr-operator in C++20 grammar)
				TypeSpecifierNode& type_spec = type_result.node()->as<TypeSpecifierNode>();
				consume_type_id_abstract_declarators(type_spec);
				consume_type_id_parenthesized_declarator_followup(type_spec);

				// Now check if ')' follows
				if (peek() == ")"_tok) {
					is_complete_type = true;

					// When 'typename' was explicitly written, the programmer has stated this
					// is a type-id (C++20 [temp.res]/2).  Skip the heuristic that would
					// otherwise fall through to expression parsing for dependent qualified types
					// such as sizeof(typename Foo<T>::type) where Foo<T>::type is unresolved.
					if (!has_typename_keyword) {
						// Reject unresolved qualified names (e.g., Foo::val) that the type parser
						// consumed as a qualified type name placeholder (UserDefined, size 0).
						// When the token is a known struct name but the result is UserDefined (not Struct),
						// parse_type_specifier consumed Foo::member as a single identifier and failed to
						// resolve it as a type.  Fall through to expression parsing so sizeof can
						// look up the struct member via QualifiedIdentifierNode.
						if (type_spec.category() == TypeCategory::UserDefined && type_spec.size_in_bits() == 0 &&
							type_spec.token().type() == Token::Type::Identifier) {
							// Decide whether the placeholder is actually a type-id. We trust it as a
							// type when the parsed TypeInfo represents a struct or template
							// instantiation, OR when it is a qualified name whose RHS is *not* a known
							// data member of the LHS struct (i.e. it likely names a nested type or a
							// dependent type still awaiting instantiation).  Qualified names whose RHS
							// resolves to a data member are routed to expression parsing instead, so
							// `sizeof(Owner::member)` is handled as a normal expression-form sizeof
							// without any late-stage recovery in the constexpr evaluator.
							bool trust_zero_sized_type_id = false;
							if (type_spec.type_index().is_valid()) {
								if (const TypeInfo* parsed_type_info = tryGetTypeInfo(type_spec.type_index())) {
									std::string_view parsed_type_name = StringTable::getStringView(parsed_type_info->name());
									const bool is_qualified_name =
										parsed_type_name.find("::") != std::string_view::npos;
									const bool qualified_names_data_member =
										is_qualified_name && qualifiedNameNamesDataMember(parsed_type_name);
									trust_zero_sized_type_id =
										parsed_type_info->isStruct() ||
										parsed_type_info->isTemplateInstantiation() ||
										(is_qualified_name && !qualified_names_data_member);
								}
							}

							if (!trust_zero_sized_type_id) {
								StringHandle tok_handle = type_spec.token().handle();
								auto struct_it = getTypesByNameMap().find(tok_handle);
								if (struct_it != getTypesByNameMap().end() && struct_it->second->isStruct()) {
									is_complete_type = false;
								}
							}
						}
						// If the parsed type token names an object, the operand is an
						// expression even when its resolved type category is itself a
						// valid type-id (for example `sizeof(*pointer_to_array)`).
						// Check the active scope as well as globals so local declarations
						// participate in the type-id/expression disambiguation.
						if (type_spec.token().type() == Token::Type::Identifier) {
							StringHandle tok_handle = type_spec.token().handle();
							auto sym_opt = lookup_symbol(tok_handle);
							bool is_current_class_member = false;
							if (!struct_parsing_context_stack_.empty()) {
								const StructDeclarationNode* current_struct =
									struct_parsing_context_stack_.back().struct_node;
								if (current_struct != nullptr) {
									for (const StructMemberDecl& member : current_struct->members()) {
										const DeclarationNode* member_decl = nullptr;
										if (member.declaration.is<DeclarationNode>()) {
											member_decl = &member.declaration.as<DeclarationNode>();
										} else if (member.declaration.is<VariableDeclarationNode>()) {
											member_decl = &member.declaration.as<VariableDeclarationNode>().declaration();
										}
										if (member_decl != nullptr &&
											member_decl->identifier_token().handle() == tok_handle) {
											is_current_class_member = true;
											break;
										}
									}
								}
							}
							if ((sym_opt.has_value() && sym_opt->is<VariableDeclarationNode>()) ||
								is_current_class_member) {
								is_complete_type = false;
							}
						}
					}
				}
			}

			if (is_complete_type) {
				// Successfully parsed as type with declarators and ')' follows
				if (!consume(")"_tok)) {
					return ParseResult::error("Expected ')' after sizeof type", current_token_);
				}
				discard_saved_token(saved_pos);

				// Phase 2: Ensure the type is instantiated to Layout phase for sizeof
				// This ensures size/alignment are computed for lazily instantiated classes
				const TypeSpecifierNode& type_spec = type_result.node()->as<TypeSpecifierNode>();
				if (type_spec.category() == TypeCategory::Struct) {
					if (const TypeInfo* type_info = tryGetTypeInfo(type_spec.type_index())) {
						StringHandle type_name = type_info->name();
						instantiateLazyClassToPhase(type_name, ClassInstantiationPhase::Layout);
					}
				}

				auto sizeof_expr = emplace_node<ExpressionNode>(SizeofExprNode(*type_result.node(), sizeof_token));
				if (!typeSpecStillUsesDependentPlaceholder(type_spec)) {
					if (std::optional<StringHandle> invalid_type =
							SemanticValidation::findInvalidConcreteSizeofTypeOperand(sizeof_expr, SemanticValidation::SizeofOperandDependence::Reject);
						invalid_type.has_value()) {
						throw makeStructuredCompileError(
							context_.diagnostics(),
							DiagnosticId::IncompleteSizeofOperand,
							DiagnosticSeverity::Error,
							lexer_.getSourceLocation(sizeof_token),
							"sizeof operand is an incomplete or invalid type",
							{});
					}
				}
				return ParseResult::success(sizeof_expr);
			} else {
				// Not a type (or doesn't look like one), try parsing as expression
				restore_token_position(saved_pos);
				ParseResult expr_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
				if (expr_result.is_error()) {
					discard_saved_token(saved_pos);
					return ParseResult::error("Expected type or expression after 'sizeof('", current_token_);
				}
				if (!consume(")"_tok)) {
					discard_saved_token(saved_pos);
					return ParseResult::error("Expected ')' after sizeof expression", current_token_);
				}
				discard_saved_token(saved_pos);
				auto sizeof_expr = emplace_node<ExpressionNode>(
					SizeofExprNode::from_expression(*expr_result.node(), sizeof_token));
				return ParseResult::success(sizeof_expr);
			}
		}
	}

	// Check for 'alignof' keyword or '__alignof__' identifier (GCC/Clang extension)
	bool is_alignof_keyword = current_token_.type() == Token::Type::Keyword && current_token_.value() == "alignof"sv;
	bool is_alignof_extension = current_token_.type() == Token::Type::Identifier && current_token_.value() == "__alignof__"sv;

	if (is_alignof_keyword || is_alignof_extension) {
		// Handle alignof/alignof operator: alignof(type) or alignof(expression)
		Token alignof_token = current_token_;
		std::string_view alignof_name = current_token_.value();
		advance(); // consume 'alignof' or '__alignof__'

		if (!consume("("_tok)) {
			return ParseResult::error("Expected '(' after '" + std::string(alignof_name) + "'", current_token_);
		}

		// Try to parse as a type first
		SaveHandle saved_pos = save_token_position();
		ParseResult type_result = parse_type_specifier();

		// If we successfully parsed a type, check for pointer/reference declarators
		// This handles alignof(void *), alignof(int **), alignof(Foo &), etc.
		bool is_complete_type = false;
		if (!type_result.is_error() && type_result.node().has_value()) {
			// Parse pointer/reference declarators (ptr-operator in C++20 grammar)
			TypeSpecifierNode& type_spec = type_result.node()->as<TypeSpecifierNode>();
			consume_type_id_abstract_declarators(type_spec);
			consume_type_id_parenthesized_declarator_followup(type_spec);

			// Now check if ')' follows
			if (peek() == ")"_tok) {
				is_complete_type = true;
			}
		}

		if (is_complete_type) {
			// Successfully parsed as type with declarators and ')' follows
			if (!consume(")"_tok)) {
				return ParseResult::error("Expected ')' after " + std::string(alignof_name) + " type", current_token_);
			}
			discard_saved_token(saved_pos);

			// Phase 2: Ensure the type is instantiated to Layout phase for alignof
			// This ensures size/alignment are computed for lazily instantiated classes
			const TypeSpecifierNode& type_spec = type_result.node()->as<TypeSpecifierNode>();
			if (type_spec.category() == TypeCategory::Struct) {
				if (const TypeInfo* type_info = tryGetTypeInfo(type_spec.type_index())) {
					StringHandle type_name = type_info->name();
					instantiateLazyClassToPhase(type_name, ClassInstantiationPhase::Layout);
				}
			}

			auto alignof_expr = emplace_node<ExpressionNode>(AlignofExprNode(*type_result.node(), alignof_token));
			return ParseResult::success(alignof_expr);
		} else {
			// Not a type (or doesn't look like one), try parsing as expression
			restore_token_position(saved_pos);
			ParseResult expr_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
			if (expr_result.is_error()) {
				discard_saved_token(saved_pos);
				return ParseResult::error("Expected type or expression after '" + std::string(alignof_name) + "('", current_token_);
			}
			if (!consume(")"_tok)) {
				discard_saved_token(saved_pos);
				return ParseResult::error("Expected ')' after " + std::string(alignof_name) + " expression", current_token_);
			}
			discard_saved_token(saved_pos);
			auto alignof_expr = emplace_node<ExpressionNode>(
				AlignofExprNode::from_expression(*expr_result.node(), alignof_token));
			return ParseResult::success(alignof_expr);
		}
	}

	// Check for 'noexcept' keyword (operator, not specifier)
	// noexcept(expression) returns true if expression is noexcept, false otherwise
	if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "noexcept"sv) {
		Token noexcept_token = current_token_;
		advance(); // consume 'noexcept'

		// noexcept operator always requires parentheses
		if (!consume("("_tok)) {
			return ParseResult::error("Expected '(' after 'noexcept'", current_token_);
		}

		// Parse the expression inside noexcept(...)
		ParseResult expr_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (expr_result.is_error()) {
			if (isTemplateParameterTrackingActive()) {
				FLASH_LOG(Templates, Trace, "Recovering dependent noexcept operand after parse failure");
				int paren_depth = 1;
				while (!current_token_.kind().is_eof() && paren_depth > 0) {
					if (current_token_.type() == Token::Type::Punctuator) {
						if (current_token_.value() == "(") {
							++paren_depth;
						} else if (current_token_.value() == ")") {
							--paren_depth;
						}
					}
					advance();
				}
				if (paren_depth != 0) {
					return ParseResult::error("Expected ')' after noexcept expression", current_token_);
				}

				static std::atomic_size_t dependent_noexcept_counter{0};
				std::string placeholder_name(
					StringBuilder()
						.append("__dependent_noexcept_expr_")
						.append(dependent_noexcept_counter.fetch_add(1, std::memory_order_relaxed))
						.commit());
				StringHandle placeholder_handle = StringTable::getOrInternStringHandle(placeholder_name);
				Token placeholder_token(
					Token::Type::Identifier,
					placeholder_handle.view(),
					noexcept_token.line(),
					noexcept_token.column(),
					noexcept_token.file_index());
				auto placeholder_expr = emplace_node<ExpressionNode>(
					TemplateParameterReferenceNode(placeholder_handle, placeholder_token));
				auto noexcept_expr = emplace_node<ExpressionNode>(NoexceptExprNode(placeholder_expr, noexcept_token));
				return ParseResult::success(noexcept_expr);
			}
			return ParseResult::error("Expected expression after 'noexcept('", current_token_);
		}

		if (!consume(")"_tok)) {
			return ParseResult::error("Expected ')' after noexcept expression", current_token_);
		}

		auto noexcept_expr = emplace_node<ExpressionNode>(NoexceptExprNode(*expr_result.node(), noexcept_token));
		return ParseResult::success(noexcept_expr);
	}

	// Check for 'typeid' keyword
	if (current_token_.type() == Token::Type::Keyword && current_token_.value() == "typeid"sv) {
		// Handle typeid operator: typeid(type) or typeid(expression)
		Token typeid_token = current_token_;
		advance(); // consume 'typeid'

		if (!consume("("_tok)) {
			return ParseResult::error("Expected '(' after 'typeid'", current_token_);
		}

		// Try to parse as a type first. Abstract declarators belong to the type-id
		// (typeid(int*), typeid(T*)), matching sizeof/alignof.
		SaveHandle saved_pos = save_token_position();
		const bool has_typename_keyword = (peek() == "typename"_tok);
		ParseResult type_result = parse_type_specifier();

		bool is_type_id_operand = false;
		if (!type_result.is_error() && type_result.node().has_value() &&
			type_result.node()->is<TypeSpecifierNode>()) {
			TypeSpecifierNode& type_spec = type_result.node()->as<TypeSpecifierNode>();
			consume_type_id_abstract_declarators(type_spec);
			consume_type_id_parenthesized_declarator_followup(type_spec);
			if (peek() == ")"_tok) {
				const bool resolved_type =
					type_spec.category() != TypeCategory::UserDefined || type_spec.type_index().is_valid();
				const bool type_template_parameter =
					type_spec.token().handle().isValid() &&
					currentTemplateParamKind(type_spec.token().handle()) == TemplateParameterKind::Type;
				// Reject bare unresolved names so typeid(x) stays an expression, but keep
				// current type template parameters (typeid(T)) and explicit typename.
				is_type_id_operand = has_typename_keyword || resolved_type || type_template_parameter;
			}
		}

		if (is_type_id_operand) {
			if (!consume(")"_tok)) {
				return ParseResult::error("Expected ')' after typeid type", current_token_);
			}
			discard_saved_token(saved_pos);
			auto typeid_expr = emplace_node<ExpressionNode>(TypeidNode(*type_result.node(), true, typeid_token));
			return ParseResult::success(typeid_expr);
		} else {
			// Not a type (or doesn't look like one), try parsing as expression
			restore_token_position(saved_pos);
			ParseResult expr_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
			if (expr_result.is_error()) {
				discard_saved_token(saved_pos);
				return ParseResult::error("Expected type or expression after 'typeid('", current_token_);
			}
			if (!consume(")"_tok)) {
				discard_saved_token(saved_pos);
				return ParseResult::error("Expected ')' after typeid expression", current_token_);
			}
			discard_saved_token(saved_pos);
			auto typeid_expr = emplace_node<ExpressionNode>(TypeidNode(*expr_result.node(), false, typeid_token));
			return ParseResult::success(typeid_expr);
		}
	}

	// Check for '__builtin_constant_p' intrinsic (GCC/Clang extension - not available in MSVC mode)
	// Returns 1 if the argument can be evaluated at compile time, 0 otherwise
	// Syntax: __builtin_constant_p(expr)
	if (NameMangling::g_mangling_style != NameMangling::ManglingStyle::MSVC &&
		current_token_.type() == Token::Type::Identifier && current_token_.value() == "__builtin_constant_p"sv) {
		Token builtin_token = current_token_;
		advance(); // consume '__builtin_constant_p'

		if (!consume("("_tok)) {
			return ParseResult::error("Expected '(' after '__builtin_constant_p'", current_token_);
		}

		// Parse argument: any expression
		ParseResult arg_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (arg_result.is_error()) {
			return ParseResult::error("Expected expression as argument to __builtin_constant_p", current_token_);
		}

		if (!consume(")"_tok)) {
			return ParseResult::error("Expected ')' after __builtin_constant_p argument", current_token_);
		}

		// Try to evaluate the expression at compile time
		// If it succeeds, __builtin_constant_p returns 1, otherwise 0
		int result = 0;
		if (arg_result.node().has_value()) {
			ConstExpr::EvaluationContext eval_ctx(gSymbolTable, *this);
			auto eval_result = ConstExpr::Evaluator::evaluate(*arg_result.node(), eval_ctx);
			if (eval_result.success()) {
				result = 1;
			}
		}

		// Return a numeric literal with the result (1 or 0)
		auto result_node = emplace_node<ExpressionNode>(
			NumericLiteralNode(builtin_token, static_cast<unsigned long long>(result), TypeCategory::Int, TypeQualifier::None, 32));

		return ParseResult::success(result_node);
	}

	// Check for '__builtin_bit_cast' intrinsic. Its first operand is a type-id,
	// not an expression, so it must be parsed before the ordinary call path.
	if (current_token_.type() == Token::Type::Identifier && current_token_.value() == "__builtin_bit_cast"sv) {
		Token builtin_token = current_token_;
		advance();

		if (!consume("("_tok)) {
			return ParseResult::error("Expected '(' after '__builtin_bit_cast'", current_token_);
		}

		ParseResult type_result = parse_type_specifier();
		if (type_result.is_error() || !type_result.node().has_value()) {
			return ParseResult::error("Expected destination type as first argument to __builtin_bit_cast", current_token_);
		}
		if (!consume(","_tok)) {
			return ParseResult::error("Expected ',' after destination type in __builtin_bit_cast", current_token_);
		}

		ParseResult value_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (value_result.is_error() || !value_result.node().has_value()) {
			return ParseResult::error("Expected value as second argument to __builtin_bit_cast", current_token_);
		}
		if (!consume(")"_tok)) {
			return ParseResult::error("Expected ')' after __builtin_bit_cast arguments", current_token_);
		}

		auto builtin_symbol = gSymbolTable.lookup("__builtin_bit_cast");
		if (!builtin_symbol.has_value()) {
			return ParseResult::error("__builtin_bit_cast not found in symbol table", builtin_token);
		}

		ChunkedVector<ASTNode> args;
		args.push_back(*type_result.node());
		args.push_back(*value_result.node());
		CallExprNode builtin_call = makeResolvedCallExpr(
			builtin_symbol->as<FunctionDeclarationNode>(),
			std::move(args),
			builtin_token);
		builtin_call.set_parser_return_type_hint(type_result.node()->as<TypeSpecifierNode>());
		return ParseResult::success(emplace_node<ExpressionNode>(std::move(builtin_call)));
	}

	// Check for '__builtin_va_arg' intrinsic
	// Special handling needed because second argument is a type, not an expression
	// Syntax: __builtin_va_arg(va_list_var, type)
	if (current_token_.type() == Token::Type::Identifier && current_token_.value() == "__builtin_va_arg"sv) {
		Token builtin_token = current_token_;
		advance(); // consume '__builtin_va_arg'

		if (!consume("("_tok)) {
			return ParseResult::error("Expected '(' after '__builtin_va_arg'", current_token_);
		}

		// Parse first argument: va_list variable (expression)
		ParseResult first_arg_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (first_arg_result.is_error()) {
			return ParseResult::error("Expected va_list variable as first argument to __builtin_va_arg", current_token_);
		}

		if (!consume(","_tok)) {
			return ParseResult::error("Expected ',' after first argument to __builtin_va_arg", current_token_);
		}

		// Parse second argument: type specifier
		ParseResult type_result = parse_type_specifier();
		if (type_result.is_error() || !type_result.node().has_value()) {
			return ParseResult::error("Expected type as second argument to __builtin_va_arg", current_token_);
		}

		if (!consume(")"_tok)) {
			return ParseResult::error("Expected ')' after __builtin_va_arg arguments", current_token_);
		}

		// Create a function call node with both arguments
		// The builtin_va_arg function was registered during initialization
		auto builtin_symbol = gSymbolTable.lookup("__builtin_va_arg");
		if (!builtin_symbol.has_value()) {
			return ParseResult::error("__builtin_va_arg not found in symbol table", builtin_token);
		}

		// The symbol contains a FunctionDeclarationNode, get its underlying DeclarationNode
		const FunctionDeclarationNode& func_decl_node = builtin_symbol->as<FunctionDeclarationNode>();

		// Create arguments vector with both the va_list expression and the type
		ChunkedVector<ASTNode> args;
		args.push_back(*first_arg_result.node());
		args.push_back(*type_result.node());	 // Pass type node as second argument

		auto builtin_call = emplace_node<ExpressionNode>(
			makeResolvedCallExpr(func_decl_node, std::move(args), builtin_token));

		return ParseResult::success(builtin_call);
	}

	// Check for '__builtin_addressof' intrinsic
	// Returns the actual address of an object, bypassing any overloaded operator&
	// Syntax: __builtin_addressof(obj)
	// Sema recognizes the marker on the resulting UnaryOperatorNode and excludes
	// this intrinsic from the ordinary member/non-member operator candidate set.
	if (current_token_.type() == Token::Type::Identifier && current_token_.value() == "__builtin_addressof"sv) {
		Token builtin_token = current_token_;
		advance(); // consume '__builtin_addressof'

		if (!consume("("_tok)) {
			return ParseResult::error("Expected '(' after '__builtin_addressof'", current_token_);
		}

		// Parse argument: the object to get the address of
		ParseResult arg_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (arg_result.is_error()) {
			return ParseResult::error("Expected expression as argument to __builtin_addressof", current_token_);
		}

		if (!consume(")"_tok)) {
			return ParseResult::error("Expected ')' after __builtin_addressof argument", current_token_);
		}

		// Create a unary expression with the AddressOf operator
		// The true parameter indicates this is a prefix operator
		// The fourth parameter (is_builtin_addressof=true) marks this to bypass operator overload resolution
		// Note: __builtin_addressof always gets the true address, bypassing any overloaded operator&
		Token addressof_token = Token(Token::Type::Operator, "&"sv,
									  builtin_token.line(), builtin_token.column(),
									  builtin_token.file_index());

		auto addressof_expr = emplace_node<ExpressionNode>(
			UnaryOperatorNode(addressof_token, *arg_result.node(), true, true));

		return ParseResult::success(addressof_expr);
	}

	auto isPrefixUnaryOperator = [](std::string_view op) {
		return op == "!" || op == "~" || op == "+" || op == "-" || op == "++" || op == "--" ||
			   op == "*" || op == "&";
	};

	std::vector<Token> pending_unary_ops;
	std::optional<Token> identity_prefix_token;
	while (true) {
		if (current_token_.type() == Token::Type::Identifier) {
			std::string_view val = current_token_.value();
			if (val == "__real__" || val == "__imag__") {
				if (!identity_prefix_token.has_value()) {
					identity_prefix_token = current_token_;
				}
				advance();
				continue;
			}
		}

		if (current_token_.type() == Token::Type::Operator && isPrefixUnaryOperator(current_token_.value())) {
			pending_unary_ops.push_back(current_token_);
			advance();
			continue;
		}

		break;
	}

	if (identity_prefix_token.has_value() || !pending_unary_ops.empty()) {
		ParseResult operand_result = parse_unary_expression(ExpressionContext::Normal);
		if (operand_result.is_error()) {
			return operand_result;
		}

		if (!operand_result.node().has_value()) {
			if (!pending_unary_ops.empty()) {
				return ParseResult::error("Expected operand after unary operator", pending_unary_ops.back());
			}
			return ParseResult::error("Expected operand after " + std::string(identity_prefix_token->value()), *identity_prefix_token);
		}

		ASTNode operand_node = *operand_result.node();
		for (auto it = pending_unary_ops.rbegin(); it != pending_unary_ops.rend(); ++it) {
			if (it->value() == "+" && operand_node.is<LambdaExpressionNode>()) {
				const auto& lambda = operand_node.as<LambdaExpressionNode>();
				if (!lambda.captures().empty()) {
					return ParseResult::error("Cannot convert lambda with captures to function pointer", *it);
				}
			}

			// Constant-fold unary '+' / '-' applied to a numeric literal directly into a
			// NumericLiteralNode. C++ has no negative numeric literals ([lex.ccon]/[lex.fcon]
			// produce non-negative values); `-5` is parsed as unary-minus applied to `5`.
			// Folding at AST construction time is standard compiler behavior and ensures
			// downstream IR/codegen consumers see an ordinary literal, which in particular
			// keeps IEEE-754 signed-zero semantics correct (e.g. `-0.0` → a literal with
			// value `-0.0`, not `0.0 - 0.0` which would yield `+0.0`).
			if ((it->value() == "-" || it->value() == "+") && operand_node.is<ExpressionNode>()) {
				const auto& expr = operand_node.as<ExpressionNode>();
				if (std::holds_alternative<NumericLiteralNode>(expr)) {
					const auto& lit = std::get<NumericLiteralNode>(expr);
					NumericLiteralValue folded_value = lit.value();
					if (it->value() == "-") {
						if (std::holds_alternative<double>(folded_value)) {
							folded_value = -std::get<double>(folded_value);
						} else {
							// Integer literal: negate the two's-complement bit pattern. This is
							// well-defined for signed (wraps at INT_MIN), and for unsigned the
							// result is 2^N - value per [expr.unary.op]/8, which has the same
							// bit pattern at the stored width. The TypeCategory is preserved.
							unsigned long long v = std::get<unsigned long long>(folded_value);
							folded_value = static_cast<unsigned long long>(0ULL - v);
						}
					}
					operand_node = emplace_node<ExpressionNode>(
						NumericLiteralNode(*it, folded_value, lit.type(), lit.qualifier(), lit.sizeInBits()));
					continue;
				}
			}

			operand_node = emplace_node<ExpressionNode>(
				UnaryOperatorNode(*it, operand_node, true));
		}
		return ParseResult::success(operand_node);
	}

	// Not a unary operator, parse as postfix expression (which starts with primary expression)
	// Phase 3: Changed to call parse_postfix_expression instead of parse_primary_expression
	// This allows postfix operators (++, --, [], (), ::, ., ->) to be handled in a separate layer
	ParseResult postfix_result = parse_postfix_expression(context);
	return postfix_result;
}

// Trait info for type trait intrinsics - shared between is_known_type_trait_name and parse_primary_expression.
// Keys use single underscore prefix (e.g. "_is_void") so both "__is_void" and "__builtin_is_void"
// can be normalized to the same key via string_view::substr() with zero allocation.
const std::unordered_map<std::string_view, TraitInfo> trait_map = {
	{"_is_void", {TypeTraitKind::IsVoid, false, false, false}},
	{"_is_nullptr", {TypeTraitKind::IsNullptr, false, false, false}},
	{"_is_integral", {TypeTraitKind::IsIntegral, false, false, false}},
	{"_is_floating_point", {TypeTraitKind::IsFloatingPoint, false, false, false}},
	{"_is_array", {TypeTraitKind::IsArray, false, false, false}},
	{"_is_pointer", {TypeTraitKind::IsPointer, false, false, false}},
	{"_is_lvalue_reference", {TypeTraitKind::IsLvalueReference, false, false, false}},
	{"_is_rvalue_reference", {TypeTraitKind::IsRvalueReference, false, false, false}},
	{"_is_member_object_pointer", {TypeTraitKind::IsMemberObjectPointer, false, false, false}},
	{"_is_member_function_pointer", {TypeTraitKind::IsMemberFunctionPointer, false, false, false}},
	{"_is_enum", {TypeTraitKind::IsEnum, false, false, false}},
	{"_is_union", {TypeTraitKind::IsUnion, false, false, false}},
	{"_is_class", {TypeTraitKind::IsClass, false, false, false}},
	{"_is_function", {TypeTraitKind::IsFunction, false, false, false}},
	{"_is_reference", {TypeTraitKind::IsReference, false, false, false}},
	{"_is_arithmetic", {TypeTraitKind::IsArithmetic, false, false, false}},
	{"_is_fundamental", {TypeTraitKind::IsFundamental, false, false, false}},
	{"_is_object", {TypeTraitKind::IsObject, false, false, false}},
	{"_is_scalar", {TypeTraitKind::IsScalar, false, false, false}},
	{"_is_compound", {TypeTraitKind::IsCompound, false, false, false}},
	{"_is_base_of", {TypeTraitKind::IsBaseOf, true, false, false}},
	{"_is_same", {TypeTraitKind::IsSame, true, false, false}},
	{"_is_convertible", {TypeTraitKind::IsConvertible, true, false, false}},
	{"_is_convertible_to", {TypeTraitKind::IsConvertible, true, false, false}},
	{"_is_nothrow_convertible", {TypeTraitKind::IsNothrowConvertible, true, false, false}},
	{"_is_polymorphic", {TypeTraitKind::IsPolymorphic, false, false, false}},
	{"_is_final", {TypeTraitKind::IsFinal, false, false, false}},
	{"_is_abstract", {TypeTraitKind::IsAbstract, false, false, false}},
	{"_is_empty", {TypeTraitKind::IsEmpty, false, false, false}},
	{"_is_aggregate", {TypeTraitKind::IsAggregate, false, false, false}},
	{"_is_standard_layout", {TypeTraitKind::IsStandardLayout, false, false, false}},
	{"_has_unique_object_representations", {TypeTraitKind::HasUniqueObjectRepresentations, false, false, false}},
	{"_is_trivially_copyable", {TypeTraitKind::IsTriviallyCopyable, false, false, false}},
	{"_is_trivial", {TypeTraitKind::IsTrivial, false, false, false}},
	{"_is_pod", {TypeTraitKind::IsPod, false, false, false}},
	{"_is_literal_type", {TypeTraitKind::IsLiteralType, false, false, false}},
	{"_is_const", {TypeTraitKind::IsConst, false, false, false}},
	{"_is_volatile", {TypeTraitKind::IsVolatile, false, false, false}},
	{"_is_signed", {TypeTraitKind::IsSigned, false, false, false}},
	{"_is_unsigned", {TypeTraitKind::IsUnsigned, false, false, false}},
	{"_is_bounded_array", {TypeTraitKind::IsBoundedArray, false, false, false}},
	{"_is_unbounded_array", {TypeTraitKind::IsUnboundedArray, false, false, false}},
	{"_is_constructible", {TypeTraitKind::IsConstructible, false, true, false}},
	{"_is_trivially_constructible", {TypeTraitKind::IsTriviallyConstructible, false, true, false}},
	{"_is_nothrow_constructible", {TypeTraitKind::IsNothrowConstructible, false, true, false}},
	{"_is_assignable", {TypeTraitKind::IsAssignable, true, false, false}},
	{"_is_trivially_assignable", {TypeTraitKind::IsTriviallyAssignable, true, false, false}},
	{"_is_nothrow_assignable", {TypeTraitKind::IsNothrowAssignable, true, false, false}},
	{"_is_destructible", {TypeTraitKind::IsDestructible, false, false, false}},
	{"_is_trivially_destructible", {TypeTraitKind::IsTriviallyDestructible, false, false, false}},
	{"_is_nothrow_destructible", {TypeTraitKind::IsNothrowDestructible, false, false, false}},
	{"_has_trivial_destructor", {TypeTraitKind::HasTrivialDestructor, false, false, false}},
	{"_has_virtual_destructor", {TypeTraitKind::HasVirtualDestructor, false, false, false}},
	{"_is_layout_compatible", {TypeTraitKind::IsLayoutCompatible, true, false, false}},
	{"_is_pointer_interconvertible_base_of", {TypeTraitKind::IsPointerInterconvertibleBaseOf, true, false, false}},
	{"_underlying_type", {TypeTraitKind::UnderlyingType, false, false, false}},
	{"_is_constant_evaluated", {TypeTraitKind::IsConstantEvaluated, false, false, true}},
	{"_is_complete_or_unbounded", {TypeTraitKind::IsCompleteOrUnbounded, false, false, false}},
};

// Normalize a type trait name to its single-underscore lookup key.
// "__is_void" -> "_is_void", "__builtin_is_void" -> "_is_void"
// Returns a string_view into the original name (zero allocation).
std::string_view normalize_trait_name(std::string_view name) {
	if (name.starts_with("__builtin_"))
		return name.substr(9); // "__builtin_is_foo" -> "_is_foo"
	if (name.starts_with("_"))
		return name.substr(1); // "__is_foo" -> "_is_foo"
	return name;
}

// Helper: check if a name (possibly with __builtin_ prefix) is a known compiler type trait intrinsic.
// Used to distinguish type traits like __is_void(T) from regular functions like __is_single_threaded().
bool is_known_type_trait_name(std::string_view name) {
	return trait_map.contains(normalize_trait_name(name));
}
