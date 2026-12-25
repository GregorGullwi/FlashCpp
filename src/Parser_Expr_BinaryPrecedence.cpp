#include "Parser.h"
#include "CallNodeHelpers.h"
#include "ConstExprEvaluator.h"
#include "NameMangling.h"
#include "OverloadResolution.h"
#include "Parser_FunctionTypeHelpers.h"
#include "TypeTraitEvaluator.h"

namespace {


static bool isTemplateDerivedFreeFunction(const FunctionDeclarationNode* func_decl) {
	return func_decl != nullptr &&
		(func_decl->has_template_body_position() || func_decl->has_template_declaration_position());
}

bool typeSpecCanHaveArrayAbstractDeclarator(const TypeSpecifierNode& type_spec) {
	if (type_spec.has_template_parameter_identity() ||
		is_builtin_type(type_spec.category()) ||
		type_spec.category() == TypeCategory::Struct ||
		type_spec.category() == TypeCategory::TypeAlias ||
		type_spec.category() == TypeCategory::Enum) {
		return true;
	}
	if (type_spec.category() == TypeCategory::UserDefined &&
		type_spec.type_index().is_valid()) {
		if (const TypeInfo* type_info = tryGetTypeInfo(type_spec.type_index())) {
			return type_info->isStruct() ||
				type_info->isTypeAlias() ||
				type_info->isTemplateInstantiation();
		}
	}
	return false;
}

}

const FunctionDeclarationNode* Parser::tryInstantiateOperatorTemplateForBinary(
	std::string_view op_symbol,
	const TypeSpecifierNode& left_type_spec,
	const TypeSpecifierNode& right_type_spec,
	const ASTNode& left_argument,
	const ASTNode& right_argument) {
	if (current_linkage_ == Linkage::C) {
		return nullptr;
	}

	StringBuilder op_name_builder;
	op_name_builder.append("operator").append(op_symbol);
	std::string_view op_name = op_name_builder.commit();
	StringHandle op_name_handle = StringTable::getOrInternStringHandle(op_name);

	std::vector<TypeSpecifierNode> arg_types;
	arg_types.reserve(2);
	arg_types.push_back(left_type_spec);
	arg_types.push_back(right_type_spec);

	enum class OperatorTemplateCandidateSource {
		Registry,
		LookupAll,
		AdlOnly,
	};
	struct RankedOperatorTemplateCandidate {
		ConversionRank lhs_rank = ConversionRank::NoMatch;
		ConversionRank rhs_rank = ConversionRank::NoMatch;
		int specificity = 0;
		const FunctionDeclarationNode* function = nullptr;
		ASTNode template_node;
		OperatorTemplateCandidateSource source = OperatorTemplateCandidateSource::Registry;
	};

	auto tryRankOperatorTemplateCandidate = [
		&left_type_spec,
		&right_type_spec,
		&left_argument,
		&right_argument](
		const FunctionDeclarationNode& func_decl,
		OperatorTemplateCandidateSource source,
		int specificity,
		RankedOperatorTemplateCandidate& ranked_candidate) -> bool {
		const auto& params = func_decl.parameter_nodes();
		if (params.size() < 2 || !params[0].is<DeclarationNode>() || !params[1].is<DeclarationNode>()) {
			return false;
		}

		const auto& lhs_type_node = params[0].as<DeclarationNode>().type_node();
		const auto& rhs_type_node = params[1].as<DeclarationNode>().type_node();
		if (!lhs_type_node.is<TypeSpecifierNode>() || !rhs_type_node.is<TypeSpecifierNode>()) {
			return false;
		}

		ConversionRank lhs_rank = rankBinaryOperatorOperandMatch(
			left_type_spec,
			lhs_type_node.as<TypeSpecifierNode>(),
			left_type_spec,
			&left_argument);
		if (lhs_rank == ConversionRank::NoMatch) {
			return false;
		}

		ConversionRank rhs_rank = rankBinaryOperatorOperandMatch(
			right_type_spec,
			rhs_type_node.as<TypeSpecifierNode>(),
			right_type_spec,
			&right_argument);
		if (rhs_rank == ConversionRank::NoMatch) {
			return false;
		}

		ranked_candidate = {lhs_rank, rhs_rank, specificity, &func_decl, ASTNode{}, source};
		return true;
	};

	bool has_ranked_candidate = false;
	RankedOperatorTemplateCandidate single_candidate;
	std::vector<RankedOperatorTemplateCandidate> ranked_candidates;
	auto sameFunction = [](const RankedOperatorTemplateCandidate& candidate, const FunctionDeclarationNode& func_decl) -> bool {
		if (candidate.function == &func_decl) {
			return true;
		}

		if (candidate.function != nullptr && candidate.function->has_mangled_name() && func_decl.has_mangled_name()) {
			return candidate.function->mangled_name() == func_decl.mangled_name();
		}

		return false;
	};
	auto updateDuplicateCandidateSpecificity = [&has_ranked_candidate, &single_candidate, &ranked_candidates, &sameFunction](
		const FunctionDeclarationNode& func_decl,
		int specificity) -> bool {
		if (!has_ranked_candidate) {
			return false;
		}

		if (sameFunction(single_candidate, func_decl)) {
			single_candidate.specificity = std::max(single_candidate.specificity, specificity);
			return true;
		}

		for (auto& candidate : ranked_candidates) {
			if (sameFunction(candidate, func_decl)) {
				candidate.specificity = std::max(candidate.specificity, specificity);
				return true;
			}
		}

		return false;
	};
	auto addSuccessfulCandidate = [&](const ASTNode& template_node, const FunctionDeclarationNode& func_decl, OperatorTemplateCandidateSource source,
		int specificity) {
		if (updateDuplicateCandidateSpecificity(func_decl, specificity)) {
			return;
		}

		RankedOperatorTemplateCandidate ranked_candidate;
		if (!tryRankOperatorTemplateCandidate(func_decl, source, specificity, ranked_candidate)) {
			return;
		}
		ranked_candidate.template_node = template_node;

		if (!has_ranked_candidate) {
			single_candidate = ranked_candidate;
			has_ranked_candidate = true;
			return;
		}

		if (ranked_candidates.empty()) {
			ranked_candidates.reserve(4);
			ranked_candidates.push_back(single_candidate);
		}
		ranked_candidates.push_back(ranked_candidate);
	};

	constexpr int initial_template_instantiation_depth = 1;

	{
		auto eligible_ns = gSymbolTable.get_adl_eligible_namespaces(arg_types);
		std::vector<TemplateNameLookupCandidate> phase1_template_candidates;
		TemplateNameLookupRequest phase1_lookup_request = buildFunctionTemplateLookupRequest(
			op_name_handle,
			TemplateNameLookupKind::Ordinary,
			false);
		TemplateNameLookupResult phase1_lookup_result =
			gTemplateRegistry.lookupTemplateName(phase1_lookup_request);
		for (const TemplateNameLookupCandidate& lookup_candidate :
			phase1_lookup_result.candidates) {
			if (lookup_candidate.identity.kind !=
				TemplateDeclarationKind::FunctionTemplate) {
				continue;
			}
			phase1_template_candidates.push_back(lookup_candidate);
		}
		std::vector<ASTNode> phase1_templates_copy =
			materializeFunctionTemplateCandidateDeclarations(
				phase1_template_candidates);
		if (phase1_lookup_result.used_definition_context) {
			filterPhase1OrdinaryFunctionOverloads(phase1_templates_copy);
		}
		if (!phase1_templates_copy.empty()) {
			for (const auto& tmpl : phase1_templates_copy) {
				if (!tmpl.is<TemplateFunctionDeclarationNode>()) continue;
				const FunctionDeclarationNode& fdecl =
					tmpl.as<TemplateFunctionDeclarationNode>().function_decl_node();
				NamespaceHandle tmpl_ns = fdecl.namespace_handle();
				if (tmpl_ns.isValid() && !eligible_ns.count(tmpl_ns)) continue;
				ScopedParserInstantiationContext inst_guard(*this, TemplateInstantiationMode::SoftProbe, StringHandle{});
				int depth = initial_template_instantiation_depth;
				if (auto instantiated = try_instantiate_single_template(tmpl, op_name, arg_types, depth, FunctionTemplateInstantiation::SignatureOnly)) {
					if (const FunctionDeclarationNode* func_decl = get_function_decl_node(*instantiated)) {
						int specificity = computeFunctionTemplateSpecificity(tmpl.as<TemplateFunctionDeclarationNode>());
						addSuccessfulCandidate(tmpl, *func_decl, OperatorTemplateCandidateSource::Registry, specificity);
					}
				}
			}
		}
	}

	std::vector<ASTNode> candidates = gSymbolTable.lookup_all(op_name);
	size_t lookup_all_candidate_count = candidates.size();
	auto adl_candidates = gSymbolTable.lookup_adl_only(op_name, arg_types);
	candidates.insert(candidates.end(), adl_candidates.begin(), adl_candidates.end());

	for (size_t candidate_index = 0; candidate_index < candidates.size(); ++candidate_index) {
		int template_recursion_depth = initial_template_instantiation_depth;
		const auto& candidate = candidates[candidate_index];
		if (!candidate.is<TemplateFunctionDeclarationNode>()) {
			continue;
		}

		ScopedParserInstantiationContext guard_instantiation_mode_phase2(*this, TemplateInstantiationMode::SoftProbe, StringHandle{});
		std::optional<ASTNode> instantiated = try_instantiate_single_template(candidate, op_name, arg_types, template_recursion_depth,
			FunctionTemplateInstantiation::SignatureOnly);

		if (instantiated.has_value()) {
			if (const FunctionDeclarationNode* func_decl = get_function_decl_node(*instantiated)) {
				OperatorTemplateCandidateSource source = candidate_index < lookup_all_candidate_count
					? OperatorTemplateCandidateSource::LookupAll
					: OperatorTemplateCandidateSource::AdlOnly;
				int specificity = computeFunctionTemplateSpecificity(candidate.as<TemplateFunctionDeclarationNode>());
				addSuccessfulCandidate(candidate, *func_decl, source, specificity);
			}
		}
	}

	if (!has_ranked_candidate) {
		return nullptr;
	}

	// Signature probes do not publish function bodies. Materialize only the selected free operator template.
	auto materializeCandidate = [&](const RankedOperatorTemplateCandidate& candidate) -> const FunctionDeclarationNode* {
		ScopedParserInstantiationContext inst_guard(*this, TemplateInstantiationMode::SoftProbe, StringHandle{});
		int depth = initial_template_instantiation_depth;
		if (auto instantiated = try_instantiate_single_template(candidate.template_node, op_name, arg_types, depth, FunctionTemplateInstantiation::Definition)) {
			return get_function_decl_node(*instantiated);
		}
		return nullptr;
	};

	if (ranked_candidates.empty()) {
		return materializeCandidate(single_candidate);
	}

	std::vector<const RankedOperatorTemplateCandidate*> best_candidates;
	best_candidates.reserve(ranked_candidates.size());

	for (size_t i = 0; i < ranked_candidates.size(); ++i) {
		const auto& candidate = ranked_candidates[i];
		bool is_dominated = false;

		for (size_t j = 0; j < ranked_candidates.size(); ++j) {
			if (i == j) {
				continue;
			}

			if (compareBinaryOperatorCandidateRanks(
					ranked_candidates[j].lhs_rank,
					ranked_candidates[j].rhs_rank,
					candidate.lhs_rank,
					candidate.rhs_rank) == BinaryOperatorCandidateComparison::Better) {
				is_dominated = true;
				break;
			}
			BinaryOperatorCandidateComparison equivalent_compare = compareBinaryOperatorCandidateRanks(
				ranked_candidates[j].lhs_rank,
				ranked_candidates[j].rhs_rank,
				candidate.lhs_rank,
				candidate.rhs_rank);
			if (equivalent_compare == BinaryOperatorCandidateComparison::Equivalent &&
				ranked_candidates[j].source == OperatorTemplateCandidateSource::Registry &&
				candidate.source == OperatorTemplateCandidateSource::LookupAll) {
				is_dominated = true;
				break;
			}
			if (equivalent_compare == BinaryOperatorCandidateComparison::Equivalent &&
				ranked_candidates[j].specificity > candidate.specificity &&
				!(candidate.source == OperatorTemplateCandidateSource::Registry &&
				  ranked_candidates[j].source == OperatorTemplateCandidateSource::LookupAll)) {
				is_dominated = true;
				break;
			}
		}

		if (!is_dominated) {
			best_candidates.push_back(&candidate);
		}
	}

	if (best_candidates.size() == 1) {
		return materializeCandidate(*best_candidates[0]);
	}

	return nullptr;
}

void Parser::annotateConcreteBinaryOperatorOverload(BinaryOperatorNode& binary_operator_node) {
	if (!binary_operator_node.get_lhs().is<ExpressionNode>() || !binary_operator_node.get_rhs().is<ExpressionNode>()) {
		return;
	}

	auto left_type_spec = get_expression_type(binary_operator_node.get_lhs());
	auto right_type_spec = get_expression_type(binary_operator_node.get_rhs());
	OverloadableOperator op_kind = stringToOverloadableOperator(binary_operator_node.op());

	bool has_concrete_left_type = left_type_spec.has_value() && isConcreteBinaryOperatorOperandType(*left_type_spec);
	bool has_concrete_right_type = right_type_spec.has_value() && isConcreteBinaryOperatorOperandType(*right_type_spec);
	bool has_user_defined_operand =
		(left_type_spec.has_value() && isUserDefinedBinaryOperatorOperandType(*left_type_spec)) ||
		(right_type_spec.has_value() && isUserDefinedBinaryOperatorOperandType(*right_type_spec));

	if (!has_concrete_left_type || !has_concrete_right_type || !has_user_defined_operand || !isOverloadableBinaryOperator(op_kind)) {
		return;
	}

	adjust_argument_type_for_overload_resolution(binary_operator_node.get_lhs(), *left_type_spec);
	adjust_argument_type_for_overload_resolution(binary_operator_node.get_rhs(), *right_type_spec);

	OperatorOverloadResult overload_result;
	bool equality_rewrite_negate = false;
	if (op_kind == OverloadableOperator::Assign) {
		overload_result = findBinaryOperatorOverload(
			*left_type_spec,
			*right_type_spec,
			op_kind,
			&binary_operator_node.get_rhs());
	} else {
		overload_result = findBinaryOperatorOverloadWithFreeFunction(
			*left_type_spec,
			*right_type_spec,
			op_kind,
			gSymbolTable,
			&binary_operator_node.get_lhs(),
			&binary_operator_node.get_rhs());
		if (isHardUseLikeInstantiationMode()) {
			if (const FunctionDeclarationNode* instantiated_overload =
					tryInstantiateOperatorTemplateForBinary(
						binary_operator_node.op(),
						*left_type_spec,
						*right_type_spec,
						binary_operator_node.get_lhs(),
						binary_operator_node.get_rhs())) {
				if (!overload_result.has_match ||
					overload_result.is_ambiguous ||
					(overload_result.is_free_function &&
					 isTemplateDerivedFreeFunction(overload_result.free_function_overload))) {
					overload_result = OperatorOverloadResult(instantiated_overload);
				}
			}
		}
	}
	if (!overload_result.has_match && !overload_result.is_ambiguous && op_kind == OverloadableOperator::NotEqual) {
		OperatorOverloadResult eq_overload = findBinaryOperatorOverloadWithFreeFunction(
			*left_type_spec,
			*right_type_spec,
			OverloadableOperator::Equal,
			gSymbolTable,
			&binary_operator_node.get_lhs(),
			&binary_operator_node.get_rhs());
		if (eq_overload.has_match && !eq_overload.is_ambiguous) {
			overload_result = eq_overload;
			equality_rewrite_negate = true;
		}
	}

	if (overload_result.is_ambiguous) {
		binary_operator_node.set_ambiguous_operator_overload();
	} else if (overload_result.has_match) {
		if (overload_result.is_free_function) {
			binary_operator_node.set_resolved_free_function_operator_overload(overload_result.free_function_overload);
		} else {
			binary_operator_node.set_resolved_member_operator_overload(overload_result.member_overload, overload_result.declaring_type);
		}
		binary_operator_node.set_recorded_equality_rewrite_negate(equality_rewrite_negate);
	} else {
		binary_operator_node.set_no_match_operator_overload();
	}
}

ParseResult Parser::parse_expression(int precedence, ExpressionContext context) {
#if WITH_PARSER_RUNTIME_STATS
	FLASHCPP_PARSER_RUNTIME_PHASE(Expression);
	if (runtime_stats_enabled_) {
		switch (context) {
		case ExpressionContext::Normal:
			++runtime_stats_.expression_context_normal_calls;
			break;
		case ExpressionContext::Decltype:
			++runtime_stats_.expression_context_decltype_calls;
			break;
		case ExpressionContext::TemplateTypeArg:
			++runtime_stats_.expression_context_template_arg_calls;
			break;
		case ExpressionContext::RequiresClause:
			++runtime_stats_.expression_context_requires_clause_calls;
			break;
		case ExpressionContext::ConceptDefinition:
			++runtime_stats_.expression_context_concept_definition_calls;
			break;
		}
	}
#endif
	static thread_local int recursion_depth = 0;
	// Flat binary chains and simple unary prefixes no longer recurse/iterate artificially,
	// so this guard only needs to catch genuinely pathological nesting such as very deep
	// parenthesized/sub-expression recursion while staying comfortably above real tests.
	constexpr int MAX_RECURSION_DEPTH = 2048;

	// RAII guard to ensure recursion_depth is decremented on all exit paths
	struct ExprRecursionGuard {
		int& depth;
		ExprRecursionGuard(int& d) : depth(d) { ++depth; }
		~ExprRecursionGuard() { --depth; }
	} guard(recursion_depth);

	if (recursion_depth > MAX_RECURSION_DEPTH) {
		FLASH_LOG_FORMAT(Parser, Error, "Hit MAX_RECURSION_DEPTH limit ({}) in parse_expression", MAX_RECURSION_DEPTH);
		return ParseResult::error("Parser error: maximum recursion depth exceeded", current_token_);
	}

	FLASH_LOG_FORMAT(Parser, Debug, ">>> parse_expression: Starting with precedence={}, context={}, depth={}, current token: {}",
					 precedence, static_cast<int>(context), recursion_depth,
					 !peek().is_eof() ? std::string(peek_info().value()) : "N/A");

	ParseResult result = parse_unary_expression(context);
	if (result.is_error()) {
		FLASH_LOG(Parser, Debug, "parse_expression: parse_unary_expression failed: ", result.error_message());
		return result;
	}

	// Pointer-to-member (.* / ->*) binds weaker than unary/cast and stronger than
	// multiplicative operators. Apply it here so every Pratt entry (including
	// high min-precedence RHS parses) still forms pm-expressions correctly.
	if (result.node().has_value()) {
		result = apply_pointer_to_member_operators(*result.node(), context);
		if (result.is_error()) {
			return result;
		}
	}

	auto isParserAtSameToken = [](const Token& lhs, const Token& rhs) {
		return lhs.type() == rhs.type() &&
			   lhs.value() == rhs.value() &&
			   lhs.line() == rhs.line() &&
			   lhs.column() == rhs.column() &&
			   lhs.file_index() == rhs.file_index();
	};

	auto makeBinaryLoopStallError = [&]() {
		Token stalled_token = peek_info();
		FLASH_LOG(Parser, Error, "parse_expression binary operator loop stalled at token '", stalled_token.value(),
				  "' on line ", stalled_token.line(), " column ", stalled_token.column());
		return ParseResult::error("Parser error: stalled while parsing binary expression", stalled_token);
	};
	while (true) {
#if WITH_PARSER_RUNTIME_STATS
		if (runtime_stats_enabled_) {
			++runtime_stats_.expression_binary_loop_iterations;
		}
#endif
		// Safety check: ensure we have a token to examine
		if (peek().is_eof()) {
			break;
		}
		Token loop_start_token = peek_info();

		// Check if the current token is a binary operator or comma (which can be an operator)
		bool is_operator = peek().is_operator();
		bool is_comma = peek().is_punctuator() && peek() == ","_tok;

		if (!is_operator && !is_comma) {
			break;
		}

		// Skip pack expansion operator '...' - it should be handled by the caller (e.g., function call argument parsing)
		if (peek() == "..."_tok) {
			break;
		}
		if ((is_comma || is_operator) &&
			isFoldOperatorToken(peek_info().value()) &&
			peek_info(1).type() == Token::Type::Punctuator &&
			peek_info(1).value() == "...") {
			break;
		}

		// Skip ternary operator '?' - it's handled separately below
		if (is_operator && peek() == "?"_tok) {
			break;
		}

		// In TemplateTypeArg context, stop at '>' and ',' as they delimit template arguments
		// This allows parsing expressions like "T::value || X::value" while stopping at the
		// template argument delimiter
		if (context == ExpressionContext::TemplateTypeArg) {
			if (peek() == ">"_tok || peek() == ">>"_tok) {
				break;  // Stop at template closing bracket
			}
			if (peek() == ","_tok) {
				break;  // Stop at template argument separator
			}
		}

		// Phase 1: C++20 Template Argument Disambiguation
		// Phase 3: Enhanced with context-aware disambiguation
		// Before treating '<' as a comparison operator, check if it could be template arguments
		// This handles cases like: decltype(ns::func<Args...>(0)) where '<' after qualified-id
		// should be parsed as template arguments, not as less-than operator
		//
		// Context-aware rules:
		// - Decltype context: strongly prefer template arguments (strictest)
		// - TemplateTypeArg context: prefer template arguments
		// - RequiresClause context: prefer template arguments
		// - Normal context: use regular disambiguation
		if (is_operator && peek() == "<"_tok && result.node().has_value()) {
#if WITH_PARSER_RUNTIME_STATS
			if (runtime_stats_enabled_) {
				++runtime_stats_.expression_template_disambiguation_checks;
			}
#endif
			FLASH_LOG(Parser, Debug, "Binary operator loop: checking if '<' is template arguments, context=", static_cast<int>(context));

			// Check if the left side could be a template name
			// Don't attempt template argument parsing if it's clearly a simple variable
			bool could_be_template_name = false;

			if (result.node()->is<ExpressionNode>()) {
				const auto& expr = result.node()->as<ExpressionNode>();

				// Check if it's an identifier that could be a template
				if (std::holds_alternative<IdentifierNode>(expr)) {
					const auto& ident = std::get<IdentifierNode>(expr);
					std::string_view ident_name = ident.name();

					// Check if this identifier is in the symbol table as a regular variable
					auto symbol_type = gSymbolTable.lookup(StringTable::getOrInternStringHandle(ident_name),
														   gSymbolTable.get_current_scope_handle());

					// If it's a variable, don't try template argument parsing
					if (symbol_type && (symbol_type->is<VariableDeclarationNode>() ||
										symbol_type->is<DeclarationNode>())) {
						could_be_template_name =
							gTemplateRegistry.lookupTemplate(ident_name).has_value() ||
							gTemplateRegistry.lookup_alias_template(ident_name).has_value() ||
							gTemplateRegistry.lookupVariableTemplate(ident_name).has_value() ||
							gConceptRegistry.hasConcept(ident_name);
					} else {
						// Not a known variable, could be a template
						could_be_template_name = true;
					}
				} else if (CallInfo::tryFrom(expr).has_value() ||
						   std::holds_alternative<ConstructorCallNode>(expr)) {
					// Function calls and constructor calls cannot have template arguments after them.
					// This handles cases like:
					// - T(-1) < T(0) where T is a template parameter used in functional-style cast
					// - func() < value where func is a function call
					// In both cases, '<' after the call expression is a comparison operator, not
					// the start of template arguments. This is because:
					// 1. The result of a function/constructor call is a value, not a template name
					// 2. C++ doesn't allow template arguments to follow call expressions
					// Note: This is safe because if a function returns a template type, the template
					// instantiation happens at the function definition, not at the call site.
					could_be_template_name = false;
				} else if (std::holds_alternative<QualifiedIdentifierNode>(expr) ||
						   std::holds_alternative<MemberAccessNode>(expr)) {
					// For qualified identifiers like R1<T>::num or member access expressions,
					// we need to check if the final member could be a template.
					// In TemplateTypeArg context, patterns like _R1::num < _R2::num> should be
					// parsed as comparisons, not as _R1::num<_R2::num> (template instantiation).
					//
					// The key insight is: for dependent member access (where the base is a template
					// parameter), the member is likely a static data member, not a member template.
					// Even if could_be_template_arguments() succeeds (because _R2::num> looks like
					// valid template arguments), we should prefer treating < as comparison in
					// TemplateTypeArg context.
					//
					// Strategy:
					// 1. Extract the final member name from the qualified identifier
					// 2. Check if it's a known template (class or variable template)
					// 3. If not a known template AND we're in TemplateTypeArg context,
					//    treat < as comparison operator

					std::string_view member_name;
					StringHandle qualified_lookup_name{};
					if (const auto* qual_id = std::get_if<QualifiedIdentifierNode>(&expr)) {
						member_name = qual_id->name();
						qualified_lookup_name = gNamespaceRegistry.buildQualifiedIdentifier(
							qual_id->namespace_handle(), qual_id->nameHandle());
					} else {
						const auto& member_access = std::get<MemberAccessNode>(expr);
						member_name = member_access.member_name();
					}

					// Check if the member is a known template, including a
					// namespace-qualified template-name found by [temp.names] lookup.
					if (findKnownQualifiedMemberTemplate(member_name, member_name).has_value() ||
						(qualified_lookup_name.isValid() &&
						 templateNameDenotesTypeProducingTemplate(qualified_lookup_name))) {
						// Member is a known template, allow template argument parsing
						could_be_template_name = true;
					} else if (context == ExpressionContext::TemplateTypeArg) {
						// Member is NOT a known template and we're parsing template arguments
						// This is likely a pattern like: integral_constant<bool, _R1::num < _R2::num>
						// where < is a comparison operator, not template arguments
						FLASH_LOG(Parser, Debug, "In TemplateTypeArg context, member '", member_name,
								  "' is not a known template - treating '<' as comparison operator");
						could_be_template_name = false;
					} else {
						// Not in TemplateTypeArg context, be conservative and allow template parsing
						could_be_template_name = true;
					}
				} else {
					// Not a simple identifier, could be a complex expression that needs template args
					could_be_template_name = true;
				}
			} else {
				// Not an expression node, be conservative and allow template parsing
				could_be_template_name = true;
			}

			// Use lookahead to check if this could be template arguments
			// In Decltype context, be more aggressive about treating < as template arguments
			TemplateTypeArgParsingResult template_args;
			if (could_be_template_name) {
				template_args = parse_explicit_template_arguments_as_result(TokenDestroyPattern::Restore);
			}

			if (template_args) {
#if WITH_PARSER_RUNTIME_STATS
				if (runtime_stats_enabled_) {
					++runtime_stats_.expression_template_disambiguation_success;
				}
#endif
				FLASH_LOG(Parser, Debug, "Confirmed: '<' starts template arguments, not comparison operator");

				// Check if followed by '::' for qualified member access
				// This handles patterns like: Base<T>::member(args)
				if (peek() == "::"_tok) {
					advance(); // consume '::'

					// Expect member name
					if (!peek().is_identifier()) {
						return ParseResult::error("Expected identifier after '::'", current_token_);
					}
					Token member_token = peek_info();
					advance(); // consume member name

					// Build the qualified name for lookup
					std::string_view base_name;
					if (result.node()->is<ExpressionNode>()) {
						const auto& expr = result.node()->as<ExpressionNode>();
						if (const auto* identifier_ptr = std::get_if<IdentifierNode>(&expr)) {
							base_name = identifier_ptr->name();
						} else if (const auto* qualified_ptr = std::get_if<QualifiedIdentifierNode>(&expr)) {
							base_name = buildQualifiedNameFromHandle(qualified_ptr->namespace_handle(), qualified_ptr->name());
						}
					}

					// Check if followed by '(' for function call
					if (peek() == "("_tok) {
						advance(); // consume '('

						auto args_result = parse_function_arguments(FlashCpp::FunctionArgumentContext{
							.handle_pack_expansion = true,
							.collect_types = true,
							.expand_simple_packs = false});
						if (!args_result.success) {
							return ParseResult::error(args_result.error_message, args_result.error_token.value_or(current_token_));
						}

						if (!consume(")"_tok)) {
							return ParseResult::error("Expected ')' after function call arguments", current_token_);
						}

						// Try to resolve Template<Args>::member to a real member function declaration
						const DeclarationNode* decl_ptr = nullptr;
						const FunctionDeclarationNode* func_decl_ptr = nullptr;

						if (!base_name.empty()) {
							AliasTemplateMaterializationResult materialized_owner =
								materializeTemplateInstantiationForLookup(base_name, template_args.read_template_type_args());
							std::string_view instantiated_class_name = materialized_owner.instantiated_name;

							auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(instantiated_class_name));
							if (type_it != getTypesByNameMap().end() && type_it->second) {
								const StructTypeInfo* struct_info = type_it->second->getStructInfo();
								if (struct_info) {
									StringHandle member_name_handle = StringTable::getOrInternStringHandle(member_token.value());
									const FunctionDeclarationNode* first_name_match = nullptr;
									size_t call_arg_count = args_result.args.size();
									for (const auto& member_func : struct_info->member_functions) {
										if (member_func.getName() == member_name_handle && member_func.function_decl.is<FunctionDeclarationNode>()) {
											const FunctionDeclarationNode& candidate = member_func.function_decl.as<FunctionDeclarationNode>();
											if (!first_name_match) {
												first_name_match = &candidate;
											}
											if (candidate.parameter_nodes().size() == call_arg_count) {
												func_decl_ptr = &candidate;
												decl_ptr = &func_decl_ptr->decl_node();
												break;
											}
										}
									}
									if (!decl_ptr && first_name_match) {
										func_decl_ptr = first_name_match;
										decl_ptr = &func_decl_ptr->decl_node();
									}
								}
							}
						}

						// Fall back to forward declaration if lookup failed
						if (!decl_ptr) {
							auto type_node = emplace_node<TypeSpecifierNode>(TypeCategory::Int, TypeQualifier::None, 32, Token(), CVQualifier::None);
							auto forward_decl = emplace_node<DeclarationNode>(type_node, member_token);
							decl_ptr = &forward_decl.as<DeclarationNode>();
						}

						auto call_node = emplace_node<ExpressionNode>(
							func_decl_ptr
								? makeResolvedCallExpr(*func_decl_ptr, std::move(args_result.args), member_token)
								: makeDirectCallExpr(*decl_ptr, std::move(args_result.args), member_token));
						if (func_decl_ptr && func_decl_ptr->has_mangled_name()) {
							setCallMangledName(call_node.as<ExpressionNode>(), func_decl_ptr->mangled_name());
						}
						result = ParseResult::success(call_node);
						if (isParserAtSameToken(loop_start_token, peek_info())) {
							return makeBinaryLoopStallError();
						}
						continue;
					}

					// [temp.names]: in a template-argument context, a template-id
					// owner followed by `::member` keeps the concrete owner
					// specialization identity when `member` is a published
					// template-owned template-template argument; it is not a
					// comparison chain or a bare member identifier.
					if (context == ExpressionContext::TemplateTypeArg && !base_name.empty() && isAtTemplateArgumentTerminator()) {
						const bool global_qualified = base_name.starts_with("::");
						const std::optional<StringHandle> owner_handle = tryResolvePublishedTemplateOwnedArgumentOwner(
							base_name, template_args.read_template_type_args(), member_token.handle(), global_qualified);
						if (owner_handle.has_value()) {
							NamespaceHandle owner_ns = gNamespaceRegistry.getOrCreateNamespace(
								NamespaceRegistry::GLOBAL_NAMESPACE, *owner_handle);
							auto ident_node = emplace_node<ExpressionNode>(QualifiedIdentifierNode(owner_ns, member_token));
							result = ParseResult::success(ident_node);
							if (isParserAtSameToken(loop_start_token, peek_info())) {
								return makeBinaryLoopStallError();
							}
							continue;
						}
					}

					// Not a function call - just a qualified identifier access
					auto ident_node = emplace_node<ExpressionNode>(IdentifierNode(member_token));
					result = ParseResult::success(ident_node);
					if (isParserAtSameToken(loop_start_token, peek_info())) {
						return makeBinaryLoopStallError();
					}
					continue;
				}

				if (peek() == "("_tok && result.node()->is<ExpressionNode>()) {
					const ExpressionNode& callee_expr = result.node()->as<ExpressionNode>();
					if (const auto* identifier_ptr = std::get_if<IdentifierNode>(&callee_expr)) {
						Token callee_token = identifier_ptr->identifier_token();
						advance(); // consume '('

						auto args_result = parse_function_arguments(FlashCpp::FunctionArgumentContext{
							.handle_pack_expansion = true,
							.collect_types = true,
							.expand_simple_packs = true,
							.callee_name = callee_token.value()});
						if (!args_result.success) {
							return ParseResult::error(
								args_result.error_message,
								args_result.error_token.value_or(current_token_));
						}
						if (!consume(")"_tok)) {
							return ParseResult::error(
								"Expected ')' after function call arguments",
								current_token_);
						}

						const TemplateArgumentVector& explicit_args =
							template_args.read_template_type_args();
						std::optional<ASTNode> instantiated_func =
							try_instantiate_template_explicit(
								callee_token.value(),
								explicit_args,
								args_result.arg_types);
						if (!instantiated_func.has_value()) {
							NamespaceHandle current_namespace =
								gSymbolTable.get_current_namespace_handle();
							if (!current_namespace.isGlobal()) {
								StringHandle qualified_handle =
									gNamespaceRegistry.buildQualifiedIdentifier(
										current_namespace,
										callee_token.handle());
								instantiated_func =
									try_instantiate_template_explicit(
										StringTable::getStringView(qualified_handle),
										explicit_args,
										args_result.arg_types);
							}
						}

						if (instantiated_func.has_value()) {
							result = ParseResult::success(
								emplace_node<ExpressionNode>(
									makeCallExprFromNode(
										*instantiated_func,
										std::move(args_result.args),
										callee_token)));
						} else {
							auto type_node = emplace_node<TypeSpecifierNode>(
								TypeCategory::Auto,
								TypeQualifier::None,
								get_type_size_bits(TypeCategory::Auto),
								callee_token,
								CVQualifier::None);
							auto placeholder_decl =
								emplace_node<DeclarationNode>(type_node, callee_token);
							result = ParseResult::success(
								emplace_node<ExpressionNode>(
									makeDirectCallExpr(
										placeholder_decl.as<DeclarationNode>(),
										std::move(args_result.args),
										callee_token)));
						}
						if (isParserAtSameToken(loop_start_token, peek_info())) {
							return makeBinaryLoopStallError();
						}
						continue;
					}
				}

				// Template arguments were parsed but followed by '(' instead of '::'.
				// The binary expression loop cannot handle template function calls —
				// that should have been handled by parse_primary_expression or
				// parse_postfix_expression.  Break out of the binary loop; the Restore
				// destructor rewinds the token position back to before '<' so the
				// caller sees '<' and treats it as a comparison operator.
#if WITH_PARSER_RUNTIME_STATS
				if (runtime_stats_enabled_) {
					++runtime_stats_.expression_template_disambiguation_breaks;
				}
#endif
				break;
			}
			// If parse_explicit_template_arguments_as_result() returned an invalid result, fall through to treat '<' as operator
		}

		// Get the precedence of the current operator
		int current_operator_precedence =
			get_operator_precedence(peek_info().value());

		// If the current operator has lower precedence than the provided
		// precedence, stop parsing the expression
		if (current_operator_precedence < precedence) {
			break;
		}

		// Consume the operator token
		Token operator_token = current_token_;
		advance();
#if WITH_PARSER_RUNTIME_STATS
		if (runtime_stats_enabled_) {
			++runtime_stats_.expression_binary_operators_consumed;
		}
#endif

		// Parse the right-hand side expression
#if WITH_PARSER_RUNTIME_STATS
		if (runtime_stats_enabled_) {
			++runtime_stats_.expression_rhs_recursive_calls;
		}
#endif
		ParseResult rhs_result = parse_expression(current_operator_precedence + 1, context);
		if (rhs_result.is_error()) {
			return rhs_result;
		}

		if (auto leftNode = result.node()) {
			if (auto rightNode = rhs_result.node()) {
				// SFINAE: validate binary operator for struct types
				// When in SFINAE context (e.g., decltype(a + b)), check that the
				// operator is actually defined for the operand types. For struct types,
				// this means checking member operator overloads and free operator functions.
				if (template_instantiation_mode_ == TemplateInstantiationMode::SoftProbe &&
					!sfinae_type_map_.empty()) {
					auto resolve_operand_type_index = [&](const ASTNode& operand) -> TypeIndex {
						if (!operand.is<ExpressionNode>())
							return TypeIndex{};
						const ExpressionNode& expr = operand.as<ExpressionNode>();
						if (!std::holds_alternative<IdentifierNode>(expr))
							return TypeIndex{};
						const auto& ident = std::get<IdentifierNode>(expr);
						auto symbol = lookup_symbol(ident.nameHandle());
						if (!symbol.has_value())
							return TypeIndex{};
						const DeclarationNode* decl = get_decl_from_symbol(*symbol);
						if (!decl)
							return TypeIndex{};
						const auto& type_spec = decl->type_specifier_node();
						if (!is_struct_type(type_spec.category()))
							return TypeIndex{};
						TypeIndex type_idx = type_spec.type_index();
						// Resolve template parameter types via sfinae_type_map_
						if (const TypeInfo* type_info = tryGetTypeInfo(type_idx)) {
							StringHandle type_name_handle = type_info->name();
							auto subst_it = sfinae_type_map_.find(type_name_handle);
							if (subst_it != sfinae_type_map_.end()) {
								type_idx = subst_it->second;
							} else {
								// Unresolved template parameter — skip validation
								return TypeIndex{};
							}
						}
						return type_idx;
					};

					auto resolve_sfinae_type_index = [&](TypeIndex type_idx) -> TypeIndex {
						if (const TypeInfo* type_info = tryGetTypeInfo(type_idx)) {
							StringHandle type_name_handle = type_info->name();
							auto subst_it = sfinae_type_map_.find(type_name_handle);
							if (subst_it != sfinae_type_map_.end()) {
								return subst_it->second;
							}
						}
						return type_idx;
					};

					auto apply_resolved_sfinae_type = [&](std::optional<TypeSpecifierNode>& type_spec, TypeIndex type_idx) {
						if (!type_spec.has_value() || !tryGetTypeInfo(type_idx))
							return;
						type_spec->set_type_index(type_idx);
						TypeCategory resolved_type = type_idx.category();
						if (resolved_type == TypeCategory::Invalid || resolved_type == TypeCategory::Void) {
							resolved_type = TypeCategory::Struct;
						}
						type_spec->set_category(resolved_type);
					};

					TypeIndex left_type_idx = resolve_operand_type_index(*leftNode);
					TypeIndex right_type_idx = resolve_operand_type_index(*rightNode);
					auto left_type_spec = get_expression_type(*leftNode);
					auto right_type_spec = get_expression_type(*rightNode);
					if (left_type_spec.has_value() && !left_type_idx.is_valid()) {
						left_type_idx = resolve_sfinae_type_index(left_type_spec->type_index());
					}
					if (right_type_spec.has_value() && !right_type_idx.is_valid()) {
						right_type_idx = resolve_sfinae_type_index(right_type_spec->type_index());
					}
					apply_resolved_sfinae_type(left_type_spec, left_type_idx);
					apply_resolved_sfinae_type(right_type_spec, right_type_idx);
					if (left_type_spec.has_value() && right_type_spec.has_value()) {
						adjust_argument_type_for_overload_resolution(*leftNode, *left_type_spec);
						adjust_argument_type_for_overload_resolution(*rightNode, *right_type_spec);
					}

					bool should_validate_operator =
						left_type_spec.has_value() && right_type_spec.has_value() &&
						(isUserDefinedBinaryOperatorOperandType(*left_type_spec) || isUserDefinedBinaryOperatorOperandType(*right_type_spec));

					// If at least one operand has a concrete user-defined type, validate the operator exists
					if (should_validate_operator) {
						bool operator_found = false;
						std::string_view op_symbol = operator_token.value();

						if (left_type_spec.has_value() && right_type_spec.has_value() && isConcreteBinaryOperatorOperandType(*left_type_spec) && isConcreteBinaryOperatorOperandType(*right_type_spec)) {
							OverloadableOperator op_kind = stringToOverloadableOperator(op_symbol);
							auto overload_result = findBinaryOperatorOverloadWithFreeFunction(
								*left_type_spec,
								*right_type_spec,
								op_kind,
								gSymbolTable,
								&*leftNode,
								&*rightNode);
							if (op_kind != OverloadableOperator::Assign) {
								if (const FunctionDeclarationNode* instantiated_overload =
										tryInstantiateOperatorTemplateForBinary(
											op_symbol,
											*left_type_spec,
											*right_type_spec,
											*leftNode,
											*rightNode)) {
									if (!overload_result.has_match ||
										overload_result.is_ambiguous ||
										(overload_result.is_free_function &&
										 isTemplateDerivedFreeFunction(overload_result.free_function_overload))) {
										overload_result = OperatorOverloadResult(instantiated_overload);
									}
								}
							}
							if (overload_result.is_ambiguous) {
								return ParseResult::error("SFINAE: ambiguous operator overload for '" + std::string(op_symbol) + "'", operator_token);
							}
							if (overload_result.has_match) {
								operator_found = true;
							}
						}

						if (!operator_found) {
							return ParseResult::error("SFINAE: operator not defined for type", operator_token);
						}
					}
				}

				BinaryOperatorNode binary_operator_node(operator_token, *leftNode, *rightNode);
					annotateConcreteBinaryOperatorOverload(binary_operator_node);

					// Create the binary operation and update the result
				auto binary_op = emplace_node<ExpressionNode>(binary_operator_node);
				result = ParseResult::success(binary_op);
				if (isParserAtSameToken(loop_start_token, peek_info())) {
					return makeBinaryLoopStallError();
				}
			}
		}
	}

	// Check for ternary operator (condition ? true_expr : false_expr)
	// Ternary has precedence 5 (between assignment=3 and logical-or=7)
	// Only parse ternary if we're at a precedence level that allows it
	if (precedence <= 5 && peek() == "?"_tok) {
#if WITH_PARSER_RUNTIME_STATS
		if (runtime_stats_enabled_) {
			++runtime_stats_.expression_ternary_operators;
		}
#endif
		advance();  // Consume '?'
		Token question_token = current_token_;  // Save the '?' token

		// Parse the true expression (allow lower precedence on the right)
		// IMPORTANT: Pass the context to preserve template argument parsing mode
		// This ensures that '<' and '>' inside ternary branches are handled correctly
		// when the ternary is itself inside template arguments (e.g., integral_constant<int, (x < 0) ? -1 : 1>)
		ParseResult true_result = parse_expression(0, context);
		if (true_result.is_error()) {
			return true_result;
		}

		// Expect ':'
		if (peek() != ":"_tok) {
			return ParseResult::error("Expected ':' in ternary operator", current_token_);
		}
		advance();  // Consume ':'

		// Parse the false expression (use precedence 5 for right-associativity)
		// IMPORTANT: Pass the context to preserve template argument parsing mode
		ParseResult false_result = parse_expression(5, context);
		if (false_result.is_error()) {
			return false_result;
		}

		if (auto condition_node = result.node()) {
			if (auto true_node = true_result.node()) {
				if (auto false_node = false_result.node()) {
					// Create the ternary operator node
					auto ternary_op = emplace_node<ExpressionNode>(
						TernaryOperatorNode(*condition_node, *true_node, *false_node, question_token));
					result = ParseResult::success(ternary_op);
				}
			}
		}
	}

	return result;
}

bool Parser::isFoldOperatorToken(std::string_view op) {
	return op == "," || op == "+" || op == "-" || op == "*" || op == "/" || op == "%" ||
		   op == "^" || op == "&" || op == "|" || op == "=" || op == "<" ||
		   op == ">" || op == "<<" || op == ">>" || op == "+=" || op == "-=" ||
		   op == "*=" || op == "/=" || op == "%=" || op == "^=" || op == "&=" ||
		   op == "|=" || op == "<<=" || op == ">>=" || op == "==" || op == "!=" ||
		   op == "<=" || op == ">=" || op == "&&" || op == "||" ||
		   op == ".*" || op == "->*";
}

std::optional<TypedNumeric> get_numeric_literal_type(std::string_view text) {
	// Convert the text to lowercase for case-insensitive parsing
	// and strip digit separators (') which are valid C++14+ syntax
	std::string lowerText;
	lowerText.reserve(text.size());
	for (char c : text) {
		if (c != '\'')
			lowerText.push_back(static_cast<char>(::tolower(static_cast<unsigned char>(c))));
	}

	TypedNumeric typeInfo;
	char* end_ptr = nullptr;

	// Check if this is a hex or binary literal FIRST, before checking for exponent
	// This is important because 'e' and 'f' are valid hex digits (a-f)
	bool is_hex_literal = lowerText.find("0x") == 0;
	bool is_binary_literal = lowerText.find("0b") == 0;

	// Check if this is a floating-point literal.
	// Hexadecimal floating literals use 'p'/'P' exponents (e.g. 0x1.0p-3),
	// while decimal floating literals use 'e'/'E'.
	bool has_decimal_point = lowerText.find('.') != std::string::npos;
	bool has_exponent = is_hex_literal
		? (lowerText.find('p') != std::string::npos)
		: (lowerText.find('e') != std::string::npos);
	bool has_float_suffix = !is_hex_literal && lowerText.find('f') != std::string::npos;
	bool is_floating_point = has_decimal_point || has_exponent || has_float_suffix;

	if (is_floating_point) {
		// Parse as floating-point literal
		double float_value = std::strtod(lowerText.c_str(), &end_ptr);
		typeInfo.value = float_value;

		// Check suffix to determine float vs double
		std::string_view suffix = end_ptr;

		// Branchless suffix detection using bit manipulation
		// Check for 'f' or 'F' suffix
		bool is_float = (suffix.find('f') != std::string_view::npos);
		// Check for 'l' or 'L' suffix (long double)
		bool is_long_double = (suffix.find('l') != std::string_view::npos) && !is_float;

		if (is_float) {
			typeInfo.type = TypeCategory::Float;
			typeInfo.sizeInBits = 32;
		} else if (is_long_double) {
			typeInfo.type = TypeCategory::LongDouble;
			typeInfo.sizeInBits = get_type_size_bits(TypeCategory::LongDouble);
		} else {
			typeInfo.type = TypeCategory::Double;
			typeInfo.sizeInBits = 64;
		}

		typeInfo.typeQualifier = TypeQualifier::None;
		return typeInfo;
	}

	// Integer literal parsing — extract numeric value and set end_ptr for suffix detection.
	// sizeInBits is derived from the resolved Type at the end of this function, not from digit count.
	if (is_hex_literal) {
		typeInfo.value = std::strtoull(lowerText.c_str() + 2, &end_ptr, 16);
	} else if (is_binary_literal) {
		typeInfo.value = std::strtoull(lowerText.c_str() + 2, &end_ptr, 2);
	} else if (lowerText.find("0") == 0 && lowerText.length() > 1 && lowerText[1] != '.') {
		// Octal literal (but not "0." which is a float)
		typeInfo.value = std::strtoull(lowerText.c_str() + 1, &end_ptr, 8);
	} else {
		// Decimal integer literal
		typeInfo.value = std::strtoull(lowerText.c_str(), &end_ptr, 10);
	}

	// Check for integer suffixes
	// Valid C++20 integer suffixes per [lex.icon]: u, l, ul, lu, ll, ull, llu
	// (case-insensitive; already lowercased above)
	// Constexpr lookup table stores the resolved type directly to avoid redundant counting.
	struct IntSuffixInfo {
		std::string_view text;
		TypeCategory signed_type;
		TypeCategory unsigned_type;
	};
	static constexpr IntSuffixInfo int_suffix_table[] = {
		{"u", TypeCategory::UnsignedInt, TypeCategory::UnsignedInt},
		{"l", TypeCategory::Long, TypeCategory::UnsignedLong},
		{"ul", TypeCategory::UnsignedLong, TypeCategory::UnsignedLong},
		{"lu", TypeCategory::UnsignedLong, TypeCategory::UnsignedLong},
		{"ll", TypeCategory::LongLong, TypeCategory::UnsignedLongLong},
		{"ull", TypeCategory::UnsignedLongLong, TypeCategory::UnsignedLongLong},
		{"llu", TypeCategory::UnsignedLongLong, TypeCategory::UnsignedLongLong},
	};
	static constexpr std::string_view suffixCharacters = "ul";
	std::string_view suffix = end_ptr;
	auto suffix_it = std::ranges::find_if(int_suffix_table,
										  [&](const IntSuffixInfo& info) { return info.text == suffix; });
	if (suffix_it != std::end(int_suffix_table)) {
		bool hasUnsigned = suffix.find('u') != std::string_view::npos;
		typeInfo.typeQualifier = hasUnsigned ? TypeQualifier::Unsigned : TypeQualifier::Signed;
		typeInfo.type = hasUnsigned ? suffix_it->unsigned_type : suffix_it->signed_type;
	} else if (!suffix.empty() &&
			   suffix.find_first_not_of(suffixCharacters) == std::string_view::npos) {
		// All chars are u/l but not a valid combination (e.g., "lul", "lll", "uu")
		return std::nullopt;
	} else {
		// No suffix: determine type from the value per C++20 [lex.icon] Table 8.
		// Decimal: int → long → long long (first signed type that can represent the value).
		// Hex/octal/binary: int → unsigned int → long → unsigned long → long long → unsigned long long.
		auto val = std::get<unsigned long long>(typeInfo.value);
		bool is_decimal = !is_hex_literal && !is_binary_literal &&
						  !(lowerText.find("0") == 0 && lowerText.length() > 1 && lowerText[1] != '.');

		// The lexer may produce a negative literal token (e.g., "-1") when a minus sign
		// is immediately followed by digits.  strtoull("-1") wraps around to ULLONG_MAX,
		// which would incorrectly promote the type to LongLong.  For type-selection
		// purposes we use the magnitude of the value so that "-1" → Type::Int (same as "1").
		bool is_negative = !lowerText.empty() && lowerText[0] == '-';
		unsigned long long abs_val = is_negative ? (0ULL - val) : val;

		int int_bits = get_type_size_bits(TypeCategory::Int);
		int long_bits = get_type_size_bits(TypeCategory::Long);
		// long long is always 64 bits per C++ standard.

		if (is_decimal) {
			// Decimal unsuffixed: int → long → long long (signed only).
			// Use the magnitude for range checks so that e.g. "-1" is Type::Int.
			if (int_bits == 32 && abs_val <= 0x7FFFFFFFULL) {
				typeInfo.type = TypeCategory::Int;
				typeInfo.typeQualifier = TypeQualifier::Signed;
			} else if (long_bits == 64 && abs_val <= 0x7FFFFFFFFFFFFFFFULL) {
				typeInfo.type = TypeCategory::Long;
				typeInfo.typeQualifier = TypeQualifier::Signed;
			} else if (long_bits == 32 && abs_val <= 0x7FFFFFFFULL) {
				// LLP64 (Windows): long is 32-bit, same range as int → skip to long long.
				typeInfo.type = TypeCategory::Int;
				typeInfo.typeQualifier = TypeQualifier::Signed;
			} else {
				typeInfo.type = TypeCategory::LongLong;
				typeInfo.typeQualifier = TypeQualifier::Signed;
			}
		} else {
			// Hex/octal/binary unsuffixed: int → unsigned int → long → unsigned long → long long → unsigned long long.
			unsigned long long int_max_signed = (1ULL << (int_bits - 1)) - 1;
			unsigned long long int_max_unsigned = (1ULL << int_bits) - 1;
			unsigned long long long_max_signed = (long_bits == 64) ? 0x7FFFFFFFFFFFFFFFULL : (1ULL << (long_bits - 1)) - 1;
			unsigned long long long_max_unsigned = (long_bits == 64) ? 0xFFFFFFFFFFFFFFFFULL : (1ULL << long_bits) - 1;

			if (val <= int_max_signed) {
				typeInfo.type = TypeCategory::Int;
				typeInfo.typeQualifier = TypeQualifier::Signed;
			} else if (val <= int_max_unsigned) {
				typeInfo.type = TypeCategory::UnsignedInt;
				typeInfo.typeQualifier = TypeQualifier::Unsigned;
			} else if (val <= long_max_signed) {
				typeInfo.type = TypeCategory::Long;
				typeInfo.typeQualifier = TypeQualifier::Signed;
			} else if (val <= long_max_unsigned) {
				typeInfo.type = TypeCategory::UnsignedLong;
				typeInfo.typeQualifier = TypeQualifier::Unsigned;
			} else if (val <= 0x7FFFFFFFFFFFFFFFULL) {
				typeInfo.type = TypeCategory::LongLong;
				typeInfo.typeQualifier = TypeQualifier::Signed;
			} else {
				typeInfo.type = TypeCategory::UnsignedLongLong;
				typeInfo.typeQualifier = TypeQualifier::Unsigned;
			}
		}
	}

	// Always set sizeInBits from the resolved type so it matches the C++ standard,
	// rather than relying on the digit-based estimate which can be wrong
	// (e.g. suffix chars counted as digits for hex/binary/octal literals).
	typeInfo.sizeInBits = static_cast<unsigned char>(get_type_size_bits(typeInfo.type));

	return typeInfo;
}

int Parser::get_operator_precedence(const std::string_view& op) {
	// C++ operator precedence (higher number = higher precedence)
	// Standard precedence order: Shift > Three-Way (<=>)  > Relational
	static const std::unordered_map<std::string_view, int> precedence_map = {
			// Pointer-to-member (precedence 18) — above multiplicative.
			// Lexer emits '.'/'->' + '*' separately; handled in apply_pointer_to_member_operators.
			// Entries kept for documentation / fold-operator completeness if fused later.
		{".*", 18},
		{"->*", 18},
			// Multiplicative (precedence 17)
		{"*", 17},
		{"/", 17},
		{"%", 17},
			// Additive (precedence 16)
		{"+", 16},
		{"-", 16},
			// Shift (precedence 15)
		{"<<", 15},
		{">>", 15},
			// Spaceship/Three-way comparison (precedence 14) - C++20 standard compliant
		{"<=>", 14},
			// Relational (precedence 13)
		{"<", 13},
		{"<=", 13},
		{">", 13},
		{">=", 13},
			// Equality (precedence 12)
		{"==", 12},
		{"!=", 12},
			// Bitwise AND (precedence 11)
		{"&", 11},
			// Bitwise XOR (precedence 10)
		{"^", 10},
			// Bitwise OR (precedence 9)
		{"|", 9},
			// Logical AND (precedence 8)
		{"&&", 8},
			// Logical OR (precedence 7)
		{"||", 7},
			// Ternary conditional (precedence 5, handled specially in parse_expression)
		{"?", 5},
			// Assignment operators (precedence 3, right-associative, lowest precedence)
		{"=", 3},
		{"+=", 3},
		{"-=", 3},
		{"*=", 3},
		{"/=", 3},
		{"%=", 3},
		{"&=", 3},
		{"|=", 3},
		{"^=", 3},
		{"<<=", 3},
		{">>=", 3},
			// Comma operator (precedence 1, lowest precedence)
		{",", 1},
	};

	auto it = precedence_map.find(op);
	if (it != precedence_map.end()) {
		return it->second;
	} else {
		// Log warning for unknown operators to help debugging
		FLASH_LOG(Parser, Warning, "Unknown operator '", op, "' in get_operator_precedence, returning 0");
		return 0;
	}
}

bool Parser::consume_keyword(const std::string_view& value) {
	if (peek().is_keyword() &&
		peek_info().value() == value) {
		advance(); // consume keyword
		return true;
	}
	return false;
}

bool Parser::consume_punctuator(const std::string_view& value) {
	if (peek().is_punctuator() &&
		peek_info().value() == value) {
		advance(); // consume punctuator
		return true;
	}
	return false;
}

// Skip C++ standard attributes like [[nodiscard]], [[maybe_unused]], etc.
void Parser::skip_cpp_attributes() {
	(void)skip_cpp_attributes_with_info();
}

Parser::CppAttributeInfo Parser::skip_cpp_attributes_with_info() {
	CppAttributeInfo info{};
	while (peek() == "["_tok && peek_info(1).value() == "[") {
		CppAttributeInfo block_info = consume_cpp_attribute_blocks();
		info.has_no_unique_address = info.has_no_unique_address || block_info.has_no_unique_address;
		info.has_noreturn = info.has_noreturn || block_info.has_noreturn;
	}

	// Also skip GCC-style attributes - they often appear together
	skip_gcc_attributes();
	return info;
}

Parser::CppAttributeInfo Parser::consume_cpp_attribute_blocks() {
	CppAttributeInfo info{};
	while (peek() == "["_tok) {
		auto next = peek_info(1);
		if (next.value() == "[") {
			// Found [[
			advance(); // consume first [
			advance(); // consume second [

			// Skip everything until ]]
			int bracket_depth = 2;
			int paren_depth = 0;
			bool at_attribute_start = true;
			bool using_namespace = false;
			bool saw_noreturn = false;
			while (!peek().is_eof() && bracket_depth > 0) {
				if (bracket_depth == 2 && paren_depth == 0 && at_attribute_start && peek() == "using"_tok) {
					using_namespace = true;
				}
				if (bracket_depth == 2 && paren_depth == 0 && at_attribute_start && peek().is_identifier()) {
					const std::string_view attribute_name = peek_info().value();
					const TokenKind following_token = peek(1);
					const bool unqualified_attribute = following_token == ","_tok || following_token == "]"_tok;
					if (!using_namespace && unqualified_attribute && attribute_name == "no_unique_address") {
						info.has_no_unique_address = true;
					}
					if (!using_namespace && unqualified_attribute && attribute_name == "noreturn") {
						if (saw_noreturn) {
							throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::InvalidNoreturnAttribute, DiagnosticSeverity::Error,
								lexer_.getSourceLocation(peek_info()), "noreturn may appear only once in an attribute list", {});
						}
						saw_noreturn = true;
						info.has_noreturn = true;
					}
					if (!using_namespace && attribute_name == "noreturn" && following_token == "("_tok) {
						throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::InvalidNoreturnAttribute, DiagnosticSeverity::Error,
							lexer_.getSourceLocation(peek_info()), "noreturn does not accept an argument clause", {});
					}
					at_attribute_start = false;
				}
				if (peek() == "("_tok) {
					paren_depth++;
				} else if (peek() == ")"_tok && paren_depth > 0) {
					paren_depth--;
				}
				if (peek() == "["_tok) {
					bracket_depth++;
				} else if (peek() == "]"_tok) {
					bracket_depth--;
				} else if (bracket_depth == 2 && paren_depth == 0 && peek() == ","_tok) {
					at_attribute_start = true;
				}
				advance();
			}
		} else {
			break; // Not [[, stop
		}
	}
	return info;
}

// Skip GCC-style __attribute__((...)) specifications
void Parser::skip_gcc_attributes() {
	while (!peek().is_eof() && (peek_info().value() == "__attribute__" || peek_info().value() == "__attribute")) {
		advance(); // consume "__attribute__" or "__attribute"

		// Expect ((
		if (peek() != "("_tok) {
			return; // Invalid __attribute__, return
		}
		advance(); // consume first (

		if (peek() != "("_tok) {
			return; // Invalid __attribute__, return
		}
		advance(); // consume second (

		// Skip everything until ))
		int paren_depth = 2;
		while (!peek().is_eof() && paren_depth > 0) {
			if (peek() == "("_tok) {
				paren_depth++;
			} else if (peek() == ")"_tok) {
				paren_depth--;
			}
			advance();
		}
	}
}

void Parser::skip_noop_gnu_qualifiers() {
	while (!peek().is_eof() && peek().is_identifier()) {
		std::string_view token = peek_info().value();
		if (token == "__restrict" || token == "__restrict__") {
			advance();
			continue;
		}
		break;
	}
}

bool Parser::skip_asm_suffix(std::optional<std::string_view>* asm_symbol_name) {
	if (peek().is_eof() || !peek().is_identifier()) {
		return false;
	}

	std::string_view token = peek_info().value();
	if (token != "__asm" && token != "__asm__") {
		return false;
	}

	SaveHandle saved_pos = save_token_position();
	advance(); // consume __asm / __asm__
	if (peek() != "("_tok) {
		restore_token_position(saved_pos);
		return false;
	}

	discard_saved_token(saved_pos);
	if (asm_symbol_name != nullptr) {
		const Token& literal_token = peek_info(1);
		if (literal_token.type() == Token::Type::StringLiteral) {
			std::string_view literal = literal_token.value();
			size_t first_quote = literal.find('"');
			size_t last_quote = literal.rfind('"');
			if (first_quote != std::string_view::npos && last_quote != std::string_view::npos && first_quote < last_quote) {
				*asm_symbol_name = literal.substr(first_quote + 1, last_quote - first_quote - 1);
			}
		}
	}
	skip_balanced_parens();
	return true;
}

// Skip noexcept specifier: noexcept or noexcept(expression)
void Parser::skip_noexcept_specifier() {
	if (peek().is_eof())
		return;

	// Check for noexcept keyword
	if (peek().is_keyword() && peek() == "noexcept"_tok) {
		advance(); // consume 'noexcept'

		// Check for optional noexcept(expression)
		if (peek() == "("_tok) {
			advance(); // consume '('

			// Skip everything until matching ')'
			int paren_depth = 1;
			while (!peek().is_eof() && paren_depth > 0) {
				if (peek() == "("_tok) {
					paren_depth++;
				} else if (peek() == ")"_tok) {
					paren_depth--;
				}
				advance();
			}
		}
	}
}

// Parse constructor exception specifier (noexcept or throw()).
// Applies the effective value to the constructor; throw() is noexcept(true).
// Returns an error result when the noexcept operand is malformed.
ParseResult Parser::parse_constructor_exception_specifier(ConstructorDeclarationNode& constructor, std::span<const ASTNode> params) {
	FlashCpp::FunctionSpecifiers specs;
	ParseResult result = parse_noexcept_specifier(specs, params);
	if (result.is_error()) {
		return result;
	}
	applyParsedNoexcept(constructor, specs);
	return ParseResult::success();
}

// Skip function trailing specifiers and attributes after parameters
// Handles: const, volatile, &, &&, noexcept, noexcept(...), throw(), = 0, __attribute__((...))
// Stops before: override, final, = default, = delete (callers handle those with semantic info),
//               requires (callers handle with proper parameter scope)
void Parser::skip_function_trailing_specifiers(FlashCpp::MemberQualifiers& out_quals) {
	// Clear any previously parsed requires clause
	last_parsed_requires_clause_.reset();

	// Reset output qualifiers
	out_quals = FlashCpp::MemberQualifiers{};

	while (!peek().is_eof()) {
		auto token = peek_info();

		CVQualifier cv = parse_cv_qualifiers();
		if (cv != CVQualifier::None) {
			out_quals.cv_qualifier |= cv;
			continue;
		}

		ReferenceQualifier ref = parse_reference_qualifier();
		if (ref != ReferenceQualifier::None) {
			out_quals.ref_qualifier = ref;
			continue;
		}

		// Handle noexcept
		if (token.type() == Token::Type::Keyword && token.value() == "noexcept") {
			skip_noexcept_specifier();
			continue;
		}

		// Handle throw() (old-style exception specification)
		if (token.type() == Token::Type::Keyword && token.value() == "throw") {
			advance(); // consume 'throw'
			if (peek() == "("_tok) {
				skip_balanced_parens();
			}
			continue;
		}

		// NOTE: Do NOT skip 'override' and 'final' here!
		// These keywords have semantic meaning for member functions and need to be
		// parsed and recorded by the calling code (struct parsing handles these).
		// Skipping them here would cause the member function parsing to miss
		// these important virtual function specifiers.

		// Handle __attribute__((...))
		if (token.value() == "__attribute__") {
			skip_gcc_attributes();
			continue;
		}

		// Handle GNU declaration suffix symbol renaming: __asm("symbol")
		if (skip_asm_suffix()) {
			continue;
		}

		// Stop before trailing requires clause - don't consume it here.
		// Callers like parse_static_member_function need to handle requires clauses
		// themselves so they can set up proper function parameter scope first.
		// This allows requires clauses referencing function parameters to work correctly.
		if (token.type() == Token::Type::Keyword && token.value() == "requires") {
			break;
		}

		// Handle pure virtual (= 0) — note: = default and = delete are NOT consumed here;
		// callers (struct body parsing, friend declarations, parse_static_member_function)
		// handle those explicitly so they can record the semantic information.
		if (token.type() == Token::Type::Punctuator && token.value() == "=") {
			auto next = peek_info(1);
			if (next.value() == "0") {
				advance(); // consume '='
				advance(); // consume 0
				continue;
			}
		}

		// Not a trailing specifier, stop
		break;
	}
}

[[noreturn]] void Parser::diagnoseMalformedRequiresClause(const Token& requires_token, std::string_view detail) const {
	StringBuilder message;
	message.append("Expected a constraint-expression after 'requires'");
	if (!detail.empty()) {
		message.append(": ").append(detail);
	}
	throw makeStructuredCompileError(
		context_.diagnostics(),
		DiagnosticId::MalformedRequiresClause,
		DiagnosticSeverity::Error,
		lexer_.getSourceLocation(requires_token),
		message.commit(),
		{});
}

// Parse and discard a trailing requires clause if present.
// Used by call sites that don't need to enforce the constraint (e.g., out-of-line definitions
// where the constraint was already recorded during the in-class declaration).
// For call sites that need parameter scope (e.g., parse_static_member_function),
// handle the requires clause directly instead of using this helper.
// Emit mode reports MalformedRequiresClause for a present 'requires' without a
// parseable constraint-expression; speculative callers use Silent.
std::optional<ASTNode> Parser::parse_trailing_requires_clause(RequiresClauseDiagnosticMode diagnostic_mode) {
	if (peek() == "requires"_tok) {
		Token requires_token = peek_info();
		advance(); // consume 'requires'
		// Use precedence 4 to exclude assignment operators (=, +=, etc.)
		// so that 'requires constraint = default;' doesn't consume '= default'.
		// Assignment has precedence 3. The binary operator parsing loop in `parse_expression`
		// continues for operators with precedence `>=` the given value. To stop before
		// assignment, we need a precedence of 4, so that `3 < 4` is true, causing the loop to terminate.
		auto constraint_result = parse_expression(4, ExpressionContext::Normal);
		if (!constraint_result.has_value()) {
			// A rule that already reported a structured diagnostic owns the error; do not duplicate it.
			if (diagnostic_mode == RequiresClauseDiagnosticMode::Emit && constraint_result.diagnostic_id() == DiagnosticId::None) {
				diagnoseMalformedRequiresClause(requires_token, constraint_result.error_message());
			}
			return std::nullopt;
		}
		if (auto node = constraint_result.node()) {
			return emplace_node<RequiresClauseNode>(*node, requires_token);
		}
	}
	return std::nullopt;
}

void Parser::skip_trailing_requires_clause() {
	(void)parse_trailing_requires_clause(RequiresClauseDiagnosticMode::Emit);
}

// Skip a requires clause whose expression failed to parse. The nested
// requires-expression form owns its own body braces, so consume those before
// stopping at the function body, ';' or a constructor initializer list.
void Parser::skip_trailing_requires_clause_for_identity() {
	if (peek() != "requires"_tok) {
		return;
	}
	advance(); // consume 'requires'
	if (peek() == "requires"_tok) {
		advance(); // consume the nested requires of a requires-expression
		if (peek() == "("_tok) {
			skip_balanced_parens();
		}
		if (peek() == "{"_tok) {
			skip_balanced_braces();
		}
		return;
	}
	if (peek() == "("_tok) {
		skip_balanced_parens();
		return;
	}
	while (!peek().is_eof() && peek() != "{"_tok && peek() != ";"_tok && peek() != ":"_tok) {
		advance();
	}
}

std::optional<ASTNode> Parser::mergeRequiresClauses(const std::optional<ASTNode>& head, const std::optional<ASTNode>& trailing) {
	if (!head.has_value()) {
		return trailing;
	}
	if (!trailing.has_value()) {
		return head;
	}
	if (!head->is<RequiresClauseNode>() || !trailing->is<RequiresClauseNode>()) {
		throw InternalError("requires clause has an unexpected node kind");
	}
	const RequiresClauseNode& head_clause = head->as<RequiresClauseNode>();
	const RequiresClauseNode& trailing_clause = trailing->as<RequiresClauseNode>();
	const Token conjunction(Token::Type::Operator, "&&"sv, head_clause.requires_token().line(),
		head_clause.requires_token().column(), head_clause.requires_token().file_index());
	const ASTNode combined_expression = emplace_node<ExpressionNode>(
		BinaryOperatorNode(conjunction, head_clause.constraint_expr(), trailing_clause.constraint_expr()));
	return emplace_node<RequiresClauseNode>(combined_expression, head_clause.requires_token());
}

// Parse a trailing requires clause for out-of-line identity resolution. Presence
// is reported separately so an unparseable clause cannot be mistaken for an
// unconstrained definition that matches a different declaration.
std::pair<bool, std::optional<ASTNode>> Parser::parse_trailing_requires_clause_for_identity() {
	if (peek() != "requires"_tok) {
		return {false, std::nullopt};
	}
	const SaveHandle requires_check = save_token_position();
	// Identity resolution stays fail-closed on a failed parse; the declaration
	// sites diagnose the malformed clause without changing that probe.
	std::optional<ASTNode> requires_clause = parse_trailing_requires_clause(RequiresClauseDiagnosticMode::Silent);
	if (requires_clause.has_value()) {
		discard_saved_token(requires_check);
		return {true, std::move(requires_clause)};
	}
	restore_token_position(requires_check);
	discard_saved_token(requires_check);
	skip_trailing_requires_clause_for_identity();
	return {true, std::nullopt};
}

// Consume pointer (*) and reference (& / &&) modifiers, applying them to the type specifier.
// Handles: T*, T**, T&, T&&, T*&, T* const*, etc.
// Per C++20 grammar [dcl.decl], ptr-operator (* cv-qualifier-seq? | & | &&) is part of
// the declarator, not the type-specifier-seq. This helper is called by declarator-parsing
// sites after parse_type_specifier() to consume the ptr-operator portion.
// Also consumes and ignores MSVC-specific pointer modifiers (__ptr32, __ptr64, __w64,
// __unaligned, __uptr, __sptr) that may appear after cv-qualifiers on pointer declarators.
void Parser::consume_pointer_ref_modifiers(TypeSpecifierNode& type_spec) {
	// Microsoft-specific pointer modifier check — same list used in parse_type_specifier()
	auto is_msvc_pointer_modifier = [](std::string_view kw) {
		return kw == "__ptr32" || kw == "__ptr64" || kw == "__w64" ||
			   kw == "__unaligned" || kw == "__uptr" || kw == "__sptr";
	};
	while (peek() == "*"_tok) {
		Token pointer_token = peek_info();
		advance(); // consume '*'
		CVQualifier ptr_cv = parse_cv_qualifiers(); // Parse CV-qualifiers after the * (const, volatile)
		skip_noop_gnu_qualifiers(); // Skip __restrict / __restrict__ after pointer CV-qualifiers
		ptr_cv |= parse_cv_qualifiers(); // Re-parse CV-qualifiers that may follow __restrict
		// Consume and ignore Microsoft-specific pointer modifiers
		while (peek().is_keyword() && is_msvc_pointer_modifier(peek_info().value())) {
			advance();
		}
		if (type_spec.is_reference() || type_spec.is_rvalue_reference()) {
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::PointerToReferenceType,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(pointer_token),
				"Cannot form a pointer to reference type",
				{});
		}
		type_spec.add_pointer_to_denoted_type(ptr_cv);
	}
	// Handle trailing CV-qualifiers before reference (e.g., Type volatile&, Type const&)
	// Only consume const/volatile when followed by & or && (possibly with more cv-qualifiers)
	// This avoids consuming const/volatile in non-reference contexts like member function qualifiers
	if (peek() == "const"_tok || peek() == "volatile"_tok) {
		SaveHandle cv_check = save_token_position();
		bool found_ref = false;
		CVQualifier trailing_cv = CVQualifier::None;
		trailing_cv = parse_cv_qualifiers();
		// Skip __restrict / __restrict__ that may appear between CV-qualifiers and & / &&
		while (!peek().is_eof() && peek().is_identifier()) {
			std::string_view tok = peek_info().value();
			if (tok == "__restrict" || tok == "__restrict__") {
				advance();
			} else {
				break;
			}
		}
		if (trailing_cv != CVQualifier::None && (peek() == "&"_tok || peek() == "&&"_tok)) {
			found_ref = true;
		}
		if (found_ref) {
			type_spec.add_cv_qualifier(trailing_cv);
			discard_saved_token(cv_check);
		} else {
			restore_token_position(cv_check);
		}
	}
	skip_noop_gnu_qualifiers(); // Skip __restrict / __restrict__ before reference qualifiers
	ReferenceQualifier ref = parse_reference_qualifier();
	if (ref != ReferenceQualifier::None) {
		if (type_spec.has_member_class() && type_spec.has_ordered_declarator() && !type_spec.is_reference()) {
			type_spec.prepend_ordered_declarator_component(
				ref == ReferenceQualifier::RValueReference ? DeclaratorComponent::rvalueReference() : DeclaratorComponent::lvalueReference());
		} else {
			type_spec.set_reference_qualifier(ref);
		}
	}
}

void Parser::consume_cast_type_id_postfix_modifiers(TypeSpecifierNode& type_spec) {
	type_spec.add_cv_qualifier(parse_cv_qualifiers());
	skip_noop_gnu_qualifiers();
	consume_pointer_ref_modifiers(type_spec);
}

// The shared type-id grammar keeps a member object pointer in its flat
// projection (pointee category, one member-pointer level, owner). A cast target
// instead needs the explicit pointee syntax the lowering reads, because the
// flat level would otherwise select the plain pointer-cast path. The pointee is
// the specifier with the member owner and the member-pointer level removed, so
// `int* C::*` keeps `int*` as its pointee.
void Parser::normalizeCastTypeIdMemberObjectPointer(TypeSpecifierNode& type_spec) {
	if (type_spec.category() == TypeCategory::MemberObjectPointer || type_spec.has_ordered_declarator() ||
		!type_spec.has_member_class() || type_spec.category() == TypeCategory::MemberFunctionPointer ||
		type_spec.runtime_pointer_depth() == 0) {
		return;
	}
	TypeSpecifierNode pointee = type_spec;
	pointee.clear_member_class_identity();
	pointee.clear_injected_class_declaration();
	pointee.remove_pointer_level();
	ASTNode pointee_node = emplace_node<TypeSpecifierNode>(std::move(pointee));
	type_spec.set_type_index(nativeTypeIndex(TypeCategory::MemberObjectPointer));
	type_spec.set_size_in_bits(64);
	type_spec.limit_pointer_depth(0);
	type_spec.set_member_object_pointee(&pointee_node.as<TypeSpecifierNode>());
}

// A cast type-id is a type-id (C++20 [expr.static.cast], [expr.cast], [dcl.decl]).
// A parenthesized abstract-declarator may itself be parenthesized, so the token
// after '(' is not required to be a ptr-operator. parse_declarator owns the
// group. [dcl.decl]/5: an abstract-declarator has no declarator-id, so a named
// group such as (f)(a) or (T)(x) stays an expression.
bool Parser::consume_cast_type_id_paren_declarator(TypeSpecifierNode& type_spec) {
	if (peek() != "("_tok) {
		return false;
	}
	SaveHandle group_start = save_token_position();
	if (tryConsumeReferenceToArrayDeclarator(type_spec, nullptr, nullptr, nullptr)) {
		discard_saved_token(group_start);
		return true;
	}
	ParseResult declarator_result = parse_declarator(type_spec, Linkage::None);
	const bool parsed_abstract_declarator = !declarator_result.is_error() && declarator_result.node().has_value() &&
		declarator_result.node()->is<DeclarationNode>() && declarator_result.node()->as<DeclarationNode>().identifier_token().value().empty();
	if (parsed_abstract_declarator) {
		discard_saved_token(group_start);
		return true;
	}
	restore_token_position(group_start);
	return false;
}

void Parser::consume_type_id_ptr_operators(TypeSpecifierNode& type_spec) {
	// [dcl.decl]: ordinary and member-pointer ptr-operators form one chain.
	consume_pointer_ref_modifiers(type_spec);
	while (tryConsumeMemberPointerDeclarator(type_spec)) {
		consume_pointer_ref_modifiers(type_spec);
	}
}

void Parser::consume_type_id_abstract_declarators(TypeSpecifierNode& type_spec) {
	consume_type_id_abstract_declarators(type_spec, nullptr);
}

void Parser::consume_type_id_abstract_declarators(
	TypeSpecifierNode& type_spec,
	std::vector<ASTNode>* array_bound_expressions) {
	// Parenthesized abstract-declarator groups route through the same
	// declarator machinery as named declarations so a type-id such as
	// int(*)[3] binds its array suffix inside the pointer exactly like the
	// named form int(*p)[3] (C++20 [dcl.name], [dcl.ptr]/1).
	if (peek() == "("_tok) {
		SaveHandle group_start = save_token_position();
		if (tryConsumeReferenceToArrayDeclarator(
			type_spec, nullptr, nullptr, array_bound_expressions)) {
			discard_saved_token(group_start);
			return;
		}
		ParseResult declarator_result = parse_declarator(
			type_spec, Linkage::None, array_bound_expressions);
		// An abstract-declarator has no declarator-id (C++20 [dcl.decl]/5), so a
		// group that parsed a name (for example the `(int_shape)` in a speculative
		// `sizeof(accepts_int(int_shape))` type-id) is not a type-id and must be
		// left to the expression interpretation.
		const bool parsed_abstract_declarator =
			!declarator_result.is_error() && declarator_result.node().has_value() &&
			declarator_result.node()->is<DeclarationNode>() &&
			declarator_result.node()->as<DeclarationNode>().identifier_token().value().empty();
		if (parsed_abstract_declarator) {
			discard_saved_token(group_start);
			return;
		}
		restore_token_position(group_start);
	}
	consume_type_id_ptr_operators(type_spec);
	if (typeSpecCanHaveArrayAbstractDeclarator(type_spec)) {
		if (ParseResult array_result = parseArrayDeclaratorSuffix(type_spec, array_bound_expressions, ArrayDeclaratorContext::Ordinary);
			array_result.is_error()) {
			throw CompileError(array_result.error_message());
		}
	}
}

void Parser::consume_type_id_parenthesized_declarator_followup(TypeSpecifierNode& type_spec) {
	if (peek() != "("_tok) {
		return;
	}
	// Structural, non-consuming lookahead for a member-pointer ptr-declarator
	// group: an optional calling convention, an optional global `::`, then one or
	// more nested-name-specifier components and `*` (`(C::*)()`,
	// `(Outer<T>::template Inner<U>::*)`, `(decltype(c)::*)`). A functional-cast
	// expression operand also starts with `(` (`sizeof(T())`), so every other
	// shape stays with the expression interpretation. This mirrors the shared
	// nested-name-specifier grammar in parseNestedNameSpecifier.
	const auto skip_template_arguments = [&](size_t& index) {
		if (peek(index) != "<"_tok) {
			return;
		}
		int angle_depth = 0;
		do {
			update_angle_depth(peek(index), angle_depth);
			++index;
		} while (angle_depth > 0 && !peek(index).is_eof());
	};
	const auto skip_balanced_parentheses = [&](size_t& index) {
		if (peek(index) != "("_tok) {
			return false;
		}
		int paren_depth = 0;
		do {
			if (peek(index) == "("_tok) {
				++paren_depth;
			} else if (peek(index) == ")"_tok) {
				--paren_depth;
			}
			++index;
		} while (paren_depth > 0 && !peek(index).is_eof());
		return paren_depth == 0;
	};
	size_t index = 1;
	while (peek_info(index).type() == Token::Type::Identifier || peek(index).is_keyword()) {
		const std::string_view value = peek_info(index).value();
		auto it = std::ranges::find(calling_convention_map, value, &CallingConventionMapping::keyword);
		if (it == std::end(calling_convention_map)) {
			break;
		}
		++index;
	}
	if (peek(index) == "::"_tok) {
		++index;
	}
	while (true) {
		if (peek(index) == "template"_tok) {
			++index;
		}
		const bool is_decltype_component = peek(index) == "decltype"_tok || (!peek(index).is_eof() && (peek_info(index).value() == "__typeof__" ||
			peek_info(index).value() == "__typeof"));
		if (is_decltype_component) {
			++index;
			if (!skip_balanced_parentheses(index)) {
				return;
			}
		} else {
			if (peek_info(index).type() != Token::Type::Identifier) {
				return;
			}
			++index;
			skip_template_arguments(index);
		}
		if (peek(index) != "::"_tok) {
			return;
		}
		++index;
		if (peek(index) == "*"_tok) {
			(void)consume_cast_type_id_paren_declarator(type_spec);
			return;
		}
	}
}

void Parser::consume_type_id_function_type_followup(TypeSpecifierNode& type_spec) {
	if (peek() == "("_tok) {
		parse_type_alias_function_type(type_spec, "");
	}
}

void Parser::consumeSubstitutedTypeIdDeclarators(TypeSpecifierNode& type_spec, const TypeSpecifierNode& pattern) {
	consume_pointer_ref_modifiers(type_spec);
	if (!pattern.has_member_class()) {
		return;
	}
	while (tryConsumeMemberPointerDeclarator(type_spec)) {
		consume_pointer_ref_modifiers(type_spec);
	}
}

void Parser::consume_conversion_operator_target_modifiers(TypeSpecifierNode& target_type) {
	consume_pointer_ref_modifiers(target_type);
}

// Parse a function type parameter list for template argument parsing.
// Expects the parser to be positioned after the opening '(' of the parameter list.
// Parses types separated by commas, handling pack expansion (...), C-style varargs,
// and pointer/reference modifiers. Stops before ')' — caller must consume it.
// Returns true if at least one type was parsed or the list is empty (valid).
bool Parser::parse_function_type_parameter_list(std::vector<FunctionType>& out_param_types, bool& out_is_variadic) {
	out_is_variadic = false;
	while (peek() != ")"_tok && !peek().is_eof()) {
		// Handle C-style varargs: just '...' (without type before it)
		if (peek() == "..."_tok) {
			advance(); // consume '...'
			out_is_variadic = true;
			break;
		}

		auto param_type_result = parse_type_specifier();
		if (!param_type_result.is_error() && param_type_result.node().has_value()) {
			TypeSpecifierNode& param_type = param_type_result.node()->as<TypeSpecifierNode>();
			ParseResult nested_function_result =
				parse_nested_function_pointer_type(param_type);
			if (nested_function_result.is_error()) {
				return false;
			}

			// [temp.variadic]/4: the pack pattern includes the parameter declarator.
			consume_pointer_ref_modifiers(param_type);
			if (consume("..."_tok)) {
				// [dcl.fct]: the comma may be omitted before a C variadic ellipsis.
				const TypeInfo* parameter_info = tryGetTypeInfo(param_type.type_index());
				if (parameter_info != nullptr && parameter_info->isTemplateParameterPack()) {
					param_type.set_pack_expansion(true);
				} else {
					out_is_variadic = true;
				}
			}
			out_param_types.push_back(makeFunctionType(param_type));
		} else {
			return false; // Parsing failed
		}

		if (peek() == ","_tok) {
			advance(); // consume ','
		} else {
			break;
		}
	}

	// Handle trailing C-style varargs: _ArgTypes... ...
	// After breaking out of the loop, we might have '...' before ')'
	if (peek() == "..."_tok) {
		advance(); // consume C-style varargs '...'
		out_is_variadic = true;
	}

	return true;
}

// Helper to parse static member functions - reduces code duplication across three call sites
bool Parser::parse_static_member_function(
	ParseResult& type_and_name_result,
	bool is_static_constexpr,
	bool is_inline_specifier,
	StringHandle struct_name_handle,
	StructDeclarationNode& struct_ref,
	StructTypeInfo* struct_info,
	AccessSpecifier current_access,
	const TemplateParamNameVector& current_template_param_names,
	bool add_to_struct_info,
	bool add_to_ast_nodes) {
	// Check if this is a function (has '(')
	if (peek() != "("_tok) {
		return false;  // Not a function, caller should handle as static data member
	}

	// This is a static member function
	if (!type_and_name_result.node().has_value() || !type_and_name_result.node()->is<DeclarationNode>()) {
		// Set error in result
		type_and_name_result = ParseResult::error("Expected declaration node for static member function", peek_info());
		return true;	 // We handled it (even though it's an error)
	}

	DeclarationNode& decl_node = type_and_name_result.node()->as<DeclarationNode>();

	// Parse function declaration with parameters
	FlashCpp::StorageSpecifiers storage_specs;
	storage_specs.storage_class = StorageClass::Static;
	auto func_result = parse_function_declaration_with_storage_specs(
		decl_node,
		CallingConvention::Default,
		true,
		storage_specs);
	if (func_result.is_error()) {
		type_and_name_result = func_result;
		return true;
	}

	if (!func_result.node().has_value()) {
		type_and_name_result = ParseResult::error("Failed to create function declaration node", peek_info());
		return true;
	}

	FunctionDeclarationNode& func_decl = func_result.node()->as<FunctionDeclarationNode>();

	// Create a new FunctionDeclarationNode with member function info
	auto [member_func_node, member_func_ref] =
		emplace_node_ref<FunctionDeclarationNode>(decl_node, struct_name_handle);

	// Copy parameters from the parsed function
	for (const auto& param : func_decl.parameter_nodes()) {
		member_func_ref.add_parameter_node(param);
	}

	// Mark as constexpr
	member_func_ref.set_is_constexpr(is_static_constexpr);
	if (is_inline_specifier) {
		member_func_ref.set_is_inline(true);
	}

	// Mark as static member function (no implicit 'this' parameter)
	member_func_ref.set_is_static(true);

	// Parse trailing cv/ref/noexcept specifiers after the parameter list and
	// record the exception specification; the previous skip dropped it.
	FlashCpp::MemberQualifiers member_quals;
	FlashCpp::FunctionSpecifiers func_specs;
	auto trailing_qualifier_result = parse_function_type_qualifiers(member_quals, func_specs, member_func_ref.parameter_nodes());
	if (trailing_qualifier_result.is_error()) {
		type_and_name_result = trailing_qualifier_result;
		return true;
	}
	applyParsedNoexcept(member_func_ref, func_specs);

	// Check for trailing requires clause: static int func(int x) requires constraint { ... }
	// This is common in C++20 code, e.g., requires requires { expr; }
	if (peek() == "requires"_tok) {
		Token requires_token = peek_info(); // Preserve source location
		advance(); // consume 'requires'

		// Enter a temporary scope and add function parameters so they're visible in the requires clause
		// Example: static pointer pointer_to(element_type& __r) requires requires { __r; }
		gSymbolTable.enter_scope(ScopeType::Function);
		for (const auto& param : member_func_ref.parameter_nodes()) {
			if (param.is<DeclarationNode>()) {
				const auto& param_decl = param.as<DeclarationNode>();
				gSymbolTable.insert(param_decl.identifier_token().value(), param);
			}
		}

		// Parse the constraint expression (can be a requires expression: requires { ... })
		auto constraint_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);

		// Exit the temporary scope
		gSymbolTable.exit_scope();

		if (constraint_result.is_error()) {
			type_and_name_result = constraint_result;
			return true;
		}

		// Store the parsed requires clause - it will be evaluated at compile time
		// during template instantiation via the evaluateConstraint() infrastructure.
		last_parsed_requires_clause_ = emplace_node<RequiresClauseNode>(
			*constraint_result.node(),
			requires_token);
		FLASH_LOG(Parser, Debug, "Parsed trailing requires clause for static member function (compile-time evaluation)");
	}

	// Parse trailing return type if present (-> type)
	auto trailing_return_result = parse_member_trailing_return_type(member_func_ref);
	if (trailing_return_result.is_error()) {
		type_and_name_result = trailing_return_result;
		return true;
	}

	// Parse function body if present
	if (peek() == "{"_tok) {
		// In-class static member function definition is implicitly inline.
		member_func_ref.set_is_inline(true);
		// DELAYED PARSING: Save the current position (start of '{')
		SaveHandle body_start = save_token_position();

		// Look up the struct type
		auto type_it = getTypesByNameMap().find(struct_name_handle);
		TypeIndex struct_type_idx{};
		if (type_it != getTypesByNameMap().end()) {
			struct_type_idx = type_it->second->type_index_;
		}

		// Skip over the function body by counting braces
		skip_balanced_braces();

		// Record this for delayed parsing
		delayed_function_bodies_.push_back({&member_func_ref,
											body_start,
											{},		// initializer_list_start (not used)
											struct_name_handle,
											struct_type_idx,
											&struct_ref,
											false,	   // has_initializer_list
											false,	   // is_constructor
											false,	   // is_destructor
											nullptr,	 // ctor_node
											nullptr,	 // dtor_node
											current_template_param_names});
	} else if (peek() == "="_tok) {
		// Handle = delete or = default
		advance(); // consume '='
		if (peek() == "delete"_tok) {
			advance(); // consume 'delete'
			if (!consume(";"_tok)) {
				type_and_name_result = ParseResult::error("Expected ';' after '= delete'", peek_info());
				return true;
			}
			// Deleted static member functions are not callable - skip registration
			return true;
		} else if (peek() == "default"_tok) {
			advance(); // consume 'default'
			member_func_ref.set_is_implicit(true);
			member_func_ref.set_is_inline(true);
			if (!consume(";"_tok)) {
				type_and_name_result = ParseResult::error("Expected ';' after '= default'", peek_info());
				return true;
			}
		} else {
			type_and_name_result = ParseResult::error("Expected 'delete' or 'default' after '='", peek_info());
			return true;
		}
	} else if (!consume(";"_tok)) {
		type_and_name_result = ParseResult::error("Expected '{' or ';' after static member function declaration", peek_info());
		return true;
	}

	// Add static member function to struct
	FLASH_LOG(Templates, Trace, "Adding static member function '", decl_node.identifier_token().value(), "' to struct '", StringTable::getStringView(struct_name_handle), "'");
	struct_ref.add_member_function(member_func_node, current_access,
								   false, false, false, false,
								   member_quals.cv_qualifier);
	FLASH_LOG(Templates, Trace, "Struct '", StringTable::getStringView(struct_name_handle), "' now has ", struct_ref.member_functions().size(), " member functions after adding static member");

	// Also register in StructTypeInfo (unless deferred to the struct finalization loop)
	if (add_to_struct_info) {
		journalLegacyStructTypeInfoMemberFunctionsMutation(*struct_info);
		auto& registered = struct_info->member_functions.emplace_back(
			decl_node.identifier_token().handle(),
			member_func_node,
			current_access,
			false,  // is_constructor
			false	  // is_destructor
		);
		registered.cv_qualifier = member_quals.cv_qualifier;
		// Extract noexcept from the underlying function declaration node
		registered.is_noexcept = member_func_node.as<FunctionDeclarationNode>().is_noexcept();
	}

	if (add_to_ast_nodes) {
		appendUserNode(member_func_node);
	}

	return true;	 // Successfully handled as a function
}

// Helper to parse entire static member block (data or function) - reduces code duplication
ParseResult Parser::parse_static_member_block(
	StringHandle struct_name_handle,
	StructDeclarationNode& struct_ref,
	StructTypeInfo* struct_info,
	AccessSpecifier current_access,
	const TemplateParamNameVector& current_template_param_names,
	bool use_struct_type_info,
	bool add_functions_to_ast_nodes) {
	// consume "static" already done by caller

	// Handle optional const and constexpr
	CVQualifier cv_qual = CVQualifier::None;
	bool is_static_constexpr = false;
	bool is_static_inline = false;
	while (peek().is_keyword()) {
		std::string_view kw = peek_info().value();
		if (kw == "const") {
			cv_qual |= CVQualifier::Const;
			advance();
		} else if (kw == "constexpr") {
			is_static_constexpr = true;
			cv_qual |= CVQualifier::Const; // constexpr implies const
			advance();
		} else if (kw == "inline") {
			is_static_inline = true;
			advance(); // consume 'inline'
		} else {
			break;
		}
	}

	// Parse type and name
	auto type_and_name = parse_type_and_name(CVQualifier::None);
	if (type_and_name.is_error()) {
		return type_and_name;
	}

	// Check if this is a static member function (has '(')
	if (parse_static_member_function(
			type_and_name,
			is_static_constexpr,
			is_static_inline,
			struct_name_handle,
			struct_ref,
			struct_info,
			current_access,
			current_template_param_names,
			/*add_to_struct_info=*/true,
			/*add_to_ast_nodes=*/add_functions_to_ast_nodes)) {
		// Function was handled (or error occurred)
		if (type_and_name.is_error()) {
			return type_and_name;
		}
		return ParseResult::success();  // Signal caller to continue
	}

	// If not a function, handle as static data member
	if (!type_and_name.node().has_value()) {
		return ParseResult::error("Expected static member declaration", peek_info());
	}
	DeclarationNode& decl = type_and_name.node()->as<DeclarationNode>();
	TypeSpecifierNode& type_spec = decl.type_specifier_node();

	// Optional initializer
	std::optional<ASTNode> init_expr_opt;
	std::optional<SaveHandle> initializer_position;
	if (peek() == "="_tok) {
		initializer_position = save_token_position();
		// Push struct context so static member references can be resolved
		// This enables expressions like `!is_signed` to find `is_signed` as a static member
		TypeIndex struct_type_index{};
		auto type_it = getTypesByNameMap().find(struct_name_handle);
		if (type_it != getTypesByNameMap().end()) {
			struct_type_index = type_it->second->type_index_;
		}

		// Push context (reusing MemberFunctionContext for static member lookup)
		// Pass struct_info directly since TypeInfo::struct_info_ hasn't been populated yet
		member_function_context_stack_.push_back({struct_name_handle, struct_type_index, &struct_ref, struct_info});

		// Parse initializer while preserving brace-init lists for aggregate/static object members.
		auto init_result = parse_copy_initialization(decl, type_spec);

		// Pop context after parsing
		member_function_context_stack_.pop_back();

		if (init_result.is_error()) {
			return init_result;
		}
		if (!init_result.node().has_value()) {
			return ParseResult::error("Failed to parse initializer expression", current_token_);
		}
		init_expr_opt = *init_result.node();
	} else if (peek() == "{"_tok) {
		// Brace initialization: static constexpr int x{42};
		initializer_position = save_token_position();

		TypeIndex struct_type_index{};
		auto type_it = getTypesByNameMap().find(struct_name_handle);
		if (type_it != getTypesByNameMap().end()) {
			struct_type_index = type_it->second->type_index_;
		}
		member_function_context_stack_.push_back({struct_name_handle, struct_type_index, &struct_ref, struct_info});
		ParseResult init_result = parse_brace_initializer(type_spec);
		member_function_context_stack_.pop_back();
		if (init_result.is_error()) {
			return init_result;
		}
		init_expr_opt = init_result.node();
	}

	// Consume semicolon
	if (!consume(";"_tok)) {
		return ParseResult::error("Expected ';' after static member declaration", peek_info());
	}

	// Register static member in struct info
	// Calculate size and alignment for the static member (handles pointers/references correctly)
	auto [member_size, member_alignment] = calculateMemberSizeAndAlignment(type_spec);
	ReferenceQualifier ref_qual = type_spec.reference_qualifier();
	int ptr_depth = static_cast<int>(type_spec.runtime_pointer_depth());
	bool is_array = decl.is_array() || type_spec.is_array();
	std::vector<size_t> array_dimensions;
	if (decl.is_array()) {
		auto [resolved_member_size, resolved_member_alignment] =
			calculateResolvedMemberSizeAndAlignment(type_spec, type_spec.type_index());
		member_size = resolved_member_size;
		member_alignment = resolved_member_alignment;
		for (const auto& dim_expr : decl.array_dimensions()) {
			ConstExpr::EvaluationContext ctx(gSymbolTable, *this);
			auto eval_result = ConstExpr::Evaluator::evaluate(dim_expr, ctx);
			if (eval_result.success() && eval_result.as_int() > 0) {
				size_t dim_size = static_cast<size_t>(eval_result.as_int());
				array_dimensions.push_back(dim_size);
				member_size *= dim_size;
			}
		}
	} else if (type_spec.is_array()) {
		auto [resolved_member_size, resolved_member_alignment] =
			calculateResolvedMemberSizeAndAlignment(type_spec, type_spec.type_index());
		member_size = resolved_member_size;
		member_alignment = resolved_member_alignment;
		for (size_t dim_size : type_spec.array_dimensions()) {
			if (dim_size == 0) {
				continue;
			}
			array_dimensions.push_back(dim_size);
			member_size *= dim_size;
		}
	}

	// Register the static member
	StringHandle static_member_name_handle = decl.identifier_token().handle();
	StructTypeInfo* published_struct_info = use_struct_type_info
		? nullptr
		: struct_info;

	// Determine the access specifier to use
	AccessSpecifier access = current_access;
	if (use_struct_type_info) {
		// For template specializations that use struct_type_info.getStructInfo()
		// We need to get it from the global map
		auto type_it = getTypesByNameMap().find(struct_name_handle);
		if (type_it != getTypesByNameMap().end() && type_it->second->getStructInfo()) {
			published_struct_info = type_it->second->getStructInfo();
			published_struct_info->addStaticMember(
				static_member_name_handle,
				type_spec.type_index(),
				member_size,
				member_alignment,
				AccessSpecifier::Public, // Full specializations use Public
				init_expr_opt,
				cv_qual,
				ref_qual,
				ptr_depth,
				is_array,
				array_dimensions,
				/* declaration */ *type_and_name.node(),
				initializer_position,
				is_static_constexpr);
		}
	} else {
		// Normal case - use provided struct_info directly
		struct_info->addStaticMember(
			static_member_name_handle,
			type_spec.type_index(),
			member_size,
			member_alignment,
			access,
			init_expr_opt,
			cv_qual,
			ref_qual,
			ptr_depth,
			is_array,
			array_dimensions,
			/* declaration */ *type_and_name.node(),
			initializer_position,
			is_static_constexpr);
	}
	if (published_struct_info != nullptr) {
		StructStaticMember& published_member =
			published_struct_info->static_members.back();
		const std::optional<TypeSpecifierNode> ordered_static_type = orderedTypeFromStaticMemberDeclaration(published_member);
		TypeSpecifierNode canonical_static_type = ordered_static_type.value_or(type_spec);
		// A directly written array declarator keeps its extents on the
		// declaration, not on the element type specifier. Apply them before
		// publishing canonical identity so an explicit specialization's
		// `static int values[2]` member publishes `int[2]`, matching an
		// out-of-line `int S<int>::values[2]` definition instead of looking
		// like a scalar-vs-array conflict.
		if (decl.is_array_object() && !canonical_static_type.is_array_object()) {
			applyDeclarationArrayBoundsToTypeSpec(decl, canonical_static_type, *this);
		}
		const std::optional<TypeId> imported_type = tryImportCanonicalStaticMemberType(canonical_static_type);
		if (canonical_static_type.has_ordered_declarator() &&
			!isDependentTemplateContext() &&
			!imported_type.has_value()) {
			return error(
				DiagnosticId::UnsupportedStaticMemberType,
				decl.identifier_token(),
				describeUnsupportedStaticMemberType(
					canonical_static_type,
					decl.identifier_token().value()));
		}
		if (imported_type.has_value()) {
			published_member.canonical_type_id = *imported_type;
		}
	}

	return ParseResult::success();  // Signal caller to continue
}

Linkage Parser::parse_declspec_attributes() {
	AttributeInfo info;
	tryParseDeclspecSpecifiers(info);
	return info.linkage;
}

bool Parser::tryParseDeclspecSpecifiers(AttributeInfo& info) {
	bool consumed_declspec = false;
	// Microsoft extends decl-specifier-seq with __declspec. Keep this separate
	// from C++ attribute-specifier-seq because their appertainment rules differ.
	while (peek() == "__declspec"_tok) {
		consumed_declspec = true;
		advance(); // consume "__declspec"

		if (!consume("("_tok)) {
			return true; // Invalid __declspec, but the specifier was consumed
		}

		// Parse the declspec specifier(s)
		while (!peek().is_eof() && peek() != ")"_tok) {
			if (peek().is_identifier() || peek().is_keyword()) {
				std::string_view spec = peek_info().value();
				if (spec == "dllimport") {
					info.linkage = Linkage::DllImport;
				} else if (spec == "dllexport") {
					info.linkage = Linkage::DllExport;
				} else if (spec == "selectany") {
					info.is_selectany = true;
				}
				// else: ignore other declspec attributes like align, deprecated, allocator, restrict, etc.
				advance();
			} else if (peek() == "("_tok) {
				// Skip nested parens like __declspec(align(16)) or __declspec(deprecated("..."))
				int paren_depth = 1;
				advance();
				while (!peek().is_eof() && paren_depth > 0) {
					if (peek() == "("_tok) {
						paren_depth++;
					} else if (peek() == ")"_tok) {
						paren_depth--;
					}
					advance();
				}
			} else {
				advance(); // Skip other tokens
			}
		}

		if (!consume(")"_tok)) {
			return true; // Missing closing paren after a consumed specifier
		}
	}
	return consumed_declspec;
}

// Parse calling convention keywords and return the calling convention
CallingConvention Parser::parse_calling_convention(CallingConvention calling_conv) {
	while (!peek().is_eof() &&
		   (peek().is_keyword() || peek().is_identifier())) {
		std::string_view token_val = peek_info().value();

		// Look up calling convention in the mapping table using ranges
		auto it = std::ranges::find(calling_convention_map, token_val, &CallingConventionMapping::keyword);
		if (it != std::end(calling_convention_map)) {
			calling_conv = it->convention;
			advance();
		} else {
			break;
		}
	}

	return calling_conv;
}

// Parse all types of attributes (both C++ standard and Microsoft-specific)
Parser::AttributeInfo Parser::parse_attributes() {
	AttributeInfo info;

	info.is_noreturn = skip_cpp_attributes_with_info().has_noreturn;
	tryParseDeclspecSpecifiers(info);
	info.calling_convention = parse_calling_convention(info.calling_convention);

	// Handle potential interleaved attributes (e.g., __declspec(...) [[nodiscard]] __declspec(...)).
	// A lone '[' starts an array declarator, not an attribute; recursing on it would
	// never consume a token and overflow the native stack on a declarator suffix.
	if (!peek().is_eof() && ((peek() == "["_tok && peek_info(1).value() == "[") || peek() == "__declspec"_tok || peek_info().value() == "__attribute__")) {
		// Recurse to handle more attributes (prefer more specific linkage)
		AttributeInfo more_info = parse_attributes();
		if (more_info.linkage != Linkage::None) {
			info.linkage = more_info.linkage;
		}
		if (more_info.calling_convention != CallingConvention::Default) {
			info.calling_convention = more_info.calling_convention;
		}
		if (more_info.is_selectany) {
			info.is_selectany = true;
		}
		info.is_noreturn = info.is_noreturn || more_info.is_noreturn;
	}

	return info;
}

std::optional<size_t> Parser::parse_alignas_specifier() {
	// Parse: alignas(constant-expression) or alignas(type-id)
	// C++11 standard allows both forms:
	// 1. alignas(16) - constant expression
	// 2. alignas(double) - type-id
	// 3. alignas(Point) - user-defined type

	// Check if next token is alignas keyword
	if (peek() != "alignas"_tok) {
		return std::nullopt;
	}

	// Save position in case parsing fails
	SaveHandle saved_pos = save_token_position();

	advance(); // consume "alignas"

	if (!consume("("_tok)) {
		restore_token_position(saved_pos);
		return std::nullopt;
	}

	size_t alignment = 0;
	auto token = peek_info();

	// Try to parse as integer literal first (most common case)
	if (token.type() == Token::Type::Literal) {
		// Parse the numeric literal
		std::string_view value_str = token.value();

		// Try to parse as integer
		auto result = std::from_chars(value_str.data(), value_str.data() + value_str.size(), alignment);
		if (result.ec == std::errc()) {
			advance(); // consume the literal

			if (!consume(")"_tok)) {
				restore_token_position(saved_pos);
				return std::nullopt;
			}

			// Validate alignment (must be power of 2)
			if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
				restore_token_position(saved_pos);
				return std::nullopt;
			}

			// Success - discard saved position
			discard_saved_token(saved_pos);
			return alignment;
		}
	}

	// Try to parse as type-id (e.g., alignas(Point) or alignas(double))
	if ((token.type() == Token::Type::Keyword || token.type() == Token::Type::Identifier)) {
		// Save position before type specifier attempt to allow fallback to expression
		SaveHandle pre_type_pos = save_token_position();
		// Try to parse a full type specifier to handle all type variations
		ParseResult type_result = parse_type_specifier();

		if (!type_result.is_error() && type_result.node().has_value()) {
			// Successfully parsed a type specifier - check if followed by ')'
			if (consume(")"_tok)) {
				const TypeSpecifierNode& type_spec = type_result.node()->as<TypeSpecifierNode>();
				TypeCategory parsed_type = type_spec.category();

				// Use existing get_type_alignment function for consistency
				int type_size_bits = get_type_size_bits(parsed_type);
				size_t type_size_bytes = type_size_bits / 8;

				// For struct types, look up alignment from struct info
				if (is_struct_type(parsed_type)) {
					TypeIndex type_index = type_spec.type_index();
					if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
						if (type_info->isStruct()) {
							const StructTypeInfo* struct_info = type_info->getStructInfo();
							if (struct_info) {
								alignment = struct_info->alignment;
								discard_saved_token(pre_type_pos);
								discard_saved_token(saved_pos);
								return alignment;
							}
						}
					}
				}

				// For other types, use the standard alignment function
				alignment = get_type_alignment(parsed_type, type_size_bytes);
				discard_saved_token(pre_type_pos);
				discard_saved_token(saved_pos);
				return alignment;
			}
			// Type parsed but ')' not found - fall through to expression parsing
		}
		// Type parsing failed or ')' not found - restore and try expression
		restore_token_position(pre_type_pos);
	}

	// Try to parse as a constant expression (e.g., alignas(__alignof__(_Tp2::_M_t)))
	// This handles cases where the argument is a complex expression like alignof, sizeof, etc.
	{
		// Restore to just after the '(' for a fresh parse attempt
		restore_token_position(saved_pos);
		saved_pos = save_token_position();
		advance(); // consume "alignas"
		consume("("_tok);

		ParseResult expr_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
		if (!expr_result.is_error() && expr_result.node().has_value()) {
			if (consume(")"_tok)) {
				// Try to evaluate the expression as a constant
				auto eval_result = tryEvaluateConstantExpression(*expr_result.node(), ConstantEvaluationMode::Speculative);
				if (eval_result.has_value()) {
					alignment = static_cast<size_t>(eval_result->value);
					if (alignment > 0 && (alignment & (alignment - 1)) == 0) {
						discard_saved_token(saved_pos);
						return alignment;
					}
				}
				// Expression parsed but couldn't evaluate (template-dependent) - use default alignment
				// In template contexts, actual alignment will be resolved at instantiation time
				discard_saved_token(saved_pos);
				return 8; // Default to 8-byte alignment
			}
		}
	}

	// Failed to parse - restore position
	restore_token_position(saved_pos);
	return std::nullopt;
}
