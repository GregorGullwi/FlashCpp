#include "Parser.h"
#include "ConstExprEvaluator.h"
#include "ExpressionSubstitutor.h"
#include "NameMangling.h"
#include "OverloadResolution.h"
#include "ParserTemplateClassShared.h"
#include "TemplateConstraintSubsumption.h"
#include "TypeTraitEvaluator.h"
#include <limits>

namespace {
std::string_view unqualifiedTypeComponent(std::string_view type_name) {
	size_t scope_pos = type_name.rfind("::");
	return scope_pos == std::string_view::npos ? type_name : type_name.substr(scope_pos + 2);
}

std::optional<StringHandle> getTemplateLookupOwnerName(std::string_view struct_name) {
	const StringHandle struct_name_handle =
		StringTable::getOrInternStringHandle(struct_name);
	if (auto pattern_name =
			gTemplateRegistry.get_instantiation_pattern(struct_name_handle);
		pattern_name.has_value()) {
		return *pattern_name;
	}

	auto type_it = getTypesByNameMap().find(struct_name_handle);
	if (type_it == getTypesByNameMap().end()) {
		return std::nullopt;
	}

	const TypeInfo* type_info = type_it->second;
	if (!type_info->getStructInfo()) {
		if (type_info->isTemplateInstantiation()) {
			return type_info->baseTemplateName();
		}
		return std::nullopt;
	}

	StringBuilder owner_name_builder;
	bool has_owner_component = false;
	auto append_lookup_owner = [&](const auto& self, const StructTypeInfo* current_struct) -> void {
		if (current_struct == nullptr) {
			return;
		}

		if (const StructTypeInfo* enclosing = current_struct->getEnclosingClass()) {
			self(self, enclosing);
			if (has_owner_component) {
				owner_name_builder.append("::"sv);
			}
			owner_name_builder.append(unqualifiedTypeComponent(StringTable::getStringView(current_struct->getName())));
			has_owner_component = true;
			return;
		}

		std::string_view current_name = StringTable::getStringView(current_struct->getName());
		auto current_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(current_name));
		if (current_type_it != getTypesByNameMap().end() && current_type_it->second->isTemplateInstantiation()) {
			owner_name_builder.append(StringTable::getStringView(current_type_it->second->baseTemplateName()));
		} else {
			owner_name_builder.append(current_name);
		}
		has_owner_component = true;
	};

	append_lookup_owner(append_lookup_owner, type_info->getStructInfo());
	if (!has_owner_component) {
		return std::nullopt;
	}
	return StringTable::getOrInternStringHandle(owner_name_builder.commit());
}

StringHandle getMemberTemplateOwnerName(StringHandle qualified_lookup_name, const ASTNode* template_node) {
	if (qualified_lookup_name.isValid()) {
		std::string_view qualified_name = qualified_lookup_name.view();
		if (size_t scope_pos = qualified_name.rfind("::");
			scope_pos != std::string_view::npos) {
			return StringTable::getOrInternStringHandle(
				qualified_name.substr(0, scope_pos));
		}
	}

	if (template_node != nullptr &&
		template_node->is<TemplateFunctionDeclarationNode>()) {
		return StringTable::getOrInternStringHandle(
			template_node
				->as<TemplateFunctionDeclarationNode>()
				.function_decl_node()
				.parent_struct_name());
	}

	return {};
}

void rebindConcreteMemberTemplateLookupResult(
	TemplateNameLookupResult& lookup_result,
	StringHandle concrete_owner_name,
	StringHandle member_name) {
	if (!concrete_owner_name.isValid() || !member_name.isValid()) {
		return;
	}

	StringHandle concrete_lookup_name = StringTable::getOrInternStringHandle(
		StringBuilder()
			.append(StringTable::getStringView(concrete_owner_name))
			.append("::")
			.append(StringTable::getStringView(member_name))
			.commit());
	lookup_result.resolved_name = concrete_lookup_name;
	for (auto& candidate : lookup_result.candidates) {
		if (candidate.identity.kind != TemplateDeclarationKind::FunctionTemplate) {
			continue;
		}
		candidate.identity.lookup_name = concrete_lookup_name;
		candidate.lookup_owner_name = concrete_owner_name;
		candidate.declaring_owner_name = concrete_owner_name;
	}
}

void propagateSubstitutedFunctionSignature(
	TypeSpecifierNode& target,
	const TypeSpecifierNode& original,
	const TemplateTypeArg* resolved_arg) {
	if (original.has_function_signature()) {
		target.set_function_signature(original.function_signature());
	} else if (resolved_arg && resolved_arg->hasFunctionSignature()) {
		target.set_function_signature(resolved_arg->functionSignature());
	}
}

void applyResolvedSubstitutedTypeMetadata(
	TypeSpecifierNode& target,
	const TemplateTypeArg* resolved_arg,
	TypeIndex source_type_index) {
	if (resolved_arg) {
		// The resolved argument is the type bound to the template parameter that
		// is the base of this specifier (for example `Type` in `Type*`). Its
		// base cv-qualifiers must survive substitution; otherwise `Type*` with
		// `Type = const int` collapses to `int*`.
		if (resolved_arg->cv_qualifier != CVQualifier::None) {
			target.add_cv_qualifier(resolved_arg->cv_qualifier);
		}
		for (size_t i = 0; i < resolved_arg->pointer_depth; ++i) {
			CVQualifier cv = i < resolved_arg->pointer_cv_qualifiers.size()
								 ? resolved_arg->pointer_cv_qualifiers[i]
								 : CVQualifier::None;
			target.add_pointer_level(cv);
		}
		if (target.reference_qualifier() == ReferenceQualifier::None &&
			resolved_arg->ref_qualifier != ReferenceQualifier::None) {
			target.set_reference_qualifier(resolved_arg->ref_qualifier);
		}
		if (resolved_arg->member_class_name.isValid()) {
			target.set_member_class_name(resolved_arg->member_class_name);
			tryBindPublishedMemberClassEntity(target);
		}
		if (!target.has_ordered_declarator() && !resolved_arg->ordered_declarator.empty()) {
			target.set_ordered_declarator(resolved_arg->ordered_declarator);
		}
	}

	if (source_type_index.is_valid()) {
		const ResolvedAliasTypeInfo alias_info = resolveAliasTypeInfo(source_type_index);
		if (alias_info.type_index.is_valid() && alias_info.type_index != source_type_index) {
			target.set_type_index(alias_info.type_index.withCategory(alias_info.typeEnum()));
		}
		target.add_pointer_levels(static_cast<int>(alias_info.pointer_depth));
		if (target.reference_qualifier() == ReferenceQualifier::None &&
			alias_info.reference_qualifier != ReferenceQualifier::None) {
			target.set_reference_qualifier(alias_info.reference_qualifier);
		}
		if (!target.has_function_signature() && alias_info.function_signature.has_value()) {
			target.set_function_signature(*alias_info.function_signature);
		}
	}

	const int resolved_size_bits = getTypeSpecSizeBits(target);
	if (resolved_size_bits > 0) {
		target.set_size_in_bits(resolved_size_bits);
	}
}

enum class MemberTemplateTypeUse : uint8_t { Return, Parameter };

ASTNode rebuildResolvedSubstitutedTypeSpec(const TypeSpecifierNode& original_type_spec, TypeIndex resolved_type_index,
	const TemplateTypeArg* resolved_arg, MemberTemplateTypeUse use) {
	ASTNode substituted_type = ASTNode::emplace_node<TypeSpecifierNode>(
		resolved_type_index.category(),
		original_type_spec.qualifier(),
		get_type_size_bits(resolved_type_index.category()),
		original_type_spec.token(),
		original_type_spec.cv_qualifier());

	auto& substituted_type_spec = substituted_type.as<TypeSpecifierNode>();
	substituted_type_spec.set_type_index(resolved_type_index);
	// Parameter array bounds are published from the declaration after substitution.
	if (use == MemberTemplateTypeUse::Return && (original_type_spec.is_array() || original_type_spec.has_pointee_array_declarator() ||
		original_type_spec.has_unsized_outer_array_dimension() || original_type_spec.has_ordered_declarator())) {
		applyOuterDeclaratorShapeForSubstitution(substituted_type_spec, original_type_spec);
	} else {
		for (const auto& ptr_level : original_type_spec.pointer_levels()) {
			substituted_type_spec.add_pointer_level(ptr_level.cv_qualifier);
		}
		substituted_type_spec.set_reference_qualifier(original_type_spec.reference_qualifier());
	}
	propagateSubstitutedFunctionSignature(
		substituted_type_spec,
		original_type_spec,
		resolved_arg);
	applyResolvedSubstitutedTypeMetadata(
		substituted_type_spec,
		resolved_arg,
		resolved_type_index);
	return substituted_type;
}

std::optional<ASTNode> trySubstituteArrayAliasReturn(const TypeSpecifierNode& pattern, TemplateDeclId declaration,
	std::span<const TemplateTypeArg> arguments) {
	if (!declaration) {
		return std::nullopt;
	}
	CanonicalTypeTable& types = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction transaction(types);
	const auto imported_pattern = tryImportSupportedCanonical(types, pattern);
	if (!imported_pattern.has_value()) {
		return std::nullopt;
	}
	std::vector<TypeId> argument_types;
	argument_types.reserve(arguments.size());
	for (const TemplateTypeArg& argument : arguments) {
		const auto type = tryImportCanonicalTemplateTypeArgument(types, argument);
		if (!type.has_value()) {
			return std::nullopt;
		}
		argument_types.push_back(*type);
	}
	const TypeId substituted = types.substitute(*imported_pattern, declaration, argument_types);
	const CanonicalDeclaratorExport exported = exportCanonicalDeclarator(types, substituted);
	if (exported.status != CanonicalTypeImportStatus::Supported ||
		!std::ranges::any_of(exported.components, [](const DeclaratorComponent& component) {
			return component.kind == DeclaratorComponentKind::Array || component.kind == DeclaratorComponentKind::UnknownBoundArray;
		})) {
		return std::nullopt;
	}
	const CanonicalTypeKind base_kind = types.node(types.withoutTopLevelQualifiers(exported.base)).kind;
	if (base_kind != CanonicalTypeKind::Builtin && base_kind != CanonicalTypeKind::Record && base_kind != CanonicalTypeKind::Enum) {
		return std::nullopt;
	}
	TypeSpecifierNode result;
	applyCanonicalDeclaratorBase(result, types, exported.base);
	result.set_ordered_declarator(exported.components);
	result.set_size_in_bits(getTypeSpecSizeBits(result));
	transaction.commit();
	return ASTNode::emplace_node<TypeSpecifierNode>(std::move(result));
}

void appendMemberTemplateResolutionOuterBindings(
	const OuterTemplateBinding* outer_binding,
	TemplateParameterVector& resolution_params,
	TemplateArgumentVector& resolution_args) {
	if (outer_binding == nullptr) {
		return;
	}
	if (!outer_binding->params.empty()) {
		const size_t pair_count =
			std::min(outer_binding->params.size(), outer_binding->param_args.size());
		for (size_t i = 0; i < pair_count; ++i) {
			const TemplateParameterNode* outer_param =
				tryGetTemplateParameterNode(outer_binding->params[i]);
			if (outer_param == nullptr) {
				continue;
			}
			resolution_params.push_back(*outer_param);
			resolution_args.push_back(outer_binding->param_args[i]);
		}
		return;
	}
	const size_t pair_count =
		std::min(outer_binding->param_names.size(), outer_binding->param_args.size());
	for (size_t i = 0; i < pair_count; ++i) {
		Token param_token(
			Token::Type::Identifier,
			StringTable::getStringView(outer_binding->param_names[i]),
			0,
			0,
			0);
		resolution_params.push_back(
			TemplateParameterNode(outer_binding->param_names[i], param_token));
		resolution_args.push_back(outer_binding->param_args[i]);
	}
}

// Ranks function templates whose parameter shapes tied in overload resolution.
// A constrained template outranks an unconstrained one; two constraints are
// ordered by subsumption. Incomparable constraints are diagnosed as ambiguous.
std::optional<size_t> rankConstrainedTemplateDeclarations(std::span<const TemplateFunctionDeclarationNode* const> declarations, bool& ambiguous) {
	ambiguous = false;
	const auto is_constrained = [](const TemplateFunctionDeclarationNode& declaration) {
		return declaration.has_requires_clause() || std::ranges::any_of(declaration.template_parameters(), [](const TemplateParameterNode& parameter) {
				return parameter.has_concept_constraint();
			});
	};
	CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
	for (size_t first = 0; first < declarations.size(); ++first) {
		for (size_t second = first + 1; second < declarations.size(); ++second) {
			const TemplateFunctionDeclarationNode& lhs = *declarations[first];
			const TemplateFunctionDeclarationNode& rhs = *declarations[second];
			const CanonicalTemplatePartialOrdering ordering = compareMemberFunctionTemplatePartialOrdering(lhs, rhs);
			if (ordering == CanonicalTemplatePartialOrdering::FirstMoreSpecialized) {
				return first;
			}
			if (ordering == CanonicalTemplatePartialOrdering::SecondMoreSpecialized) {
				return second;
			}
			// Neither an incomparable nor an undecidable ordering is a basis for
			// choosing a body. Only a determinate specialization may pick one, so
			// stay conservative and report ambiguity for both outcomes.
			if (ordering == CanonicalTemplatePartialOrdering::Neither ||
				ordering == CanonicalTemplatePartialOrdering::Unsupported) {
				ambiguous = true;
				return std::nullopt;
			}
			const bool lhs_constrained = is_constrained(lhs);
			const bool rhs_constrained = is_constrained(rhs);
			if (lhs_constrained != rhs_constrained) {
				return lhs_constrained ? first : second;
			}
			if (!lhs_constrained) {
				continue;
			}
			const FlashCpp::detail::ConstraintSubsumptionOrdering subsumption = FlashCpp::detail::compareMemberTemplateConstraints(canonical_types, lhs, rhs);
			if (subsumption == FlashCpp::detail::ConstraintSubsumptionOrdering::FirstSubsumesSecond) {
				return first;
			}
			if (subsumption == FlashCpp::detail::ConstraintSubsumptionOrdering::SecondSubsumesFirst) {
				return second;
			}
			// An undecidable subsumption result is not a determinate reason to
			// prefer either declaration. Keep the conservative ambiguity instead
			// of letting the caller fall through to its first candidate.
			ambiguous = true;
			return std::nullopt;
		}
	}
	return std::nullopt;
}

}

// A member template's associated constraints see both the inner deduced
// bindings and the enclosing class template's bindings. An Unknown outcome is
// not proof of satisfaction; a caller keeps such a candidate only when the
// arguments are structurally dependent and the call must stay deferred.
ConstraintSatisfaction Parser::memberFunctionTemplateConstraintState(const TemplateFunctionDeclarationNode& declaration,
	const OuterTemplateBinding* outer_binding, const TemplateArgumentVector& arguments) {
	if (anyTemplateArgIsStructurallyDependent(arguments)) {
		return ConstraintSatisfaction::Unknown;
	}
	TemplateParameterVector parameters;
	TemplateArgumentVector combined_arguments;
	appendMemberTemplateResolutionOuterBindings(outer_binding, parameters, combined_arguments);
	for (const auto& parameter : declaration.template_parameters()) {
		parameters.push_back(parameter);
	}
	for (const auto& argument : arguments) {
		combined_arguments.push_back(argument);
		// A constraint's requires-expression can name members of an argument's
		// class. Materialize that class before the constraint is evaluated so a
		// lazily registered member is not mistaken for an unsatisfied requirement.
		if (argument.isTypeArgument() && argument.type_index.is_valid()) {
			if (const TypeInfo* argument_type = tryGetTypeInfo(argument.type_index);
				argument_type != nullptr && argument_type->getStructInfo() != nullptr) {
				instantiateLazyClassToPhase(argument_type->name(), ClassInstantiationPhase::Full);
			}
		}
	}
	return semanticAnalysis().functionTemplateConstraintState(declaration,
		std::span<const TemplateParameterNode>(parameters.data(), parameters.size()), combined_arguments, arguments);
}

Parser::ScopedInjectedClassOwnerContext::ScopedInjectedClassOwnerContext(
	Parser& parser,
	std::string_view struct_name)
	: parser_(parser),
	  owner_type_index_(instantiatedOwnerTypeIndex(struct_name)) {
	if (!owner_type_index_.is_valid()) {
		return;
	}
	parser_.member_function_context_stack_.push_back({
		StringTable::getOrInternStringHandle(struct_name),
		owner_type_index_,
		nullptr,
		nullptr,
		false
	});
	pushed_ = true;
}

Parser::ScopedInjectedClassOwnerContext::~ScopedInjectedClassOwnerContext() {
	if (pushed_ && !parser_.member_function_context_stack_.empty()) {
		parser_.member_function_context_stack_.pop_back();
	}
}

bool Parser::tryAppendMemberDefaultTemplateArg(
	const TemplateParameterNode& param,
	const TemplateParameterVector& template_params,
	const OuterTemplateBinding* outer_binding,
	TemplateArgumentVector& current_template_args,
	TypeIndex injected_class_owner_type) {
	if (!injected_class_owner_type.is_valid() &&
		!member_function_context_stack_.empty()) {
		injected_class_owner_type = member_function_context_stack_.back().struct_type_index;
	}
	// Member templates don't have a separate namespace context - use invalid handle
	// which causes no namespace scope to be entered during SFINAE reparse.
	if (outer_binding == nullptr &&
		tryAppendDefaultTemplateArg(param, template_params, current_template_args, NamespaceHandle{})) {
		return true;
	}
	if (!param.has_default() || !outer_binding) {
		return false;
	}

	TemplateAstNodeVector combined_template_params;
	TemplateArgumentVector combined_template_args;
	combined_template_params.reserve((outer_binding->params.empty() ? outer_binding->param_names.size() : outer_binding->params.size()) + template_params.size());
	combined_template_args.reserve((outer_binding->all_args.empty() ? outer_binding->param_args.size() : outer_binding->all_args.size()) + current_template_args.size());
	appendOuterBindingSubstitutionInputs(*outer_binding, combined_template_params, combined_template_args);

	for (const auto& template_param_node : template_params) {
		combined_template_params.push_back(ASTNode::emplace_node<TemplateParameterNode>(template_param_node));
	}
	for (const auto& current_arg : current_template_args) {
		combined_template_args.push_back(current_arg);
	}
	TemplateEnvironment outer_environment;
	TemplateEnvironment combined_environment;
	if (outer_binding != nullptr) {
		outer_environment = buildTemplateEnvironment(*outer_binding);
	}
	combined_environment = buildTemplateEnvironment(
		std::span<const TemplateParameterNode>(template_params.data(), template_params.size()),
		std::span<const TemplateTypeArg>(current_template_args.data(), current_template_args.size()),
		outer_binding != nullptr ? &outer_environment : nullptr);
	const TemplateSubstitutionFailurePolicy failure_policy = currentTemplateSubstitutionFailurePolicy();

	TemplateParameterVector typed_combined_params;
	typed_combined_params.reserve(combined_template_params.size());
	for (const ASTNode& param_node : combined_template_params) {
		if (const TemplateParameterNode* typed_param = tryGetTemplateParameterNode(param_node);
			typed_param != nullptr) {
			typed_combined_params.push_back(*typed_param);
		}
	}

	ASTNode substituted_default = substituteTemplateParameters(
		param.default_value(),
		typed_combined_params,
		combined_template_args,
		injected_class_owner_type,
		false);
	if (param.kind() == TemplateParameterKind::Type && substituted_default.is<TypeSpecifierNode>()) {
		current_template_args.push_back(TemplateTypeArg(substituted_default.as<TypeSpecifierNode>()));
		return true;
	}
	if (param.kind() == TemplateParameterKind::NonType && substituted_default.is<ExpressionNode>()) {
		ConstExpr::EvaluationContext eval_ctx(gSymbolTable, *this);
		eval_ctx.template_environment = combined_environment;
		auto eval_sub_map = buildSubstitutionParamMap(combined_environment);
		eval_ctx.template_param_names.assign(
			eval_sub_map.param_order.begin(),
			eval_sub_map.param_order.end());
		eval_ctx.template_args.reserve(eval_sub_map.param_order.size());
		for (std::string_view param_name : eval_sub_map.param_order) {
			auto arg_it = eval_sub_map.param_map.find(param_name);
			if (arg_it != eval_sub_map.param_map.end()) {
				eval_ctx.template_args.push_back(arg_it->second);
			}
		}
		auto eval_result = ConstExpr::Evaluator::evaluate(substituted_default, eval_ctx);
		if (eval_result.success()) {
			current_template_args.push_back(templateTypeArgFromEvalResult(eval_result));
			return true;
		}
		if (eval_result.error_type == ConstExpr::EvalErrorType::TemplateDependentExpression &&
			failure_policy == TemplateSubstitutionFailurePolicy::ShapeOnly &&
			param.has_type()) {
			TemplateTypeArg dependent_default = TemplateTypeArg::makeDependentValue(
				param.nameHandle(),
				param.type_specifier_node().type());
			dependent_default.dependent_expr = substituted_default;
			current_template_args.push_back(std::move(dependent_default));
			return true;
		}
		if (failure_policy == TemplateSubstitutionFailurePolicy::HardUse) {
			throw CompileError("Failed to evaluate member template default argument for '" + std::string(param.name()) + "': " + eval_result.error_message);
		}
	}
	return false;
}

TemplateNameLookupRequest Parser::buildMemberFunctionTemplateLookupRequest(
	StringHandle owner_name,
	StringHandle member_name,
	bool is_dependent) const {
	TemplateNameLookupRequest request;
	request.name = member_name;
	request.owner_name = owner_name;
	request.lookup_kind = TemplateNameLookupKind::Member;
	request.is_dependent = is_dependent;
	request.include_base_classes = true;
	request.timing = TemplateNameLookupTiming::PointOfInstantiation;
	request.point_of_instantiation_namespace = gSymbolTable.get_current_namespace_handle();
	request.definition_namespace = request.point_of_instantiation_namespace;
	if (current_template_definition_lookup_context_ != nullptr &&
		current_template_definition_lookup_context_->is_valid()) {
		request.timing = TemplateNameLookupTiming::Immediate;
		request.definition_namespace =
			current_template_definition_lookup_context_->definition_namespace;
		request.current_instantiation_name =
			current_template_definition_lookup_context_->current_instantiation_name;
	}
	return request;
}

TemplateNameLookupCandidateVector Parser::lookupMemberFunctionTemplateCandidatesForInstantiation(
	std::string_view struct_name,
	std::string_view member_name) {
	TemplateNameLookupCandidateVector candidates;
	std::unordered_set<const void*> seen_declarations;
	const StringHandle member_name_handle = StringTable::getOrInternStringHandle(member_name);
	const StringHandle requested_owner = StringTable::getOrInternStringHandle(struct_name);

	auto append_candidates = [&](const TemplateNameLookupResult& lookup_result) {
		for (const TemplateNameLookupCandidate& candidate : lookup_result.candidates) {
			if (candidate.identity.kind != TemplateDeclarationKind::FunctionTemplate) {
				continue;
			}
			const void* declaration_address = candidate.declaration.raw_pointer();
			if (declaration_address == nullptr ||
				!seen_declarations.insert(declaration_address).second) {
				continue;
			}
			candidates.push_back(candidate);
		}
	};

	TemplateNameLookupRequest direct_request = buildMemberFunctionTemplateLookupRequest(
		requested_owner,
		member_name_handle,
		false);
	append_candidates(gTemplateRegistry.lookupTemplateName(direct_request));

	if (candidates.empty()) {
		if (auto lookup_owner = getTemplateLookupOwnerName(struct_name)) {
			if (*lookup_owner != requested_owner) {
				TemplateNameLookupRequest base_request = buildMemberFunctionTemplateLookupRequest(
					*lookup_owner,
					member_name_handle,
					false);
				TemplateNameLookupResult base_lookup_result =
					gTemplateRegistry.lookupTemplateName(base_request);
				if (base_lookup_result.hasFunctionTemplate()) {
					rebindConcreteMemberTemplateLookupResult(
						base_lookup_result,
						requested_owner,
						member_name_handle);
				}
				append_candidates(base_lookup_result);
				if (!candidates.empty()) {
					FLASH_LOG(Templates, Trace, "Found base template class lookup: ", base_request.owner_name.view());
				}
			}
		}
	}

	if (candidates.empty()) {
		struct InheritedOwnerMatch {
			StringHandle owner_name{};
			int depth = 0;
			TemplateNameLookupResult lookup_result;
		};

		auto find_inherited_owner = [&](const auto& self, StringHandle struct_name_handle, int depth) -> InheritedOwnerMatch {
			constexpr int kMaxInheritanceDepth = 100;
			if (depth > kMaxInheritanceDepth) {
				return {};
			}

			TemplateNameLookupRequest request = buildMemberFunctionTemplateLookupRequest(
				struct_name_handle,
				member_name_handle,
				false);
			TemplateNameLookupResult lookup_result =
				gTemplateRegistry.lookupTemplateName(request);
			if (lookup_result.hasFunctionTemplate()) {
				return {struct_name_handle, depth, std::move(lookup_result)};
			}

			{
				// Two-phase lookup fix: member function templates are registered under the
				// uninstantiated class name (e.g. "Base::get_n"), not under the instantiated
				// name (e.g. "Base<int>::get_n").  When the struct is a template instantiation,
				// retry the lookup using the base template name, then rewrite each candidate's
				// identity.lookup_name to the instantiated qualified form (e.g. "Base<int>::get_n").
				// This is critical because getOuterTemplateBinding("Base<int>::get_n") finds the
				// {T=int} binding registered during class template instantiation, while
				// getOuterTemplateBinding("Base::get_n") returns nothing.
				auto base_tpl_struct_it = getTypesByNameMap().find(struct_name_handle);
				if (base_tpl_struct_it != getTypesByNameMap().end()) {
					const TypeInfo* ti = base_tpl_struct_it->second;
					if (ti->isTemplateInstantiation() && ti->baseTemplateName().isValid()) {
						StringHandle base_tpl_name_handle = ti->baseTemplateName();
						TemplateNameLookupRequest base_tpl_request =
							buildMemberFunctionTemplateLookupRequest(
								base_tpl_name_handle, member_name_handle, false);
						TemplateNameLookupResult base_tpl_result =
							gTemplateRegistry.lookupTemplateName(base_tpl_request);
						if (base_tpl_result.hasFunctionTemplate()) {
							// Rewrite identity.lookup_name from "Base::get_n" to
							// "Base<int>::get_n" so outer-binding and instantiation-key
							// lookups use the concrete instantiation's qualified name.
							rebindConcreteMemberTemplateLookupResult(
								base_tpl_result,
								struct_name_handle,
								member_name_handle);
							return {struct_name_handle, depth, std::move(base_tpl_result)};
						}
					}
				}
			}

			auto struct_it = getTypesByNameMap().find(struct_name_handle);
			if (struct_it == getTypesByNameMap().end()) {
				return {};
			}

			const TypeInfo* struct_type_info = struct_it->second;
			if (!struct_type_info->getStructInfo()) {
				if (const TypeInfo* underlying_type =
						tryGetTypeInfo(struct_type_info->type_index_);
					underlying_type != nullptr &&
					underlying_type != struct_type_info &&
					underlying_type->getStructInfo()) {
					return self(self, underlying_type->name(), depth + 1);
				}
				return {};
			}

			const StructTypeInfo* struct_info =
				struct_type_info->getStructInfo();
			for (const auto& base_class : struct_info->base_classes) {
				if (base_class.is_deferred) {
					const TypeInfo* resolved = nullptr;
					if (base_class.type_index.is_valid()) {
						resolved = tryGetTypeInfo(base_class.type_index);
						if (resolved != nullptr && !resolved->getStructInfo() &&
							resolved->type_index_.is_valid()) {
							const TypeInfo* chained_type =
								tryGetTypeInfo(resolved->type_index_);
							if (chained_type != nullptr &&
								chained_type->getStructInfo()) {
								resolved = chained_type;
							}
						}
					}
					if (resolved != nullptr && resolved->getStructInfo()) {
						InheritedOwnerMatch inherited_owner =
							self(self, resolved->name(), depth + 1);
						if (inherited_owner.owner_name.isValid()) {
							return inherited_owner;
						}
					}
					continue;
				}

				StringHandle base_name_handle =
					StringTable::getOrInternStringHandle(base_class.name);
				InheritedOwnerMatch inherited_owner =
					self(self, base_name_handle, depth + 1);
				if (inherited_owner.owner_name.isValid()) {
					return inherited_owner;
				}
			}

			if (struct_info->has_deferred_base_classes) {
				// Two-phase lookup for uninstantiated class templates with dependent bases.
				// Use full deferred-base metadata so member-chain owners
				// (e.g. Base<T>::template rebind<U>::type) can participate in owner walk.
				std::unordered_set<StringHandle> visited_deferred_owners;
				auto try_deferred_owner = [&](StringHandle deferred_owner_name)
					-> std::optional<InheritedOwnerMatch> {
					if (!deferred_owner_name.isValid()) {
						return std::nullopt;
					}
					if (!visited_deferred_owners.insert(deferred_owner_name).second) {
						return std::nullopt;
					}
					InheritedOwnerMatch inherited_owner =
						self(self, deferred_owner_name, depth + 1);
					if (inherited_owner.owner_name.isValid()) {
						return inherited_owner;
					}
					return std::nullopt;
				};

				for (const auto& deferred_base_entry : struct_info->deferred_template_bases) {
					const DeferredTemplateBaseClassSpecifier& deferred_base = deferred_base_entry.spec;
					if (!deferred_base_entry.base_template_name.isValid()) {
						continue;
					}

					if (deferred_base.member_type_chain.empty()) {
						if (std::optional<InheritedOwnerMatch> owner_match =
								try_deferred_owner(deferred_base_entry.base_template_name);
							owner_match.has_value()) {
							return *owner_match;
						}
						continue;
					}

					const TypeInfo* resolved_owner_type =
						resolveBaseClassMemberTypeChain(
							StringTable::getStringView(deferred_base_entry.base_template_name),
							deferred_base.member_type_chain);
					if (resolved_owner_type == nullptr) {
						continue;
					}

					if (std::optional<InheritedOwnerMatch> owner_match =
							try_deferred_owner(resolved_owner_type->name());
						owner_match.has_value()) {
						return *owner_match;
					}
				}
			}

			return {};
		};

		InheritedOwnerMatch inherited_owner =
			find_inherited_owner(find_inherited_owner, requested_owner, 0);
		if (inherited_owner.owner_name.isValid()) {
			FLASH_LOG_FORMAT(
				Templates,
				Debug,
				"Inherited member template lookup rebound '{}::{}' to owner '{}'",
				struct_name,
				member_name,
				StringTable::getStringView(inherited_owner.owner_name));
			for (const TemplateNameLookupCandidate& inherited_candidate :
				 inherited_owner.lookup_result.candidates) {
				if (inherited_candidate.identity.kind !=
					TemplateDeclarationKind::FunctionTemplate) {
					continue;
				}

				const void* declaration_address =
					inherited_candidate.declaration.raw_pointer();
				if (declaration_address == nullptr ||
					!seen_declarations.insert(declaration_address).second) {
					continue;
				}

				TemplateNameLookupCandidate rebound_candidate =
					inherited_candidate;
				rebound_candidate.lookup_owner_name = requested_owner;
				rebound_candidate.declaring_owner_name = inherited_owner.owner_name;
				rebound_candidate.inherited_depth = inherited_owner.depth;
				candidates.push_back(rebound_candidate);
			}
		}
	}

	// NOTE: filterPhase1OrdinaryFunctionOverloads is intentionally NOT called here.
	// All members of a class are mutually visible within the class scope regardless
	// of their textual order -- in particular a member function template body can call
	// another member declared later in the same class body.  The phase1 cutoff filter
	// is only meaningful for ordinary (namespace-scope) unqualified lookup of free
	// functions, not for member lookup.  Applying it here would incorrectly drop
	// candidates for same-class members declared after the calling member's body.
	return candidates;
}

std::optional<ASTNode> Parser::try_instantiate_member_function_template(std::string_view struct_name, std::string_view member_name,
	std::span<const TypeSpecifierNode> arg_types, std::optional<ValueCategory> receiver_value_category, bool* is_ambiguous) {
	if (is_ambiguous != nullptr) {
		*is_ambiguous = false;
	}
	ScopedInjectedClassOwnerContext owner_context(*this, struct_name);

	// Build the qualified template name
	StringBuilder qualified_name_sb;
	qualified_name_sb.append(struct_name).append("::").append(member_name);
	StringHandle qualified_name = StringTable::getOrInternStringHandle(qualified_name_sb);

	// Push a parser-level instantiation context for provenance tracking and backtraces.
	ScopedParserInstantiationContext inst_ctx_guard(*this, template_instantiation_mode_, qualified_name);

	// Route member template lookup through the semantic two-phase lookup request.
	TemplateNameLookupCandidateVector template_candidates =
		lookupMemberFunctionTemplateCandidatesForInstantiation(struct_name, member_name);

	if (template_candidates.empty()) {
		return std::nullopt;	 // Not a template
	}
	qualified_name = template_candidates.front().identity.lookup_name;

	if (arg_types.empty()) {
		return std::nullopt;	 // Can't deduce without arguments
	}

	// Attempt template-argument deduction for one overload candidate.
	// Returns the deduced arg list on success, or nullopt if deduction fails or the
	// template kind is not supported by this path.
	struct CandidateResult {
		const ASTNode* template_node = nullptr;
		StringHandle lookup_name{};
		TemplateArgumentVector template_args;
		ConstraintSatisfaction constraint_state = ConstraintSatisfaction::Satisfied;
		int specificity = 0;
		int receiver_rank = 0;
		size_t overload_index = 0;  // assigned externally to template_candidates index; used to build
		                            // discriminated cache keys when multiple overloads exist
	};

	auto tryDeduceCandidate = [&](const TemplateNameLookupCandidate& lookup_candidate) -> std::optional<CandidateResult> {
		FlashCpp::ScopedState guard_required_candidate(active_required_default_candidate_);
		active_required_default_candidate_ = lookup_candidate.declaration.raw_pointer();
		const ASTNode& template_node_cand = lookup_candidate.declaration;
		if (!template_node_cand.is<TemplateFunctionDeclarationNode>()) {
			return std::nullopt;
		}
		const TemplateFunctionDeclarationNode& template_func =
			template_node_cand.as<TemplateFunctionDeclarationNode>();
		const FunctionDeclarationNode& func_decl = template_func.function_decl_node();
		if (receiver_value_category.has_value() &&
			((func_decl.function_reference_qualifier() == ReferenceQualifier::LValueReference &&
				*receiver_value_category != ValueCategory::LValue &&
				(!func_decl.is_const_member_function() || func_decl.is_volatile_member_function())) ||
				(func_decl.function_reference_qualifier() == ReferenceQualifier::RValueReference &&
					*receiver_value_category == ValueCategory::LValue))) {
			return std::nullopt;
		}
		const auto& template_params = template_func.template_parameters();
		const OuterTemplateBinding* candidate_outer_binding =
			gTemplateRegistry.getOuterTemplateBinding(
				lookup_candidate.identity.lookup_name.view());
		// [temp.constr.constr]: a candidate whose associated constraints are not
		// proven satisfied is not viable. Unknown outcomes stay conservative and
		// cannot make a candidate viable. The enclosing class bindings participate
		// because a member constraint may name an outer template parameter.
		const auto constraint_state = [&](const TemplateArgumentVector& deduced_args) {
			return memberFunctionTemplateConstraintState(template_func, candidate_outer_binding, deduced_args);
		};

		if (!functionTemplateAcceptsCallArgumentCount(func_decl, arg_types.size())) {
			return std::nullopt;
		}

		// First run the shared shape-only deduction/viability service.  It does not
		// materialize the member template; it only computes the candidate's template
		// argument list.  If an older member-specific corner (notably an outer-binding
		// default) is not covered, keep the legacy local deduction path below as the
		// compatibility fallback.
		if (auto shared_deduction = deduceTemplateCandidateViability(
				template_params,
				func_decl,
				arg_types,
				0)) {
			TemplateArgumentVector deduced_template_args;
			deduced_template_args.reserve(shared_deduction->template_args.size());
			for (const TemplateTypeArg& template_arg : shared_deduction->template_args) {
				deduced_template_args.push_back(template_arg);
			}
			const ConstraintSatisfaction state = constraint_state(deduced_template_args);
			if (state == ConstraintSatisfaction::Unsatisfied) {
				return std::nullopt;
			}
			const bool deferred = state == ConstraintSatisfaction::Unknown && anyTemplateArgIsStructurallyDependent(deduced_template_args);
			if (state == ConstraintSatisfaction::Unknown && !deferred) {
				return std::nullopt;
			}
			return CandidateResult{
				&template_node_cand,
				lookup_candidate.identity.lookup_name,
				std::move(deduced_template_args),
				state,
				computeFunctionTemplateSpecificity(template_func)};
		}

		// Build set of template parameter names for O(1) lookup.
		std::unordered_set<StringHandle, StringHash> tparam_names;
		for (const auto& tp : template_params) {
			tparam_names.insert(tp.nameHandle());
		}

		// For each function parameter whose base type is a template parameter, record how many
		// pointer levels the pattern adds on top of U (e.g. pick(U*) → depth["U"]=1).
		// This is used for two purposes:
		//   1. Viability: if the call arg has fewer pointer levels than the pattern requires, skip.
		//   2. Pointer-stripping deduction: deduced U = call_arg stripped of depth["U"] levels.
		std::unordered_map<StringHandle, size_t, StringHash> tparam_fp_pointer_depth;
		{
			const auto& func_params = func_decl.parameter_nodes();
			size_t call_idx = 0;
			for (const auto& fp_node : func_params) {
				if (!fp_node.is<DeclarationNode>()) {
					continue;
				}
				if (call_idx >= arg_types.size()) {
					break;
				}
				const auto& fp_decl = fp_node.as<DeclarationNode>();
				if (fp_decl.is_parameter_pack()) {
					break;  // variadic: the remaining args are consumed as a pack
				}
				const TypeSpecifierNode& fp_type = fp_decl.type_specifier_node();
				const TypeSpecifierNode& ca_type = arg_types[call_idx];

				StringHandle base_name = getStructuredTypeName(fp_type);
				if (base_name.isValid() && tparam_names.count(base_name) > 0) {
					// Viability check: a parameter pattern U*^N (e.g. U*, U**) requires at least
					// N pointer levels in the call argument.  Without this, pick(U*) would be
					// treated as viable for a plain-int argument, which is incorrect.
					if (fp_type.pointer_depth() > ca_type.pointer_depth()) {
						return std::nullopt;  // not enough pointer levels in the call argument
					}
					tparam_fp_pointer_depth[base_name] = fp_type.pointer_depth();
				}
				++call_idx;
			}
		}

		auto deduction_info = buildDeductionMapFromCallArgs(template_params, func_decl, arg_types, 0, nullptr);
		if (!deduction_info.has_value()) {
			return std::nullopt;
		}

		TemplateArgumentVector template_args;
		template_args.reserve(template_params.size());
		size_t arg_index = 0;
		for (const auto& template_param_node : template_params) {
			const TemplateParameterNode& param = template_param_node;

			if (param.kind() == TemplateParameterKind::Template) {
				return std::nullopt;
			}
			if (param.kind() != TemplateParameterKind::Type) {
				return std::nullopt;
			}

			if (param.is_variadic()) {
				// Prefer pack elements already bound by pairwise template-id
				// matching (e.g. Others from const Node<U, Others...>&).
				auto deduced_pack_it = deduction_info->param_name_to_arg.find(param.nameHandle());
				if (deduced_pack_it != deduction_info->param_name_to_arg.end()) {
					template_args.push_back(deduced_pack_it->second);
					continue;
				}
				if (!deduction_info->function_pack_dependent_param_names.count(param.nameHandle())) {
					continue;  // empty pack
				}
				size_t start = deduction_info->function_pack_call_arg_start;
				size_t end = deduction_info->function_pack_call_arg_end;
				if (start == SIZE_MAX || end == SIZE_MAX || start > end) {
					continue;  // no function-parameter pack slice available
				}
				for (size_t i = start; i < end; ++i) {
					if (deduction_info->pre_deduced_arg_indices.count(i)) {
						continue;
					}
					const TypeSpecifierNode& ca_type = arg_types[i];
					bool pushed = false;
					if (auto extracted_arg = extractNestedTemplateArgForDependentName(
							deduction_info->function_pack_element_type_index,
							ca_type.type_index(),
							param.nameHandle())) {
						template_args.push_back(*extracted_arg);
						pushed = true;
					}
					if (!pushed) {
						template_args.push_back(TemplateTypeArg::makeTypeSpecifier(ca_type));
					}
				}
				arg_index = end;
				continue;
			}

			// Use pre-deduced arg if available (from buildDeductionMapFromCallArgs).
			auto deduced_it = deduction_info->param_name_to_arg.find(param.nameHandle());
			if (deduced_it != deduction_info->param_name_to_arg.end()) {
				template_args.push_back(deduced_it->second);
				continue;
			}

			while (arg_index < arg_types.size() &&
				   deduction_info->pre_deduced_arg_indices.count(arg_index)) {
				++arg_index;
			}

			if (arg_index < arg_types.size()) {
				const TypeSpecifierNode& ca_type = arg_types[arg_index];
				// If the function parameter for this template param is U*^N (e.g. U*, U**),
				// strip N pointer levels from the call arg to deduce U.
				// e.g. pick(U*) called with int* → U = int (not int*).
				auto depth_it = tparam_fp_pointer_depth.find(param.nameHandle());
				size_t fp_ptr_depth =
					(depth_it != tparam_fp_pointer_depth.end()) ? depth_it->second : 0;
				if (fp_ptr_depth > 0 && ca_type.pointer_depth() >= fp_ptr_depth) {
					TypeSpecifierNode stripped = ca_type;
					stripped.limit_pointer_depth(ca_type.pointer_depth() - fp_ptr_depth);
					template_args.push_back(TemplateTypeArg::makeTypeSpecifier(stripped));
				} else {
					template_args.push_back(TemplateTypeArg::makeTypeSpecifier(ca_type));
				}
				++arg_index;
			} else {
				TemplateArgumentVector default_args;
				for (const auto& existing_arg : template_args) {
					default_args.push_back(existing_arg);
				}
				if (!tryAppendMemberDefaultTemplateArg(
						param,
						template_params,
						candidate_outer_binding,
						default_args,
						owner_context.ownerTypeIndex())) {
					return std::nullopt;
				}
				template_args.push_back(default_args.back());
			}
		}

		const ConstraintSatisfaction state = constraint_state(template_args);
		if (state == ConstraintSatisfaction::Unsatisfied) {
			return std::nullopt;
		}
		const bool deferred = state == ConstraintSatisfaction::Unknown && anyTemplateArgIsStructurallyDependent(template_args);
		if (state == ConstraintSatisfaction::Unknown && !deferred) {
			return std::nullopt;
		}
		return CandidateResult{
			&template_node_cand,
			lookup_candidate.identity.lookup_name,
			std::move(template_args),
			state,
			computeFunctionTemplateSpecificity(template_func)};
	};

	auto concretize_shape_params =
		[&](
			FunctionDeclarationNode& function_decl,
			const ASTNode& template_node_for_candidate,
			StringHandle lookup_name,
			std::span<const TemplateTypeArg> candidate_template_args) {
			if (!template_node_for_candidate.is<TemplateFunctionDeclarationNode>()) {
				return;
			}
			TemplateParameterVector resolution_params;
			TemplateArgumentVector resolution_args;
			appendMemberTemplateResolutionOuterBindings(
				gTemplateRegistry.getOuterTemplateBinding(lookup_name.view()),
				resolution_params,
				resolution_args);
			const auto& inner_template_params =
				template_node_for_candidate.as<TemplateFunctionDeclarationNode>().template_parameters();
			for (const TemplateParameterNode& template_param : inner_template_params) {
				resolution_params.push_back(template_param);
			}
			for (const TemplateTypeArg& template_arg : candidate_template_args) {
				resolution_args.push_back(template_arg);
			}

			for (ASTNode& param_node : function_decl.parameter_nodes()) {
				DeclarationNode* param_decl =
					Parser::get_decl_from_symbol_mut(param_node);
				if (param_decl == nullptr) {
					continue;
				}
				const TypeSpecifierNode& param_type = param_decl->type_specifier_node();
				const TypeInfo* param_type_info =
					param_type.type_index().is_valid()
						? tryGetTypeInfo(param_type.type_index())
						: nullptr;
				const TypeInfo::DependentQualifiedNameRecord* dependent_record =
					param_type_info != nullptr && param_type_info->hasDependentQualifiedName()
						? param_type_info->dependentQualifiedName()
						: nullptr;
				if (dependent_record == nullptr && param_type_info != nullptr) {
					ResolvedAliasTypeInfo resolved_alias =
						resolveAliasTypeInfo(
							param_type_info->registeredTypeIndex().withCategory(
								param_type_info->typeEnum()));
					if (resolved_alias.terminal_type_info != nullptr &&
						resolved_alias.terminal_type_info->hasDependentQualifiedName()) {
						dependent_record =
							resolved_alias.terminal_type_info->dependentQualifiedName();
					}
				}
				if (dependent_record == nullptr) {
					continue;
				}

				ASTNode concretized_param_type =
					ASTNode::emplace_node<TypeSpecifierNode>(param_type);
				if (resolveDependentMemberAlias(
					concretized_param_type,
					std::span<const TemplateParameterNode>(
						resolution_params.data(),
						resolution_params.size()),
					std::span<const TemplateTypeArg>(
						resolution_args.data(),
						resolution_args.size())) ==
					DependentAliasResolutionStatus::Resolved) {
					normalizeSubstitutedTypeSpec(concretized_param_type.as<TypeSpecifierNode>());
					param_decl->set_type_node(concretized_param_type.as<TypeSpecifierNode>());
				}
			}
		};

	// Conversion sequences of the instantiated shapes decide before template
	// ordering. The specificity score is only a tie-breaker: it scores the
	// uninstantiated spelling and can rank two outer class parameters of the
	// same nested owner differently, which must not suppress an exact match.
	auto buildShapeConversionInfos = [&](const ASTNode& shape_overload) {
		ArgumentConversionInfoVector infos;
		const FunctionDeclarationNode& shape_function = shape_overload.as<FunctionDeclarationNode>();
		const size_t params_to_check = std::min(shape_function.parameter_nodes().size(), arg_types.size());
		for (size_t i = 0; i < params_to_check; ++i) {
			const TypeSpecifierNode& param_type = shape_function.parameter_nodes()[i].as<DeclarationNode>().type_specifier_node();
			infos.push_back(buildArgumentConversionInfo(arg_types[i], param_type, nullptr));
		}
		if (shape_function.is_variadic()) {
			for (size_t i = params_to_check; i < arg_types.size(); ++i) {
				infos.push_back(ArgumentConversionInfo::ellipsis_match_variadic());
			}
		}
		return infos;
	};

	bool shape_ambiguous = false;
	auto select_best_candidate = [&]() -> std::optional<CandidateResult> {
		// Collect all viable candidates in registry order, then pick the most specific one.
		// When multiple candidates have the same specificity, the first viable one wins
		// (preserves the pre-partial-ordering behavior and avoids spurious ambiguity errors).
		size_t best_idx = std::numeric_limits<size_t>::max();
		int best_specificity = -1;
		OverloadVector<CandidateResult, 4> viable;
		viable.reserve(template_candidates.size());
		for (size_t i = 0; i < template_candidates.size(); ++i) {
			auto candidate = tryDeduceCandidate(template_candidates[i]);
			if (!candidate.has_value()) {
				continue;
			}
			candidate->overload_index = i;
			const ReferenceQualifier candidate_ref_qualifier =
				candidate->template_node->as<TemplateFunctionDeclarationNode>()
					.function_decl_node()
					.function_reference_qualifier();
			const ReferenceQualifier best_ref_qualifier = best_idx == std::numeric_limits<size_t>::max()
				? ReferenceQualifier::None
				: viable[best_idx].template_node->as<TemplateFunctionDeclarationNode>()
						.function_decl_node()
						.function_reference_qualifier();
			auto receiver_rank = [&](ReferenceQualifier qualifier) {
				if (!receiver_value_category.has_value()) {
					return 0;
				}
				return (*receiver_value_category == ValueCategory::LValue &&
						qualifier == ReferenceQualifier::LValueReference) ||
					(*receiver_value_category != ValueCategory::LValue &&
						qualifier == ReferenceQualifier::RValueReference)
					? 1
					: 0;
			};
			const int candidate_receiver_rank = receiver_rank(candidate_ref_qualifier);
			const int best_receiver_rank = receiver_rank(best_ref_qualifier);
			candidate->receiver_rank = candidate_receiver_rank;
			if (candidate->specificity > best_specificity ||
				(candidate->specificity == best_specificity && candidate_receiver_rank > best_receiver_rank)) {
				best_specificity = candidate->specificity;
				best_idx = viable.size();
			}
			viable.push_back(std::move(*candidate));
		}

		if (best_idx == std::numeric_limits<size_t>::max()) {
			return std::nullopt;
		}

		// Only a proven-satisfied constraint makes a candidate viable. An Unknown
		// outcome with structurally dependent arguments belongs to a dependent call
		// and is kept so the enclosing requires-expression can still see the
		// declaration; it is not proof of satisfaction and cannot choose a body. A
		// concrete Unknown outcome is an unproven constraint and was already dropped.
		OverloadVector<CandidateResult, 4> proven;
		proven.reserve(viable.size());
		for (CandidateResult& candidate : viable) {
			if (candidate.constraint_state == ConstraintSatisfaction::Satisfied) {
				proven.push_back(std::move(candidate));
			}
		}
		if (!proven.empty()) {
			viable = std::move(proven);
		} else if (viable.size() > 1) {
			// Several unproven dependent candidates give no basis to pick one body.
			return std::nullopt;
		}
		if (viable.empty()) {
			return std::nullopt;
		}
		best_idx = 0;
		best_specificity = viable[0].specificity;
		for (size_t i = 1; i < viable.size(); ++i) {
			if (viable[i].specificity > best_specificity ||
				(viable[i].specificity == best_specificity && viable[i].receiver_rank > viable[best_idx].receiver_rank)) {
				best_idx = i;
				best_specificity = viable[i].specificity;
			}
		}

		// Shape-only overload resolution cannot see constraints, so its ambiguity
		// signal is resolved here by constraint subsumption before a body is chosen.
		auto rankConstrainedTie = [&](bool& ambiguous) -> std::optional<size_t> {
			std::vector<size_t> top_indices;
			std::vector<const TemplateFunctionDeclarationNode*> declarations;
			for (size_t i = 0; i < viable.size(); ++i) {
				if (viable[i].specificity != viable[best_idx].specificity ||
					viable[i].receiver_rank != viable[best_idx].receiver_rank) {
					continue;
				}
				top_indices.push_back(i);
				declarations.push_back(&viable[i].template_node->as<TemplateFunctionDeclarationNode>());
			}
			const std::optional<size_t> ranked = rankConstrainedTemplateDeclarations(declarations, ambiguous);
			return ranked.has_value() ? std::optional<size_t>(top_indices[*ranked]) : std::nullopt;
		};

		if (viable.size() > 1) {
			auto select_shape_overload = [&]() -> bool {
				TemplateAstNodeVector shape_overloads;
				TemplateVector<size_t, 4> shape_candidate_indices;
				shape_overloads.reserve(viable.size());
				shape_candidate_indices.reserve(viable.size());
				for (size_t i = 0; i < viable.size(); ++i) {
					const CandidateResult& candidate = viable[i];
					StringHandle shape_key_qualified_name = candidate.lookup_name;
					if (template_candidates.size() > 1) {
						StringBuilder discriminated_sb;
						discriminated_sb.append(candidate.lookup_name.view())
							.append("$ol")
							.append(static_cast<uint64_t>(candidate.overload_index));
						shape_key_qualified_name = StringTable::getOrInternStringHandle(discriminated_sb);
					}
					auto shape_key = FlashCpp::makeInstantiationKey(shape_key_qualified_name, candidate.template_args);
					if (auto existing_inst = gTemplateRegistry.getInstantiation(shape_key);
						existing_inst.has_value() && existing_inst->is<FunctionDeclarationNode>()) {
						concretize_shape_params(
							existing_inst->as<FunctionDeclarationNode>(),
							*candidate.template_node,
							candidate.lookup_name,
							candidate.template_args);
						shape_overloads.push_back(*existing_inst);
						shape_candidate_indices.push_back(i);
						continue;
					}
					auto shape_node = instantiate_member_function_template_core(
						StringTable::getStringView(
							getMemberTemplateOwnerName(
								candidate.lookup_name,
								candidate.template_node)),
						member_name,
						candidate.lookup_name,
						shape_key_qualified_name,
						*candidate.template_node,
						candidate.template_args,
						shape_key,
						arg_types,
						false);
					if (shape_node.has_value() && shape_node->is<FunctionDeclarationNode>()) {
						concretize_shape_params(shape_node->as<FunctionDeclarationNode>(), *candidate.template_node, candidate.lookup_name, candidate.template_args);
						shape_overloads.push_back(*shape_node);
						shape_candidate_indices.push_back(i);
					}
				}
				if (shape_overloads.size() > 1) {
					auto resolution = resolve_overload_with_argument_nodes(shape_overloads, arg_types, std::span<const ASTNode>{});
					if (resolution.has_match &&
						!resolution.is_ambiguous &&
						resolution.selected_overload != nullptr) {
						for (size_t i = 0; i < shape_overloads.size(); ++i) {
							if (resolution.selected_overload != &shape_overloads[i]) {
								continue;
							}
							const size_t selected_idx = shape_candidate_indices[i];
							bool prefer_selected = true;
							for (size_t j = 0; j < shape_overloads.size(); ++j) {
								if (shape_candidate_indices[j] != best_idx) {
									continue;
								}
								const ArgumentConversionInfoVector selected_infos = buildShapeConversionInfos(shape_overloads[i]);
								const ArgumentConversionInfoVector best_infos = buildShapeConversionInfos(shape_overloads[j]);
								const ConversionInfoComparison comparison = compareConversionInfoLists(arg_types, selected_infos, best_infos);
								const bool conversion_tie = !comparison.lhs_is_better && !comparison.lhs_is_worse;
								prefer_selected = (comparison.lhs_is_better && !comparison.lhs_is_worse) || (conversion_tie && viable[selected_idx].specificity >= best_specificity);
								break;
							}
							if (prefer_selected) {
								best_idx = selected_idx;
							}
							break;
						}
					} else if (resolution.is_ambiguous) {
						bool constrained_ambiguous = false;
						const std::optional<size_t> ranked = rankConstrainedTie(constrained_ambiguous);
						if (constrained_ambiguous) {
							shape_ambiguous = true;
							return false;
						}
						if (ranked.has_value()) {
							best_idx = *ranked;
						}
					}
				}
				return true;
			};
			FrontendContext* context = frontendContext();
			if (context == nullptr) {
				if (!select_shape_overload()) {
					return std::nullopt;
				}
			} else {
				// Shape-only candidates exist only to rank the viable overloads.
				// Their instantiated parameter shells must not survive selection as
				// roots, declarations, or type state after the probe commits.
				ScopedParserCheckpointDeferral checkpoint_deferral(*this);
				FrontendScratchTransaction transaction = context->beginScratchTransaction();
				ScopedParserCheckpointSuppression checkpoint_suppression(*this);
				const bool keep_selection = select_shape_overload();
				checkpoint_suppression.suppress();
				transaction.rollback();
				if (!keep_selection) {
					return std::nullopt;
				}
			}
		}
		return std::move(viable[best_idx]);
	};
	auto getCachedInstantiation = [](const FlashCpp::TemplateInstantiationKey& key) {
		auto existing_inst = gTemplateRegistry.getInstantiation(key);
		return existing_inst;
	};
	FrontendContext* context = frontendContext();
	std::optional<CandidateResult> selected_candidate;
	if (context == nullptr) {
		selected_candidate = select_best_candidate();
	} else {
		// Deduction, constraints, default template arguments, and shape ranking
		// are speculative until one overload is selected. Probe every candidate
		// in a rolled-back scratch transaction (nested commits stay provisional),
		// then re-deduce only the winner outside the probe so its default-argument
		// and constraint state commit with its materialization. Required hard-use
		// default-argument publications are replayed outside the rolled-back probe
		// while all candidate-local signature, type, and registry state is discarded.
		const void* selected_owner = nullptr;
		std::optional<ASTNode> selected_existing_instantiation;
		ScopedParserCheckpointDeferral checkpoint_deferral(*this);
		FrontendScratchTransaction transaction = context->beginScratchTransaction();
		ScopedParserCheckpointSuppression checkpoint_suppression(*this);
		std::optional<CandidateResult> probe = select_best_candidate();
		if (probe.has_value()) {
			selected_owner = template_candidates[probe->overload_index].declaration.raw_pointer();
			StringHandle probe_key_qualified_name = probe->lookup_name;
			if (template_candidates.size() > 1) {
				StringBuilder discriminated_sb;
				discriminated_sb.append(probe->lookup_name.view())
					.append("$ol")
					.append(static_cast<uint64_t>(probe->overload_index));
				probe_key_qualified_name = StringTable::getOrInternStringHandle(discriminated_sb);
			}
			auto probe_key = FlashCpp::makeInstantiationKey(probe_key_qualified_name, probe->template_args);
			auto existing_inst = getCachedInstantiation(probe_key);
			if (existing_inst.has_value() && existing_inst->is<FunctionDeclarationNode>() && existing_inst->as<FunctionDeclarationNode>().is_materialized()) {
				selected_existing_instantiation = *existing_inst;
			}
		}
		discardRequiredDefaultArgReplaysForOwner(selected_owner);
		checkpoint_suppression.suppress();
		transaction.rollback();
		if (selected_existing_instantiation.has_value()) {
			return *selected_existing_instantiation;
		}
		if (probe.has_value()) {
			selected_candidate = tryDeduceCandidate(template_candidates[probe->overload_index]);
			if (selected_candidate.has_value()) {
				selected_candidate->overload_index = probe->overload_index;
			}
		}
	}
	if (!selected_candidate.has_value()) {
		if (shape_ambiguous && is_ambiguous != nullptr) {
			*is_ambiguous = true;
		}
		return std::nullopt;
	}
	const CandidateResult& best = *selected_candidate;
	const StringHandle best_owner_name =
		getMemberTemplateOwnerName(best.lookup_name, best.template_node);

	// Build the instantiation key.
	// When there are multiple overloads with the same name, two different templates can deduce
	// to identical template args (e.g. pick(U)[U=int] and pick(U*)[U=int] both produce <int>).
	// To avoid a cache collision where the wrong function body is returned for the second
	// caller, we discriminate the key by appending the overload index when there is more
	// than one overload registered under this name.
	StringHandle key_qualified_name = best.lookup_name;
	if (template_candidates.size() > 1) {
		StringBuilder discriminated_sb;
		discriminated_sb.append(best.lookup_name.view())
			.append("$ol")
			.append(static_cast<uint64_t>(best.overload_index));
		key_qualified_name = StringTable::getOrInternStringHandle(discriminated_sb);
	}
	auto key = FlashCpp::makeInstantiationKey(key_qualified_name, best.template_args);

	auto existing_inst = getCachedInstantiation(key);
	if (existing_inst.has_value()) {
		return *existing_inst;  // Return existing instantiation
	}

	std::optional<ASTNode> instantiated_member = instantiate_member_function_template_core(
		// Prefer the instantiated struct_name over the pattern-level best_owner_name.
		// best_owner_name is derived from the template's lookup_name which may be the
		// uninstantiated pattern (e.g. "Outer::Inner") rather than the concrete
		// instantiation (e.g. "Outer$hash::Inner").  When both refer to the same type
		// via getTemplateLookupOwnerName, the caller's struct_name is more precise.
		[&]() -> std::string_view {
			if (!best_owner_name.isValid()) {
				return struct_name;
			}
			auto pattern_of_struct = getTemplateLookupOwnerName(struct_name);
			if (pattern_of_struct.has_value() && *pattern_of_struct == best_owner_name) {
				return struct_name;
			}
			return StringTable::getStringView(best_owner_name);
		}(),
		member_name,
		best.lookup_name,
		key_qualified_name,
		*best.template_node, best.template_args, key, arg_types, true);
	if (instantiated_member.has_value() &&
		instantiated_member->is<FunctionDeclarationNode>()) {
		concretize_shape_params(
			instantiated_member->as<FunctionDeclarationNode>(),
			*best.template_node,
			best.lookup_name,
			best.template_args);
	}
	return instantiated_member;
}

std::optional<ASTNode> Parser::try_instantiate_constructor_template(
	StringHandle instantiated_struct_name,
	const ConstructorDeclarationNode& ctor_decl,
	std::span<const TypeSpecifierNode> arg_types,
	bool materialize_body) {
	const auto& template_params = ctor_decl.template_parameters();
	if (template_params.empty()) {
		return std::nullopt;
	}

	auto ctor_parameter_type = [](const ASTNode& param) -> const TypeSpecifierNode* {
		if (!param.is<DeclarationNode>()) {
			return nullptr;
		}
		return &param.as<DeclarationNode>().type_specifier_node();
	};
	auto ctor_signatures_match = [&](const ConstructorDeclarationNode& lhs,
								 const ConstructorDeclarationNode& rhs) {
		if (lhs.template_parameters().size() != rhs.template_parameters().size() ||
			lhs.parameter_nodes().size() != rhs.parameter_nodes().size()) {
			return false;
		}
		auto template_param_index =
			[](std::span<const TemplateParameterNode> params, StringHandle name) -> std::optional<size_t> {
			for (size_t i = 0; i < params.size(); ++i) {
				if (params[i].nameHandle() == name) {
					return i;
				}
			}
			return std::nullopt;
		};
		auto dependent_type_equivalent =
			[&](const TypeSpecifierNode& lhs_type, const TypeSpecifierNode& rhs_type) {
			if (lhs_type.token().handle() == rhs_type.token().handle()) {
				return true;
			}
			const std::optional<size_t> lhs_tpl_idx =
				template_param_index(lhs.template_parameters(), lhs_type.token().handle());
			const std::optional<size_t> rhs_tpl_idx =
				template_param_index(rhs.template_parameters(), rhs_type.token().handle());
			return lhs_tpl_idx.has_value() && rhs_tpl_idx.has_value() &&
				lhs_tpl_idx.value() == rhs_tpl_idx.value();
		};

		for (size_t param_index = 0; param_index < lhs.parameter_nodes().size(); ++param_index) {
			const TypeSpecifierNode* lhs_type = ctor_parameter_type(lhs.parameter_nodes()[param_index]);
			const TypeSpecifierNode* rhs_type = ctor_parameter_type(rhs.parameter_nodes()[param_index]);
			if (lhs_type == nullptr || rhs_type == nullptr) {
				return false;
			}

			if (lhs_type->type_index() != rhs_type->type_index() ||
				lhs_type->category() != rhs_type->category() ||
				lhs_type->pointer_depth() != rhs_type->pointer_depth() ||
				lhs_type->reference_qualifier() != rhs_type->reference_qualifier() ||
				lhs_type->cv_qualifier() != rhs_type->cv_qualifier()) {
				const bool both_dependent_like =
					(lhs_type->category() == TypeCategory::UserDefined ||
					 lhs_type->category() == TypeCategory::TypeAlias ||
					 lhs_type->category() == TypeCategory::Template) &&
					(rhs_type->category() == TypeCategory::UserDefined ||
					 rhs_type->category() == TypeCategory::TypeAlias ||
					 rhs_type->category() == TypeCategory::Template);
				if (both_dependent_like &&
					lhs_type->pointer_depth() == rhs_type->pointer_depth() &&
					lhs_type->reference_qualifier() == rhs_type->reference_qualifier() &&
					lhs_type->cv_qualifier() == rhs_type->cv_qualifier() &&
					dependent_type_equivalent(*lhs_type, *rhs_type)) {
					continue;
				}
				return false;
			}
		}

		return true;
	};

	const ConstructorDeclarationNode* replay_source_ctor = &ctor_decl;
	if (!replay_source_ctor->has_any_body_source()) {
		auto try_find_body_source_in_struct_decl =
			[&](const StructDeclarationNode& struct_decl) -> const ConstructorDeclarationNode* {
			for (const auto& member_func : struct_decl.member_functions()) {
				if (!member_func.is_constructor ||
					!member_func.function_declaration.is<ConstructorDeclarationNode>()) {
					continue;
				}

				const auto& root_ctor =
					member_func.function_declaration.as<ConstructorDeclarationNode>();
				if (!root_ctor.has_any_body_source()) {
					continue;
				}
				if (ctor_signatures_match(root_ctor, ctor_decl)) {
					return &root_ctor;
				}
			}
			return nullptr;
		};

		if (auto owner_symbol = lookup_symbol(instantiated_struct_name);
			owner_symbol.has_value() && owner_symbol->is<StructDeclarationNode>()) {
			if (const ConstructorDeclarationNode* struct_decl_ctor =
					try_find_body_source_in_struct_decl(
						owner_symbol->as<StructDeclarationNode>());
				struct_decl_ctor != nullptr) {
				replay_source_ctor = struct_decl_ctor;
			}
		}

		if (!replay_source_ctor->has_any_body_source()) {
			if (auto struct_root = lookupLateMaterializedOwningStructRoot(instantiated_struct_name);
				struct_root.has_value() && struct_root->is<StructDeclarationNode>()) {
				if (const ConstructorDeclarationNode* struct_root_ctor =
						try_find_body_source_in_struct_decl(
							struct_root->as<StructDeclarationNode>());
					struct_root_ctor != nullptr) {
					replay_source_ctor = struct_root_ctor;
				}
			}
		}
	}

	const ConstructorDeclarationNode* materialization_source_ctor =
		replay_source_ctor;
	if (!materialization_source_ctor->has_any_body_source()) {
		if (std::optional<LazyMemberFunctionInfo> registered_lazy_ctor =
				LazyMemberInstantiationRegistry::getInstance().getLazyMemberInfo(
					LazyMemberKey::exact(
						instantiated_struct_name,
						*materialization_source_ctor));
			registered_lazy_ctor.has_value() &&
			registered_lazy_ctor->identity.original_member_node.is<ConstructorDeclarationNode>()) {
			const ConstructorDeclarationNode& registered_ctor =
				registered_lazy_ctor->identity.original_member_node.as<ConstructorDeclarationNode>();
			if (registered_ctor.has_any_body_source()) {
				materialization_source_ctor = &registered_ctor;
			}
		}
	}

		auto deduction_candidate = deduceTemplateCandidateViability(
		template_params,
		*materialization_source_ctor,
		arg_types,
			0);
	if (!deduction_candidate.has_value()) {
		return std::nullopt;
	}
	TemplateArgumentVector ctor_template_args =
		std::move(deduction_candidate->template_args);

	LazyMemberFunctionInfo lazy_info;
	lazy_info.identity.original_member_node =
		emplace_node<ConstructorDeclarationNode>(*materialization_source_ctor);
	// The body source may be a declaration recovered from the owning class root.
	// Preserve the selected constructor template's complete parameter list on the
	// replay node; the body source alone is not the overload's template scope.
	lazy_info.identity.original_member_node
		.as<ConstructorDeclarationNode>()
		.set_template_parameters(template_params);
	lazy_info.identity.template_owner_name = instantiated_struct_name;
	lazy_info.identity.instantiated_owner_name = instantiated_struct_name;
	lazy_info.identity.original_lookup_name = materialization_source_ctor->name();
	lazy_info.identity.kind = DeferredMemberIdentity::Kind::Constructor;
	lazy_info.identity.is_const_method = false;
	lazy_info.access = ctor_decl.access();
	lazy_info.registry_key = replay_source_ctor->has_lazy_member_registry_key()
		? replay_source_ctor->lazy_member_registry_key()
		: LazyMemberInstantiationRegistry::makeExactKey(lazy_info.identity);

	TemplateParamNameVector outer_param_names;
	TemplateArgInfoVector outer_args;
	populateTemplateEnvironmentLegacyViews(
		TemplateEnvironmentSnapshot{materialization_source_ctor->outer_template_environment_snapshot()},
		outer_param_names,
		outer_args);
	TemplateEnvironmentSnapshot outer_parent_snapshot{materialization_source_ctor->outer_template_environment_snapshot()};
	const auto* parent_snapshot = materialization_source_ctor->has_outer_template_bindings() ? &outer_parent_snapshot : nullptr;
	lazy_info.outer_template_environment_snapshot = tryBuildDeducedTemplatePackSnapshot(template_params, ctor_template_args, parent_snapshot);
	if (!hasTemplateEnvironmentSnapshotBindings(lazy_info.outer_template_environment_snapshot)) {
		lazy_info.outer_template_environment_snapshot = buildTemplateEnvironmentSnapshotFromBindings(template_params, ctor_template_args, parent_snapshot);
	}
	for (StringHandle outer_name : outer_param_names) {
		Token outer_token(Token::Type::Identifier, StringTable::getStringView(outer_name), 0, 0, 0);
		lazy_info.template_params.push_back(TemplateParameterNode(outer_name, outer_token));
	}
	for (const auto& outer_arg : outer_args) {
		const TemplateVector<ASTNode, 1> no_params;
		const TemplateVector<TemplateTypeArg, 1> no_args;
		lazy_info.template_args.push_back(materializeTemplateArg(
			outer_arg,
			no_params,
			no_args,
			nullptr));
	}
	for (const auto& template_param : template_params) {
		lazy_info.template_params.push_back(template_param);
	}
	for (const auto& template_arg : ctor_template_args) {
		lazy_info.template_args.push_back(template_arg);
	}

	std::optional<ASTNode> instantiated =
		instantiateLazyMemberFunction(lazy_info, materialize_body);
	if (instantiated.has_value() && instantiated->is<ConstructorDeclarationNode>()) {
		auto& specialization = instantiated->as<ConstructorDeclarationNode>();
		specialization.set_template_specialization_source(&ctor_decl);
		if (materialize_body && NameMangling::g_mangling_style == NameMangling::ManglingStyle::MSVC) {
			const TypeInfo* const owner = tryGetTypeInfo(specialization.owning_type_index());
			if (owner == nullptr) {
				throw InternalError("Materialized constructor template has no owning type");
			}
			specialization.set_mangled_name(NameMangling::generateMangledNameForConstructor(*owner, &specialization, NameMangling::ConstructorVariant::Complete).view());
		}
	}
	return instantiated;
}

const ConstructorDeclarationNode* Parser::materializeMatchingConstructorTemplate(
	StringHandle instantiated_struct_name,
	const StructTypeInfo& struct_info,
	std::span<const TypeSpecifierNode> arg_types,
	const ConstructorDeclarationNode* preferred_ctor,
	bool& is_ambiguous) {
	is_ambiguous = false;
	auto fixed_parameter_count = [](const ConstructorDeclarationNode& constructor_template) {
		size_t count = constructor_template.parameter_nodes().size();
		if (count != 0 &&
			constructor_template.parameter_nodes().back().is<DeclarationNode>() &&
			constructor_template.parameter_nodes().back().as<DeclarationNode>().is_parameter_pack()) {
			--count;
		}
		return count;
	};
	auto can_deduce_source_pattern = [&](const ConstructorDeclarationNode& parameter_template,
									   const ConstructorDeclarationNode& argument_template) {
		if (fixed_parameter_count(parameter_template) > fixed_parameter_count(argument_template)) {
			return false;
		}
		OverloadResolutionTypeSpecifierVector transformed_argument_types;
		transformed_argument_types.reserve(argument_template.parameter_nodes().size());
		for (const ASTNode& parameter_node : argument_template.parameter_nodes()) {
			if (!parameter_node.is<DeclarationNode>()) {
				throw InternalError("Constructor template parameter is not a declaration");
			}
			transformed_argument_types.push_back(
				parameter_node.as<DeclarationNode>().type_specifier_node());
		}
		return deduceTemplateCandidateViability(
			parameter_template.template_parameters(),
			parameter_template,
			transformed_argument_types,
			0).has_value();
	};
	auto compare_source_patterns = [&](const ConstructorDeclarationNode& lhs,
								   const ConstructorDeclarationNode& rhs) {
		const bool lhs_from_rhs = can_deduce_source_pattern(lhs, rhs);
		const bool rhs_from_lhs = can_deduce_source_pattern(rhs, lhs);
		if (lhs_from_rhs == rhs_from_lhs) {
			return 0;
		}
		return lhs_from_rhs ? 1 : -1;
	};

	auto findExistingMaterializedCtor = [&](std::string_view mangled_name) -> const ConstructorDeclarationNode* {
		if (mangled_name.empty()) {
			return nullptr;
		}
		for (const auto& member_func : struct_info.member_functions) {
			if (!member_func.is_constructor) {
				continue;
			}
			const auto& ctor = member_func.function_decl.as<ConstructorDeclarationNode>();
			if (ctor.has_template_parameters() || !ctor.is_materialized()) {
				continue;
			}
			if (ctor.mangled_name() == mangled_name) {
				return &ctor;
			}
		}
		return nullptr;
	};

	bool attached_existing_ctor = false;
	auto attachInstantiatedCtor = [&](const ConstructorDeclarationNode& source_ctor, ASTNode instantiated_node) -> const ConstructorDeclarationNode* {
		if (!instantiated_node.is<ConstructorDeclarationNode>()) {
			return nullptr;
		}
		auto& instantiated_ctor = instantiated_node.as<ConstructorDeclarationNode>();
		if (const ConstructorDeclarationNode* existing_ctor = findExistingMaterializedCtor(instantiated_ctor.mangled_name())) {
			attached_existing_ctor = true;
			return existing_ctor;
		}

		AccessSpecifier ctor_access = AccessSpecifier::Public;
		for (const auto& member_func : struct_info.member_functions) {
			if (!member_func.is_constructor) {
				continue;
			}
			if (member_func.function_decl.raw_pointer() != static_cast<const void*>(&source_ctor)) {
				continue;
			}
			ctor_access = member_func.access;
			break;
		}

		if (auto type_it = getTypesByNameMap().find(instantiated_struct_name);
			type_it != getTypesByNameMap().end()) {
			if (StructTypeInfo* mutable_struct_info = type_it->second->getStructInfo()) {
				mutable_struct_info->addConstructor(instantiated_node, ctor_access);
			}
		}

		if (auto struct_root = lookupLateMaterializedOwningStructRoot(instantiated_struct_name);
			struct_root.has_value() && struct_root->is<StructDeclarationNode>()) {
			auto& struct_decl = struct_root->as<StructDeclarationNode>();
			bool already_present = false;
			for (const auto& member_func : struct_decl.member_functions()) {
				if (!member_func.is_constructor || !member_func.function_declaration.is<ConstructorDeclarationNode>()) {
					continue;
				}
				const auto& existing_ctor = member_func.function_declaration.as<ConstructorDeclarationNode>();
				if (existing_ctor.mangled_name() == instantiated_ctor.mangled_name()) {
					already_present = true;
					break;
				}
			}
			if (!already_present) {
				struct_decl.add_constructor(instantiated_node, ctor_access);
			}
		}

		registerLateMaterializedOwningStructRoot(instantiated_struct_name);
		normalizePendingSemanticRoots();
		return &instantiated_ctor;
	};

	auto select_template_ctor_source = [&](const ConstructorDeclarationNode* preferred_template_ctor) -> const ConstructorDeclarationNode* {
		TemplateAstNodeVector instantiated_matches;
		instantiated_matches.reserve(struct_info.member_functions.size());
		OverloadVector<const ConstructorDeclarationNode*, 4> concrete_matches;
		concrete_matches.reserve(struct_info.member_functions.size());
		OverloadVector<const ConstructorDeclarationNode*, 4> source_template_matches;
		source_template_matches.reserve(struct_info.member_functions.size());
		OverloadVector<const ConstructorDeclarationNode*, 4> template_ctor_candidates;
		template_ctor_candidates.reserve(struct_info.member_functions.size());
		for (const auto& member_func : struct_info.member_functions) {
			if (!member_func.is_constructor) {
				continue;
			}
			const auto& ctor = member_func.function_decl.as<ConstructorDeclarationNode>();
			if (ctor.has_template_parameters()) {
				template_ctor_candidates.push_back(&ctor);
			}
		}

		auto try_materialize_candidate = [&](const ConstructorDeclarationNode& template_ctor) {
			// [temp.deduct.call]/2 and [class.copy.ctor]: before instantiating a
			// constructor template, reject deduced parameters whose reference
			// binding or by-value copy initialization cannot bind the arguments.
			const std::span<const ASTNode> template_parameters = template_ctor.parameter_nodes();
			for (size_t index = 0; index < arg_types.size() && index < template_parameters.size(); ++index) {
				if (!template_parameters[index].is<DeclarationNode>()) {
					continue;
				}
				const TypeSpecifierNode& source_param = template_parameters[index].as<DeclarationNode>().type_specifier_node();
				if (source_param.has_template_parameter_identity() &&
					tryCanonicalCtorTemplateArgumentViable(template_ctor, source_param, arg_types[index]) == false) {
					return;
				}
			}
			auto instantiated = try_instantiate_constructor_template(instantiated_struct_name, template_ctor, arg_types, false);
			if (!instantiated.has_value() || !instantiated->is<ConstructorDeclarationNode>()) {
				return;
			}
			const ConstructorDeclarationNode& concrete_ctor_ref = instantiated->as<ConstructorDeclarationNode>();
			// Only publish specializations that actually match the call. Failed
			// probes must not enter the overload set (they would poison arity
			// fallback and displace later, better specializations).
			if (!matchesConstructorArgumentTypes(concrete_ctor_ref, arg_types)) {
				return;
			}
			instantiated_matches.push_back(*instantiated);
			concrete_matches.push_back(&instantiated_matches.back().as<ConstructorDeclarationNode>());
			source_template_matches.push_back(&template_ctor);
		};

		if (preferred_template_ctor != nullptr) {
			try_materialize_candidate(*preferred_template_ctor);
		}
		for (const ConstructorDeclarationNode* ctor_decl : template_ctor_candidates) {
			if (preferred_template_ctor != nullptr && ctor_decl == preferred_template_ctor) {
				continue;
			}
			try_materialize_candidate(*ctor_decl);
		}
		if (concrete_matches.empty()) {
			return nullptr;
		}
		if (concrete_matches.size() == 1) {
			return source_template_matches.front();
		}
		bool concrete_ctor_is_ambiguous = false;
		const ConstructorDeclarationNode* best_match = selectBestConstructorCandidate(
			std::span<const ConstructorDeclarationNode* const>(concrete_matches.data(), concrete_matches.size()), arg_types,
			std::span<const ConstructorDeclarationNode* const>(source_template_matches.data(), source_template_matches.size()),
			compare_source_patterns, concrete_ctor_is_ambiguous);
		if (concrete_ctor_is_ambiguous) {
			is_ambiguous = true;
			return nullptr;
		}
		for (size_t match_index = 0; match_index < concrete_matches.size(); ++match_index) {
			if (concrete_matches[match_index] == best_match) {
				return source_template_matches[match_index];
			}
		}
		throw InternalError("Selected constructor template specialization is not a materialization candidate");
	};

	auto probe_template_ctor_source = [&](const ConstructorDeclarationNode* preferred_template_ctor) -> const ConstructorDeclarationNode* {
		FrontendContext* context = frontendContext();
		if (context == nullptr) {
			return select_template_ctor_source(preferred_template_ctor);
		}
		// Candidate signatures are probes: their instantiated shape nodes are
		// only needed while choosing the winning source pattern. Roll them back
		// before materializing the selected specialization so failed and losing
		// probes leave no candidate-local AST, declaration, or type state.
		ScopedParserCheckpointDeferral checkpoint_deferral(*this);
		FrontendScratchTransaction transaction = context->beginScratchTransaction();
		ScopedParserCheckpointSuppression checkpoint_suppression(*this);
		const ConstructorDeclarationNode* selected_source = select_template_ctor_source(preferred_template_ctor);
		checkpoint_suppression.suppress();
		transaction.rollback();
		return selected_source;
	};

	auto materialize_selected_source = [&](const ConstructorDeclarationNode* selected_source) -> const ConstructorDeclarationNode* {
		if (selected_source == nullptr) {
			return nullptr;
		}
		auto materialize_body = [&]() -> const ConstructorDeclarationNode* {
			auto materialized = try_instantiate_constructor_template(instantiated_struct_name, *selected_source, arg_types, true);
			if (!materialized.has_value()) {
				return nullptr;
			}
			attached_existing_ctor = false;
			return attachInstantiatedCtor(*selected_source, *materialized);
		};
		FrontendContext* context = frontendContext();
		if (context == nullptr) {
			return materialize_body();
		}
		ScopedParserCheckpointDeferral checkpoint_deferral(*this);
		FrontendScratchTransaction transaction = context->beginScratchTransaction();
		ScopedParserCheckpointSuppression checkpoint_suppression(*this);
		const ConstructorDeclarationNode* result = materialize_body();
		if (result != nullptr && !attached_existing_ctor) {
			checkpoint_suppression.suppress();
			transaction.commit();
		}
		return result;
	};

	if (preferred_ctor != nullptr && !preferred_ctor->has_template_parameters()) {
		// A previously materialized non-template specialization must still
		// convert from the current arguments. Otherwise a stale specialization
		// (e.g. Inner(T*,U) kept with dependent T*) can suppress probing the
		// correct constructor template overload.
		if (!matchesConstructorArgumentTypes(*preferred_ctor, arg_types)) {
			preferred_ctor = nullptr;
		} else if (const ConstructorDeclarationNode* source_template = preferred_ctor->template_specialization_source()) {
			return materialize_selected_source(probe_template_ctor_source(source_template));
		} else {
			return preferred_ctor;
		}
	}
	const ConstructorDeclarationNode* preferred_template_ctor = preferred_ctor != nullptr ? preferred_ctor : nullptr;
	const ConstructorDeclarationNode* selected_source = probe_template_ctor_source(preferred_template_ctor);
	if (selected_source == nullptr) {
		// Instantiation failed or the chosen template ctor doesn't match call arguments.
		// Return nullptr so callers fall back to arity-based resolution instead of
		// forwarding an uninstantiated template constructor.
		return nullptr;
	}
	return materialize_selected_source(selected_source);
}

// Instantiate member function template with explicit template arguments
// Example: obj.convert<int>(42)
std::optional<ASTNode> Parser::try_instantiate_member_function_template_explicit(std::string_view struct_name, std::string_view member_name,
	std::span<const TemplateTypeArg> template_type_args, std::optional<ValueCategory> receiver_value_category) {
	return try_instantiate_member_function_template_explicit_candidate(struct_name, member_name, template_type_args,
		FunctionTemplateInstantiation::Definition, nullptr, receiver_value_category);
}

std::optional<ASTNode> Parser::try_instantiate_member_function_template_explicit_candidate(std::string_view struct_name, std::string_view member_name,
	std::span<const TemplateTypeArg> template_type_args, FunctionTemplateInstantiation instantiation,
	const TemplateFunctionDeclarationNode* selected_template, std::optional<ValueCategory> receiver_value_category) {
	const bool materialize_body = instantiation == FunctionTemplateInstantiation::Definition;
	ScopedInjectedClassOwnerContext owner_context(*this, struct_name);

	// Build the qualified template name using StringBuilder
	StringBuilder qualified_name_sb;
	qualified_name_sb.append(struct_name).append("::").append(member_name);
	StringHandle qualified_name = StringTable::getOrInternStringHandle(qualified_name_sb);
	StringHandle specialization_lookup_name = qualified_name;
	StringHandle struct_name_handle = StringTable::getOrInternStringHandle(struct_name);
	const auto discriminated_instantiation_name = [](StringHandle base_name, const TemplateFunctionDeclarationNode* declaration) {
		if (declaration == nullptr) {
			return base_name;
		}
		// Key instantiation caches by reproducible declaration identity rather than a
		// raw address: overloads that share a TemplateDeclId (same name and function
		// signature) are separated by the declaration's source position.
		const Token& declaration_token = declaration->function_decl_node().decl_node().identifier_token();
		StringBuilder discriminated_name;
		discriminated_name.append(base_name.view())
			.append("$mfp")
			.append(static_cast<uint64_t>(declaration->template_decl_id().value))
			.append("_")
			.append(static_cast<uint64_t>(declaration_token.line()))
			.append("_")
			.append(static_cast<uint64_t>(declaration_token.column()))
			.append("_")
			.append(static_cast<uint64_t>(declaration_token.file_index()));
		return StringTable::getOrInternStringHandle(discriminated_name);
	};
	StringHandle requested_instantiation_name = discriminated_instantiation_name(qualified_name, selected_template);
	auto requested_key = FlashCpp::makeInstantiationKey(requested_instantiation_name, template_type_args);
	if (selected_template != nullptr || !receiver_value_category.has_value()) {
		if (auto existing_inst = gTemplateRegistry.getInstantiation(requested_key); existing_inst.has_value()) {
			if (!materialize_body || (existing_inst->is<FunctionDeclarationNode>() && existing_inst->as<FunctionDeclarationNode>().is_materialized())) {
				return *existing_inst;
			}
		}
	}
	TypeInfo* struct_type_info = nullptr;
	if (auto struct_type_it = getTypesByNameMap().find(struct_name_handle);
		struct_type_it != getTypesByNameMap().end()) {
		struct_type_info = struct_type_it->second;
	}

	auto build_member_lookup_name = [&](std::string_view class_name) {
		StringBuilder lookup_name_sb;
		lookup_name_sb.append(class_name).append("::").append(member_name);
		return StringTable::getOrInternStringHandle(lookup_name_sb.commit());
	};

	// FIRST: Check if we have an explicit specialization for these template arguments
	auto specialization_opt = gTemplateRegistry.lookupSpecialization(
		specialization_lookup_name.view(),
		template_type_args, *this);
	if (!specialization_opt.has_value()) {
		std::string_view qualified_base_class_name;
		if (struct_type_info && struct_type_info->isTemplateInstantiation()) {
			qualified_base_class_name = buildQualifiedNameFromHandle(
				struct_type_info->sourceNamespace(),
				StringTable::getStringView(struct_type_info->baseTemplateName()));
		}
		if (!qualified_base_class_name.empty()) {
			specialization_lookup_name = build_member_lookup_name(qualified_base_class_name);
			specialization_opt = gTemplateRegistry.lookupSpecialization(
				specialization_lookup_name.view(),
				template_type_args, *this);
		}
		if (!specialization_opt.has_value()) {
			std::string_view base_class_name = extractBaseTemplateName(struct_name);
			if (!base_class_name.empty() && base_class_name != qualified_base_class_name) {
				specialization_lookup_name = build_member_lookup_name(base_class_name);
				specialization_opt = gTemplateRegistry.lookupSpecialization(
					specialization_lookup_name.view(),
					template_type_args, *this);
			}
		}
	}
	if (specialization_opt.has_value()) {
		FLASH_LOG(Templates, Debug, "Found explicit specialization for ", specialization_lookup_name.view());
		// We have an explicit specialization - parse its body if needed
		ASTNode& spec_node = *specialization_opt;
		if (spec_node.is<FunctionDeclarationNode>()) {
			FunctionDeclarationNode& spec_func = spec_node.as<FunctionDeclarationNode>();

			// If the specialization has a body position and no definition yet, parse it now
			if (materialize_body && spec_func.has_template_body_position() &&
				spec_func.needs_body_materialization()) {
				FLASH_LOG(Templates, Trace, "Parsing specialization body for ", specialization_lookup_name.view());

				// Look up the struct type index and node for the member function context
				TypeIndex struct_type_index{};
				StructDeclarationNode* struct_node_ptr = nullptr;
				auto struct_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(struct_name));
				if (struct_type_it != getTypesByNameMap().end()) {
					struct_type_index = struct_type_it->second->type_index_;

					// Try to find the struct node in the symbol table
					auto struct_symbol_opt = lookup_symbol(StringTable::getOrInternStringHandle(struct_name));
					if (struct_symbol_opt.has_value() && struct_symbol_opt->is<StructDeclarationNode>()) {
						struct_node_ptr = &struct_symbol_opt->as<StructDeclarationNode>();
					}
				}

				// Save the current position
				SaveHandle saved_pos = save_token_position();

				// Enter a function scope
				gSymbolTable.enter_scope(ScopeType::Function);

				// Set up member function context
				member_function_context_stack_.push_back({
					StringTable::getOrInternStringHandle(struct_name),
					struct_type_index,
					struct_node_ptr,
					nullptr	// local_struct_info - not needed for specialization functions
				});

				// Add parameters to symbol table
				for (const auto& param : spec_func.parameter_nodes()) {
					if (param.is<DeclarationNode>()) {
						const auto& param_decl = param.as<DeclarationNode>();
						gSymbolTable.insert(param_decl.identifier_token().value(), param);
					}
				}

				// Restore to the body position
				restore_lexer_position_only(spec_func.template_body_position());

				// Parse the function body (handles function-try-blocks too)
				auto body_result = parse_function_body();

				// Clean up member function context
				if (!member_function_context_stack_.empty()) {
					member_function_context_stack_.pop_back();
				}

				// Exit the function scope
				gSymbolTable.exit_scope();

				// Restore the original position
				restore_lexer_position_only(saved_pos);

				if (body_result.is_error() || !body_result.node().has_value()) {
					FLASH_LOG(Templates, Error, "Failed to parse specialization body: ", body_result.error_message());
				} else {
					spec_func.set_definition(*body_result.node());
					finalize_function_after_definition(spec_func, true);
					FLASH_LOG(Templates, Trace, "Successfully parsed specialization body");
				}
			}

			const DeclarationNode& spec_decl = spec_func.decl_node();
			std::string_view mangled_name = gTemplateRegistry.mangleTemplateName(member_name, template_type_args);
			Token mangled_token(Token::Type::Identifier, mangled_name,
								spec_decl.identifier_token().line(), spec_decl.identifier_token().column(),
								spec_decl.identifier_token().file_index());
			auto [inst_decl_node, inst_decl_ref] = emplace_node_ref<DeclarationNode>(
				spec_decl.type_node(),
				mangled_token);
			auto [inst_func_node, inst_func_ref] = emplace_node_ref<FunctionDeclarationNode>(
				inst_decl_ref,
				struct_name);
			if (struct_type_info != nullptr) {
				inst_func_ref.set_access_owner_type_index(
					struct_type_info->registeredTypeIndex().withCategory(TypeCategory::Struct));
			}
			copy_function_properties(inst_func_ref, spec_func);
			for (const auto& param : spec_func.parameter_nodes()) {
				inst_func_ref.add_parameter_node(param);
			}
			if (spec_func.has_non_type_template_args()) {
				const std::span<const int64_t> non_type_args = spec_func.non_type_template_args();
				inst_func_ref.set_non_type_template_args(std::vector<int64_t>(non_type_args.begin(), non_type_args.end()));
			}
			if (spec_func.is_materialized()) {
				inst_func_ref.set_definition(*spec_func.get_definition());
				finalize_function_after_definition(inst_func_ref, true);
			} else {
				compute_and_set_mangled_name(inst_func_ref, true);
			}
			if (materialize_body) {
				registerAndNormalizeLateMaterializedTopLevelNode(inst_func_node);
			}
			gTemplateRegistry.registerInstantiation(requested_key, inst_func_node);
			return inst_func_node;
		}
	}

	// Route member template overload discovery through the semantic two-phase lookup request.
	TemplateNameLookupCandidateVector template_candidates =
		lookupMemberFunctionTemplateCandidatesForInstantiation(struct_name, member_name);

	if (template_candidates.empty()) {
		const std::string_view unqualified_owner_name = unqualifiedTypeComponent(struct_name);
		if (!unqualified_owner_name.empty() &&
			unqualified_owner_name != struct_name) {
			template_candidates = lookupMemberFunctionTemplateCandidatesForInstantiation(
				unqualified_owner_name,
				member_name);
		}
	}

	if (template_candidates.empty() && struct_type_info != nullptr &&
		struct_type_info->sourceNamespace().isValid()) {
		const std::string_view qualified_owner_name = buildQualifiedNameFromHandle(
			struct_type_info->sourceNamespace(),
			struct_name);
		if (!qualified_owner_name.empty() &&
			qualified_owner_name != struct_name) {
			template_candidates = lookupMemberFunctionTemplateCandidatesForInstantiation(
				qualified_owner_name,
				member_name);
		}
	}

	if (template_candidates.empty()) {
		return std::nullopt;	 // Not a template
	}
	qualified_name = template_candidates.front().identity.lookup_name;

	struct ExplicitCandidateResult {
		const TemplateFunctionDeclarationNode* declaration = nullptr;
		ASTNode instantiation;
		ConstraintSatisfaction constraint_state = ConstraintSatisfaction::Satisfied;
		bool materialized_before_probe = false;
	};
	std::vector<ExplicitCandidateResult> explicit_candidates;
	const TemplateFunctionDeclarationNode* replay_only_template = nullptr;
	bool pass_materialize_body = materialize_body;
	auto populate_explicit_candidates = [&]() {
		explicit_candidates.clear();
		// Loop over all overloads for SFINAE support
		for (const TemplateNameLookupCandidate& lookup_candidate : template_candidates) {
		const ASTNode& template_node = lookup_candidate.declaration;
		if (!template_node.is<TemplateFunctionDeclarationNode>()) {
			continue;  // Not a function template
		}

		const TemplateFunctionDeclarationNode& template_func = template_node.as<TemplateFunctionDeclarationNode>();
		if (selected_template != nullptr && &template_func != selected_template) {
			continue;
		}
		if (replay_only_template != nullptr && &template_func != replay_only_template) {
			continue;
		}
		FlashCpp::ScopedState guard_required_candidate(active_required_default_candidate_);
		active_required_default_candidate_ = static_cast<const void*>(&template_func);
		const auto& template_params = template_func.template_parameters();
		const FunctionDeclarationNode& func_decl = template_func.function_decl_node();
		if (receiver_value_category.has_value() &&
			((func_decl.function_reference_qualifier() == ReferenceQualifier::LValueReference &&
				*receiver_value_category != ValueCategory::LValue &&
				(!func_decl.is_const_member_function() || func_decl.is_volatile_member_function())) ||
				(func_decl.function_reference_qualifier() == ReferenceQualifier::RValueReference &&
					*receiver_value_category == ValueCategory::LValue))) {
			continue;
		}
		if (template_type_args.size() > template_params.size()) {
			continue;
		}

		// A call with neither explicit template arguments nor call arguments still
		// deduces a trailing function-parameter pack as empty. Run the shared
		// shape-only deduction service for that case so pack binding and arity
		// come from the same authority as ordinary deduced member-template calls.
		bool has_template_parameter_pack = false;
		for (const auto& template_param : template_params) {
			if (template_param.is_variadic()) {
				has_template_parameter_pack = true;
				break;
			}
		}
		const bool deduce_empty_pack = has_template_parameter_pack && template_type_args.empty() && selected_template == nullptr &&
			(current_explicit_call_arg_types_ == nullptr || current_explicit_call_arg_types_->empty());
		if (deduce_empty_pack) {
			// Keep the shape-only deduction candidate in a small nested frame;
			// only its viability verdict is needed in this recursive path.
			const bool viable = [&]() {
				const auto deduction = deduceTemplateCandidateViability(template_params, func_decl, std::span<const TypeSpecifierNode>{}, 0);
				return deduction.has_value();
			}();
			if (!viable) {
				continue;  // required parameters cannot be satisfied without arguments
			}
		}

		TemplateArgumentVector completed_template_args;
		const StringHandle candidate_qualified_name = lookup_candidate.identity.lookup_name;
		for (const auto& arg : template_type_args) {
			completed_template_args.push_back(arg);
		}
		bool has_all_template_args = true;
		for (size_t i = completed_template_args.size(); i < template_params.size(); ++i) {
			const auto& template_param = template_params[i];
			if (deduce_empty_pack && template_param.is_variadic()) {
				continue;  // the empty function-parameter pack deduces no arguments
			}
			if (!tryAppendMemberDefaultTemplateArg(
					template_param,
					template_params,
					gTemplateRegistry.getOuterTemplateBinding(candidate_qualified_name.view()),
					completed_template_args,
					owner_context.ownerTypeIndex())) {
				has_all_template_args = false;
				break;
			}
		}
		if (!has_all_template_args) {
			continue;
		}
		const auto& template_args = completed_template_args;
		const ConstraintSatisfaction constraint_state = memberFunctionTemplateConstraintState(
			template_func, gTemplateRegistry.getOuterTemplateBinding(candidate_qualified_name.view()), template_args);
		const bool constraints_deferred = constraint_state == ConstraintSatisfaction::Unknown && anyTemplateArgIsStructurallyDependent(template_args);
		if (constraint_state == ConstraintSatisfaction::Unsatisfied ||
			(constraint_state == ConstraintSatisfaction::Unknown && !constraints_deferred)) {
			continue;
		}
		// Every explicitly addressed overload must own its instantiation key. Without a
		// per-declaration identity all candidates collapse onto one cache entry and the
		// same body is wrapped in every candidate, hiding a genuine overload tie.
		StringHandle candidate_instantiation_name = discriminated_instantiation_name(candidate_qualified_name, &template_func);
		auto key = selected_template != nullptr ? requested_key : FlashCpp::makeInstantiationKey(candidate_instantiation_name, template_args);

		// Determine call arg types for this explicit call path.  Do this before
		// the cache lookup so we can skip stale cached overloads whose pointer
		// depth doesn't match the current call's arguments.
		const OverloadVector<TypeSpecifierNode, 1> empty_call_arg_types_storage;
		std::span<const TypeSpecifierNode> call_arg_types =
			current_explicit_call_arg_types_ != nullptr
				? *current_explicit_call_arg_types_
				: std::span<const TypeSpecifierNode>(
					empty_call_arg_types_storage.data(),
					empty_call_arg_types_storage.size());

		// Pointer-depth overload pre-filter: reject a candidate whose DECLARED
		// parameter pointer-depth is clearly incompatible with the call arguments.
		// We only apply the directional check "call arg is a pointer but the
		// declared parameter is a value", because the reverse (arg is a null
		// pointer / value, param is a pointer) is still valid in C++ via implicit
		// null-pointer conversion.  This check uses the declared (pre-substitution)
		// parameter types, which already carry the correct pointer depth even for
		// dependent alias parameters (e.g. Apply<U> vs Apply<U>*).
		if (!call_arg_types.empty()) {
			const auto& decl_params = func_decl.parameter_nodes();
			bool incompatible = false;
			for (size_t pi = 0;
				 pi < call_arg_types.size() && pi < decl_params.size();
				 ++pi) {
				const auto& pn = decl_params[pi];
				if (!pn.is<DeclarationNode>()) {
					continue;
				}
				const DeclarationNode& pdecl = pn.as<DeclarationNode>();
				if (pdecl.is_parameter_pack()) {
					break;  // variadic: don't apply the check to pack params
				}
				const TypeSpecifierNode& pts = pdecl.type_specifier_node();
				// Only skip the pointer-depth check when the parameter's BASE TYPE is
				// itself directly one of this member function template's own type
				// parameters (e.g. `pick(U value)` where U is in template_params).
				// In that case the explicit template arg supplies the FULL type
				// (including pointer depth) for U, so the declared pointer_depth of 0
				// is meaningless — `pick<int*>(&v)` with U=int* IS valid.
				//
				// Do NOT skip for complex dependent types like `Apply<U>` or
				// `Provider<T>::Node::Apply<U>`: those have a structurally-known
				// pointer depth in the declaration (e.g. depth 0 for `Apply<U>` vs
				// depth 1 for `Apply<U>*`) that the pre-filter should honour.
				if (typeSpecStillUsesDependentPlaceholder(pts)) {
					// Determine the base type name of the parameter.
					StringHandle base_name = getStructuredTypeName(pts);
					bool is_direct_tparam = false;
					if (base_name.isValid()) {
						for (const auto& tp : template_params) {
							if (tp.nameHandle() == base_name) {
								is_direct_tparam = true;
								break;
							}
						}
					}
					if (is_direct_tparam) {
						continue;  // skip: U could be int*, pointer depth unknown before substitution
					}
				}
				const size_t param_ptr = pts.pointer_depth();
				const size_t arg_ptr   = call_arg_types[pi].pointer_depth();
				if (arg_ptr > 0 && param_ptr == 0) {
					// Call passes a concrete pointer but this overload expects a
					// value: this overload cannot be viable.
					incompatible = true;
					break;
				}
			}
			if (incompatible) {
				continue;
			}
		}

		// Check if we already have this instantiation
		auto existing_inst = gTemplateRegistry.getInstantiation(key);
		if (existing_inst.has_value()) {
			const bool existing_materialized = existing_inst->is<FunctionDeclarationNode>() && existing_inst->as<FunctionDeclarationNode>().is_materialized();
			if (!pass_materialize_body || existing_materialized) {
				explicit_candidates.push_back({&template_func, *existing_inst, constraint_state, existing_materialized});
				continue;
			}
		}

		// SFINAE for trailing return type: always re-parse when trailing position is available
		if (func_decl.has_trailing_return_type_position()) {
			FlashCpp::ScopedState guard_ptb(parsing_template_depth_);
			FlashCpp::ScopedState guard_param_names(currentTemplateParamState());
			FlashCpp::ScopedState guard_sfinae_map(sfinae_type_map_);
			ScopedParserInstantiationContext guard_instantiation_mode(*this, TemplateInstantiationMode::SoftProbe, StringHandle{});
			parsing_template_depth_ = 0;	 // suppress template body context during SFINAE
			clearCurrentTemplateParameters();  // No dependent names during SFINAE
			sfinae_type_map_.clear();

			SaveHandle sfinae_pos = save_token_position();
			restore_lexer_position_only(func_decl.trailing_return_type_position());
			advance();  // consume '->'

			// Register function parameters so they're visible in decltype expressions
			gSymbolTable.enter_scope(ScopeType::Function);
			register_parameters_in_scope(func_decl.parameter_nodes());

			FlashCpp::TemplateParameterScope sfinae_scope;
			// Add inner template params (the member function template's own params, e.g. U)
			registerTypeParamsInScope(template_params, template_args, sfinae_scope, &sfinae_type_map_);
			// Add outer template params (from enclosing class template, e.g. T→int)
			if (const OuterTemplateBinding* sfinae_outer_binding =
					gTemplateRegistry.getOuterTemplateBinding(candidate_qualified_name.view())) {
				registerOuterBindingInScope(*sfinae_outer_binding, sfinae_scope, &sfinae_type_map_);
			}

			auto return_type_result = parse_type_specifier();
			gSymbolTable.exit_scope();
			restore_lexer_position_only(sfinae_pos);
			// guard_ptb, guard_param_names, guard_sfinae_map, and guard_instantiation_mode
			// restore their fields automatically

			if (return_type_result.is_error() || !return_type_result.node().has_value()) {
				continue;  // SFINAE: this overload's return type failed, try next
			}
		}

		// Prefer the declaring owner from inheritance lookup; fall back to deriving
		// the owner from the candidate's qualified name rather than re-using the
		// requested receiver (which may be a derived type, not the declaring base).
		StringHandle derived_owner = getMemberTemplateOwnerName(candidate_qualified_name, &template_node);
		const StringHandle candidate_owner_name =
			lookup_candidate.declaring_owner_name.isValid()
				? lookup_candidate.declaring_owner_name
				: derived_owner.isValid()
				? derived_owner
				: struct_name_handle;
		FLASH_LOG_FORMAT(
			Templates,
			Debug,
			"Trying explicit member template instantiation via owner '{}', lookup '{}'",
			StringTable::getStringView(candidate_owner_name),
			candidate_qualified_name.view());
		auto result = instantiate_member_function_template_core(
			StringTable::getStringView(candidate_owner_name),
			member_name,
			candidate_qualified_name,
			candidate_instantiation_name,
			template_node,
			template_args,
			key,
			call_arg_types,
			pass_materialize_body);
		if (result.has_value()) {
			FLASH_LOG_FORMAT(
				Templates,
				Debug,
				"Explicit member template instantiation succeeded for '{}'",
				candidate_qualified_name.view());
			explicit_candidates.push_back({&template_func, *result, constraint_state, false});
		}
	}

	};
	bool selection_ambiguous_error = false;
	auto select_explicit_winner = [&]() -> std::optional<size_t> {
		selection_ambiguous_error = false;
		// Only proven constraints make an explicit candidate viable. A dependent
		// Unknown outcome is kept so an enclosing requires-expression can observe the
		// declaration, but it cannot outrank a proven candidate or pick a body when
		// several of them remain. A concrete Unknown outcome was already dropped.
		std::vector<ExplicitCandidateResult> proven;
		proven.reserve(explicit_candidates.size());
		for (ExplicitCandidateResult& candidate : explicit_candidates) {
			if (candidate.constraint_state == ConstraintSatisfaction::Satisfied) {
				proven.push_back(std::move(candidate));
			}
		}
		if (!proven.empty()) {
			explicit_candidates = std::move(proven);
		} else if (explicit_candidates.size() > 1 && selected_template == nullptr) {
			return std::nullopt;
		}
		if (explicit_candidates.empty()) {
			return std::nullopt;
		}
		if (explicit_candidates.size() == 1 || selected_template != nullptr || !materialize_body) {
			return size_t{0};
		}
		// Multiple explicit candidates can materialize to different effective
		// parameter types (U vs U* with U=int*). Ordinary overload resolution on the
		// materialized signatures removes the ones the call cannot convert to.
		const std::span<const TypeSpecifierNode> resolution_arg_types =
			current_explicit_call_arg_types_ != nullptr
				? *current_explicit_call_arg_types_
				: std::span<const TypeSpecifierNode>();
		std::vector<ASTNode> resolved_shapes;
		resolved_shapes.reserve(explicit_candidates.size());
		for (const ExplicitCandidateResult& candidate : explicit_candidates) {
			resolved_shapes.push_back(candidate.instantiation);
		}
		const OverloadResolutionResult resolution = resolve_overload_with_argument_nodes(resolved_shapes, resolution_arg_types, std::span<const ASTNode>{});
		if (resolution.has_match && !resolution.is_ambiguous && resolution.selected_overload != nullptr) {
			for (size_t i = 0; i < resolved_shapes.size(); ++i) {
				if (resolution.selected_overload == &resolved_shapes[i]) {
					return i;
				}
			}
		}
		std::vector<const TemplateFunctionDeclarationNode*> declarations;
		declarations.reserve(explicit_candidates.size());
		for (const ExplicitCandidateResult& candidate : explicit_candidates) {
			declarations.push_back(candidate.declaration);
		}
		bool ambiguous = false;
		const std::optional<size_t> ranked = rankConstrainedTemplateDeclarations(declarations, ambiguous);
		if (ambiguous) {
			selection_ambiguous_error = true;
			return std::nullopt;
		}
		return ranked.value_or(size_t{0});
	};
	auto report_explicit_ambiguity = [&]() {
		if (!selection_ambiguous_error || !isHardUseLikeInstantiationMode()) {
			return;
		}
		const std::string message = "Ambiguous member function overload for '" + std::string(member_name) + "'";
		const Token& diagnostic_token = current_explicit_member_token_ != nullptr ? *current_explicit_member_token_ : current_token_;
		throw makeStructuredCompileError(
			context_.diagnostics(), DiagnosticId::AmbiguousMemberFunctionCall, DiagnosticSeverity::Error, lexer_.getSourceLocation(diagnostic_token), message, {});
	};
	FrontendContext* context = frontendContext();
	if (context == nullptr) {
		pass_materialize_body = materialize_body;
		populate_explicit_candidates();
		std::optional<size_t> winner = select_explicit_winner();
		if (!winner.has_value()) {
			report_explicit_ambiguity();
			return std::nullopt;
		}
		return explicit_candidates[*winner].instantiation;
	}
	// Candidate signatures are speculative until overload resolution and
	// constraint ranking select a winner. Materialize only signatures in the
	// rolled-back probe, then replay the selected candidate with the requested
	// materialization outside the probe; nested commits stay provisional until
	// the enclosing publication boundary commits. Required hard-use default
	// template argument publications are replayed outside the probe while all
	// candidate signature, type, and registry state is discarded.
	const TemplateFunctionDeclarationNode* selected_declaration = nullptr;
	std::optional<ASTNode> selected_existing_instantiation;
	{
		const void* selected_owner = nullptr;
		ScopedParserCheckpointDeferral checkpoint_deferral(*this);
		FrontendScratchTransaction transaction = context->beginScratchTransaction();
		ScopedParserCheckpointSuppression checkpoint_suppression(*this);
		pass_materialize_body = false;
		populate_explicit_candidates();
		std::optional<size_t> winner = select_explicit_winner();
		if (winner.has_value()) {
			selected_declaration = explicit_candidates[*winner].declaration;
			selected_owner = static_cast<const void*>(selected_declaration);
			if (explicit_candidates[*winner].materialized_before_probe) {
				selected_existing_instantiation = explicit_candidates[*winner].instantiation;
			}
		}
		discardRequiredDefaultArgReplaysForOwner(selected_owner);
		checkpoint_suppression.suppress();
		transaction.rollback();
	}
	if (selected_existing_instantiation.has_value()) {
		return *selected_existing_instantiation;
	}
	if (selected_declaration == nullptr) {
		report_explicit_ambiguity();
		return std::nullopt;
	}
	replay_only_template = selected_declaration;
	pass_materialize_body = materialize_body;
	populate_explicit_candidates();
	if (explicit_candidates.empty()) {
		return std::nullopt;
	}
	return explicit_candidates.front().instantiation;
}

static TemplateParameterNode cloneNonVariadicTemplateParam(const TemplateParameterNode& param) {
	TemplateParameterNode clone = [&]() {
		switch (param.kind()) {
			case TemplateParameterKind::Type:
				return TemplateParameterNode(param.nameHandle(), param.token());
			case TemplateParameterKind::NonType:
				return TemplateParameterNode(param.nameHandle(), param.type_specifier_node(), param.token());
			case TemplateParameterKind::Template:
				return TemplateParameterNode(param.nameHandle(), param.nested_parameters(), param.token());
		}
		return TemplateParameterNode(param.nameHandle(), param.token());
	}();
	if (param.has_concept_constraint()) {
		clone.set_concept_constraint(param.concept_constraint());
	}
	if (param.has_concept_args()) {
		const std::span<const ASTNode> concept_args = param.concept_args();
		clone.set_concept_args(std::vector<ASTNode>(concept_args.begin(), concept_args.end()));
	}
	if (param.has_default()) {
		clone.set_default_value(param.default_value());
	}
	if (param.has_default_value_position()) {
		clone.set_default_value_position(param.default_value_position());
	}
	clone.set_registered_type_index(param.registered_type_index());
	return clone;
}

void Parser::appendOuterBindingSubstitutionInputs(
	const OuterTemplateBinding& outer_binding,
	TemplateAstNodeVector& out_params,
	TemplateArgumentVector& out_args) {
	if (!outer_binding.params.empty()) {
		for (const auto& outer_param : outer_binding.params) {
			out_params.push_back(outer_param);
		}
		for (const auto& outer_arg : outer_binding.all_args) {
			out_args.push_back(outer_arg);
		}
		return;
	}

	if (outer_binding.param_names.size() != outer_binding.param_args.size()) {
		throw InternalError("Outer template binding parameter state is inconsistent");
	}

	for (size_t i = 0; i < outer_binding.param_names.size(); ++i) {
		StringHandle outer_name = outer_binding.param_names[i];
		const TemplateTypeArg& outer_arg = outer_binding.param_args[i];
		Token outer_token(Token::Type::Identifier, StringTable::getStringView(outer_name), 0, 0, 0);
		if (outer_arg.is_value) {
			auto outer_type_node = emplace_node<TypeSpecifierNode>(
				outer_arg.type_index.withCategory(outer_arg.typeEnum()),
				get_type_size_bits(outer_arg.typeEnum()),
				outer_token,
				CVQualifier::None,
				ReferenceQualifier::None);
			out_params.push_back(
				emplace_node<TemplateParameterNode>(outer_name, outer_type_node.as<TypeSpecifierNode>(), outer_token));
		} else if (outer_arg.is_template_template_arg) {
			out_params.push_back(
				emplace_node<TemplateParameterNode>(outer_name, std::vector<ASTNode>{}, outer_token));
		} else {
			auto outer_param = emplace_node<TemplateParameterNode>(outer_name, outer_token);
			outer_param.as<TemplateParameterNode>().set_registered_type_index(
				outer_arg.type_index.withCategory(outer_arg.typeEnum()));
			out_params.push_back(outer_param);
		}
		out_args.push_back(outer_arg);
	}
}

bool Parser::buildSubstitutionForPackElement(
	StringHandle pack_param_name,
	size_t pack_element_offset,
	const std::unordered_set<StringHandle, StringHash, StringEqual>& dependent_pack_names,
	std::span<const TemplateParameterNode> template_params,
	std::span<const size_t> template_param_arg_starts,
	std::span<const size_t> template_param_arg_counts,
	std::span<const TemplateTypeArg> template_args,
	TemplateAstNodeVector& subst_params,
	TemplateArgumentVector& subst_args) {
	std::optional<std::pair<size_t, size_t>> pack_binding;
	for (size_t i = 0; i < template_params.size(); ++i) {
		const TemplateParameterNode* tparam = &template_params[i];
		if (tparam->is_variadic() && tparam->nameHandle() == pack_param_name) {
			pack_binding = std::pair<size_t, size_t>{
				template_param_arg_starts[i],
				template_param_arg_counts[i]};
			break;
		}
	}
	if (!pack_binding.has_value() || pack_element_offset >= pack_binding->second) {
		return false;
	}
	for (size_t i = 0; i < template_params.size(); ++i) {
		const TemplateParameterNode* tparam = &template_params[i];
		if (tparam->is_variadic()) {
			const bool is_primary = (tparam->nameHandle() == pack_param_name);
			const bool is_co_pack = !is_primary &&
				dependent_pack_names.count(tparam->nameHandle());
			if (is_primary || is_co_pack) {
				size_t pack_index = template_param_arg_starts[i] + pack_element_offset;
				if (pack_index < template_args.size()) {
					subst_params.push_back(ASTNode::emplace_node<TemplateParameterNode>(
						cloneNonVariadicTemplateParam(*tparam)));
					subst_args.push_back(template_args[pack_index]);
				}
			}
			continue;
		}
		if (template_param_arg_starts[i] == SIZE_MAX || template_param_arg_starts[i] >= template_args.size()) {
			continue;
		}
		subst_params.push_back(ASTNode::emplace_node<TemplateParameterNode>(*tparam));
		subst_args.push_back(template_args[template_param_arg_starts[i]]);
	}
	return true;
}

ASTNode Parser::buildMaterializedParamType(
	const TypeSpecifierNode& original_param_type,
	const TemplateAstNodeVector& materialized_template_params,
	const TemplateArgumentVector& materialized_template_args) {
	TemplateParameterVector typed_params;
	typed_params.reserve(materialized_template_params.size());
	for (const ASTNode& param_node : materialized_template_params) {
		if (const TemplateParameterNode* typed_param = tryGetTemplateParameterNode(param_node);
			typed_param != nullptr) {
			typed_params.push_back(*typed_param);
		}
	}

	TypeIndex substituted_type_index = substitute_template_parameter(
		original_param_type,
		typed_params,
		materialized_template_args);
	ASTNode param_type = emplace_node<TypeSpecifierNode>(
		substituted_type_index,
		get_type_size_bits(substituted_type_index.category()),
		original_param_type.token(),
		original_param_type.cv_qualifier(),
		ReferenceQualifier::None);
	TypeSpecifierNode& param_type_ref = param_type.as<TypeSpecifierNode>();
	param_type_ref.set_reference_qualifier(original_param_type.reference_qualifier());
	applyTemplateArgIndirection(
		param_type_ref,
		original_param_type,
		materialized_template_params,
		materialized_template_args,
		/*propagate_reference_qualifier=*/true);
	for (const auto& ptr_level : original_param_type.pointer_levels()) {
		param_type_ref.add_pointer_level(ptr_level.cv_qualifier);
	}
	materializeSubstitutedFunctionTypeMetadata(
		*this,
		param_type_ref,
		original_param_type,
		materialized_template_params,
		materialized_template_args);
	return param_type;
}

std::optional<ASTNode> Parser::instantiate_member_function_template_core(
	std::string_view struct_name, std::string_view member_name,
	StringHandle requested_qualified_name,
	StringHandle qualified_name,
	const ASTNode& template_node,
	std::span<const TemplateTypeArg> template_args,
	const FlashCpp::TemplateInstantiationKey& key,
	std::span<const TypeSpecifierNode> call_arg_types,
	bool materialize_body) {

	// Shared class/function instantiation budget + sticky abort. Member-body
	// replay can nest through SoftProbe without entering try_instantiate_template,
	// so this path must participate in the same circuit breaker.
	TemplateInstantiationAttemptScope attempt_scope(StringTable::getStringView(qualified_name), template_args.size());
	if (!attempt_scope.allowed()) {
		return failTemplateInstantiation(attempt_scope.deny_message(), &key, reinterpret_cast<uintptr_t>(&template_node));
	}

	// Extra stack guard: member-body replay is heavier than a free-function
	// signature probe. Keep a lower local ceiling, but sticky-abort like the
	// shared nesting limit so SoftProbe callers cannot retry forever.
	static size_t s_member_inst_depth = 0;
	static constexpr size_t MAX_MEMBER_INST_DEPTH = 40;
	++s_member_inst_depth;
	struct DepthGuard {
		~DepthGuard() {
			--s_member_inst_depth;
		}
	} depth_guard;
	if (s_member_inst_depth > MAX_MEMBER_INST_DEPTH) {
		std::string_view failure_reason = StringBuilder()
			.append("Max member function template instantiation depth (")
			.append(static_cast<uint64_t>(MAX_MEMBER_INST_DEPTH))
			.append(") exceeded for '")
			.append(qualified_name)
			.append("'. Possible recursive template instantiation.")
			.commit();
		FLASH_LOG(Templates, Error, failure_reason);
		// Trip the shared sticky flag via a deny-style iteration trip by
		// reusing the iteration limit path: mark tripped through a one-shot
		// attempt_scope side channel is unavailable here, so set via helper.
		tripTemplateInstantiationLimit(
			failure_reason);
		return failTemplateInstantiation(failure_reason, &key, reinterpret_cast<uintptr_t>(&template_node));
	}

	const TemplateFunctionDeclarationNode& template_func = template_node.as<TemplateFunctionDeclarationNode>();
	const auto& template_params = template_func.template_parameters();
	const FunctionDeclarationNode& func_decl = template_func.function_decl_node();
	// Defer body materialization only when we are inside a constraint/SFINAE
	// probing context.  In a real (HardUse) instantiation the dependent-looking
	// template args (e.g. a defaulted U = typename wrapper<T>::type where T is
	// already bound to int) will be resolved by the lazy member function
	// substitution path, so suppressing the body here would leave the emitted
	// symbol with an unresolved dependent return type and cause a link error.
	if (materialize_body) {
		const TemplateSubstitutionFailurePolicy failure_policy =
			currentTemplateSubstitutionFailurePolicy();
		if (failure_policy == TemplateSubstitutionFailurePolicy::ShapeOnly ||
			failure_policy == TemplateSubstitutionFailurePolicy::SfinaeProbe) {
			const bool has_dependent_template_arg =
				std::ranges::any_of(template_args, [](const TemplateTypeArg& arg) {
					if (arg.is_dependent ||
						arg.dependent_name.isValid() ||
						arg.dependent_expr.has_value()) {
						return true;
					}
					if (!arg.is_value && arg.type_index.is_valid()) {
						if (const TypeInfo* arg_type_info = tryGetTypeInfo(arg.type_index)) {
							return arg_type_info->isDependentPlaceholder();
						}
					}
					return false;
				});
			if (has_dependent_template_arg) {
				materialize_body = false;
			}
		}
	}
	const StringHandle current_owner_type_name = StringTable::getOrInternStringHandle(struct_name);
	TypeIndex current_owner_type_index{};
	if (const TypeInfo* current_owner_type_info = findTypeByName(current_owner_type_name)) {
		current_owner_type_index =
			current_owner_type_info->registeredTypeIndex().withCategory(TypeCategory::Struct);
	}
	const OuterTemplateBinding* outer_binding =
		gTemplateRegistry.getOuterTemplateBinding(requested_qualified_name.view());
	std::optional<OuterTemplateBinding> synthesized_outer_binding;
	std::optional<OuterTemplateBinding> function_decl_outer_binding;
	if (outer_binding == nullptr) {
		synthesized_outer_binding = buildOuterBindingForOwner(current_owner_type_name);
		if (synthesized_outer_binding.has_value() &&
			(!synthesized_outer_binding->param_args.empty() ||
			 !synthesized_outer_binding->all_args.empty())) {
			outer_binding = &*synthesized_outer_binding;
		}
	}
	if (outer_binding == nullptr && func_decl.has_outer_template_bindings()) {
		function_decl_outer_binding.emplace();
		function_decl_outer_binding->param_names = func_decl.outer_template_param_names();
		for (const auto& arg_info : func_decl.outer_template_args()) {
			TemplateTypeArg arg = toTemplateTypeArg(arg_info);
			function_decl_outer_binding->param_args.push_back(arg);
			function_decl_outer_binding->all_args.push_back(std::move(arg));
		}
		outer_binding = &*function_decl_outer_binding;
	}
	TemplateArgumentVector inline_template_args;
	inline_template_args.reserve(template_args.size());
	for (const TemplateTypeArg& template_arg : template_args) {
		inline_template_args.push_back(template_arg);
	}
	auto deduction_info = buildDeductionMapFromCallArgs(
		template_params,
		func_decl,
		call_arg_types,
		0,
		nullptr);

	// Generate mangled name for the instantiation.  Overloaded member templates
	// can deduce the same template arguments for different declarations, so the
	// instantiation key may carry a "$olN" discriminator.  Mirror that
	// discriminator in the synthetic function identifier to keep the materialized
	// overload bodies and call targets distinct.  Any declaration-identity suffix
	// ("$mfp...") used only for cache keying is stripped so it never reaches the
	// mangled symbol name.
	std::string_view mangle_base_name = member_name;
	std::string_view qualified_name_view = StringTable::getStringView(qualified_name);
	if (size_t identity_discriminator_pos = qualified_name_view.find("$mfp");
		identity_discriminator_pos != std::string_view::npos) {
		qualified_name_view = qualified_name_view.substr(0, identity_discriminator_pos);
	}
	size_t overload_discriminator_pos = qualified_name_view.rfind("$ol");
	if (overload_discriminator_pos != std::string_view::npos) {
		mangle_base_name = StringBuilder()
			.append(member_name)
			.append(qualified_name_view.substr(overload_discriminator_pos))
			.commit();
	}
	std::string_view mangled_name = gTemplateRegistry.mangleTemplateName(mangle_base_name, template_args);

	// Get the original function's declaration
	const DeclarationNode& orig_decl = func_decl.decl_node();

	// Resolved template type: the concrete TypeIndex plus the matching TemplateTypeArg (if any).
	struct ResolvedTemplateType {
		TypeIndex type_index;
		const TemplateTypeArg* arg;	// non-null when the type was resolved via a template parameter
	};

	// Resolves a type against both inner and outer template parameters.
	// TypeIndex already carries the TypeCategory via category(), so only one parameter is needed.
	// Also tracks which inner template parameter index corresponds to each auto parameter
	// so that we know which template argument supplies the concrete type for each auto param.
	size_t auto_param_index = 0;
	auto resolve_template_type = [&](TypeIndex type_index) -> ResolvedTemplateType {
		if (type_index.category() == TypeCategory::Auto) {
			// Abbreviated function template parameter (concept auto / auto):
			// Map this to the corresponding inner template parameter's argument type.
			// Inner template params for auto are named _T0, _T1, etc.
			if (auto_param_index < template_args.size()) {
				const auto& arg = template_args[auto_param_index];
				auto_param_index++;
				return {arg.type_index.withCategory(arg.typeEnum()), &arg};
			}
			return {type_index, nullptr};
		}
		if (type_index.category() == TypeCategory::UserDefined ||
			type_index.category() == TypeCategory::TypeAlias ||
			type_index.category() == TypeCategory::Template) {
			const TypeInfo* ti = tryGetTypeInfo(type_index);
			if (!ti) {
				return {type_index, nullptr};
			}
			std::string_view tn = StringTable::getStringView(ti->name());
			const bool is_dependent_member_type = ti->isDependentMemberType();

			// Check inner template params first
			for (size_t i = 0; i < template_params.size(); ++i) {
				const TemplateParameterNode& tparam = template_params[i];
				if (tparam.name() == tn && i < template_args.size()) {
					return {template_args[i].type_index.withCategory(template_args[i].typeEnum()), &template_args[i]};
				}
			}
			// Check outer template params (e.g., T→int from class template)
			if (outer_binding) {
				for (size_t i = 0; i < outer_binding->param_names.size() && i < outer_binding->param_args.size(); ++i) {
					if (StringTable::getStringView(outer_binding->param_names[i]) == tn) {
						return {outer_binding->param_args[i].type_index.withCategory(outer_binding->param_args[i].typeEnum()), &outer_binding->param_args[i]};
					}
				}

				if (ti->isDependentPlaceholder() &&
					!is_dependent_member_type) {
					if (const auto* dependent_record = ti->dependentQualifiedName();
						dependent_record != nullptr && dependent_record->owner_name.isValid()) {
						for (size_t i = 0;
							 i < outer_binding->param_names.size() &&
							 i < outer_binding->param_args.size();
							 ++i) {
							if (outer_binding->param_names[i] == dependent_record->owner_name) {
								return {
									outer_binding->param_args[i].type_index.withCategory(
										outer_binding->param_args[i].typeEnum()),
									&outer_binding->param_args[i]};
							}
						}
					}
					if (func_decl.has_outer_template_bindings()) {
						const TemplateParamNameVector& outer_param_names =
							func_decl.outer_template_param_names();
						const TemplateArgInfoVector& outer_arg_infos =
							func_decl.outer_template_args();
						if (StringHandle tn_handle = StringTable::getOrInternStringHandle(tn);
							tn_handle.isValid()) {
							if (std::optional<TypeIndex> resolved_outer =
									resolveStampedOuterTemplateBindingType(
										outer_param_names,
										outer_arg_infos,
										tn_handle);
								resolved_outer.has_value()) {
									return {*resolved_outer, nullptr};
							}
						}
						if (auto resolved_outer = resolveDependentPlaceholderFromOuterBindings(
								ti, outer_param_names, outer_arg_infos)) {
							return {*resolved_outer, nullptr};
						}
					}
				}
			}
		}
		if (type_index.category() == TypeCategory::Struct ||
			type_index.category() == TypeCategory::UserDefined) {
			const TypeInfo* ti = tryGetTypeInfo(type_index);
			if (ti && ti->isTemplateInstantiation()) {
				auto concrete_args =
					materializePlaceholderTemplateArgs(*ti, template_params, template_args);

				if (outer_binding) {
					for (auto& concrete_arg : concrete_args) {
						if (!concrete_arg.is_dependent || !concrete_arg.dependent_name.isValid()) {
							continue;
						}

						std::string_view dep_name =
							StringTable::getStringView(concrete_arg.dependent_name);
						for (size_t i = 0;
							 i < outer_binding->param_names.size() &&
							 i < outer_binding->param_args.size();
							 ++i) {
							if (StringTable::getStringView(outer_binding->param_names[i]) ==
								dep_name) {
								concrete_arg = outer_binding->param_args[i];
								break;
							}
						}
					}
				}

				const bool all_resolved =
					!concrete_args.empty() &&
					std::none_of(
						concrete_args.begin(),
						concrete_args.end(),
						[](const TemplateTypeArg& arg) { return arg.is_dependent; });
				if (all_resolved) {
					std::string_view base_template_name =
						StringTable::getStringView(ti->baseTemplateName());
					if (!base_template_name.empty()) {
						auto instance = try_instantiate_class_template(base_template_name, concrete_args, false);
						if (const TypeInfo* concrete = instance.typeInfo()) {
							return {concrete->type_index_.withCategory(TypeCategory::Struct), nullptr};
						}
						std::string_view concrete_name =
							get_instantiated_class_name(base_template_name, concrete_args);
						auto concrete_it = getTypesByNameMap().find(
							StringTable::getOrInternStringHandle(concrete_name));
						if (concrete_it != getTypesByNameMap().end()) {
							return {
								concrete_it->second->type_index_.withCategory(TypeCategory::Struct),
								nullptr};
						}
					}
				}
			}
		}
		return {type_index, nullptr};
	};

	auto merge_alias_target_type_spec = [](TypeSpecifierNode& target, const TypeSpecifierNode& alias_type_spec) {
		if (alias_type_spec.type_index().is_valid()) {
			target.set_type_index(alias_type_spec.type_index().withCategory(alias_type_spec.type()));
		}
		target.set_category(alias_type_spec.type());
		target.add_cv_qualifier(alias_type_spec.cv_qualifier());
		for (const auto& ptr_level : alias_type_spec.pointer_levels()) {
			target.add_pointer_level(ptr_level.cv_qualifier);
		}
		target.set_reference_qualifier(collapseReferenceQualifiers(
			alias_type_spec.reference_qualifier(),
			target.reference_qualifier()));
		if (!target.has_function_signature() && alias_type_spec.has_function_signature()) {
			target.set_function_signature(alias_type_spec.function_signature());
		}
		if (alias_type_spec.is_array()) {
			const std::span<const size_t> target_dimensions = target.array_dimensions();
			TemplateVector<size_t, 4> merged_dimensions;
			merged_dimensions.reserve(
				target_dimensions.size() + alias_type_spec.array_dimensions().size());
			for (size_t dimension : target_dimensions) {
				merged_dimensions.push_back(dimension);
			}
			for (size_t dimension : alias_type_spec.array_dimensions()) {
				merged_dimensions.push_back(dimension);
			}
			target.set_array_dimensions(merged_dimensions);
		}
		if (const int resolved_size_bits = getTypeSpecSizeBits(target); resolved_size_bits > 0) {
			target.set_size_in_bits(resolved_size_bits);
		}
	};
	auto materialize_alias_target_from_instantiation_context =
		[this](const TypeInfo& alias_type_info) -> std::optional<TypeSpecifierNode> {
		const TypeSpecifierNode* alias_type_spec = alias_type_info.aliasTypeSpecifier();
		if (alias_type_spec == nullptr) {
			return std::nullopt;
		}
		const TypeInfo::InstantiationContext* inst_ctx =
			alias_type_info.instantiationContext();
		if (inst_ctx == nullptr) {
			return std::nullopt;
		}

		TemplateParameterVector ctx_params;
		TemplateArgumentVector ctx_args;
		auto append_instantiation_context =
			[&](const auto& self, const TypeInfo::InstantiationContext* current_ctx) -> void {
			if (current_ctx == nullptr) {
				return;
			}
			self(self, current_ctx->parent);
			size_t binding_count = current_ctx->param_names.size();
			if (current_ctx->param_args().size() < binding_count) {
				binding_count = current_ctx->param_args().size();
			}
			for (size_t binding_index = 0; binding_index < binding_count; ++binding_index) {
				ctx_params.push_back(
					rebuildOuterTemplateParameter(
						current_ctx->param_names[binding_index],
						current_ctx->param_args()[binding_index]));
				ctx_args.push_back(
					toTemplateTypeArg(current_ctx->param_args()[binding_index]));
			}
		};
		append_instantiation_context(append_instantiation_context, inst_ctx);
		if (ctx_params.empty() || ctx_args.empty()) {
			return std::nullopt;
		}

		TypeIndex concrete_alias_index = substitute_template_parameter(
			*alias_type_spec,
			std::span<const TemplateParameterNode>(ctx_params.data(), ctx_params.size()),
			std::span<const TemplateTypeArg>(ctx_args.data(), ctx_args.size()));
		if (!concrete_alias_index.is_valid()) {
			return std::nullopt;
		}

		TypeSpecifierNode concrete_alias_spec = *alias_type_spec;
		concrete_alias_spec.set_type_index(concrete_alias_index);
		normalizeSubstitutedTypeSpec(concrete_alias_spec);
		return concrete_alias_spec;
	};
	// Substitute the return type if it's a template parameter. Placeholder
	// auto / decltype(auto) is not a template parameter; substituting its
	// TypeIndex can accidentally bind it to T and freeze the return as the
	// argument type before deduction sees the body.
	const TypeSpecifierNode& return_type_spec = orig_decl.type_specifier_node();
	ASTNode substituted_return_type;
	if (return_type_spec.is_alias_template_specialization()) {
		const auto array_return = trySubstituteArrayAliasReturn(return_type_spec, template_func.template_decl_id(), template_args);
		substituted_return_type = array_return.has_value() ? *array_return
			: substituteTemplateParameters(orig_decl.type_node(), template_params, template_args);
	} else if (isPlaceholderAutoType(return_type_spec.type())) {
		substituted_return_type = emplace_node<TypeSpecifierNode>(return_type_spec);
	} else {
		auto [return_type_index, return_resolved_arg] = resolve_template_type(return_type_spec.type_index());
		return_type_index = resolveDependentMemberPlaceholderFromOwnerArtifact(
			orig_decl.type_node(),
			return_type_spec,
			return_type_index);

		substituted_return_type = rebuildResolvedSubstitutedTypeSpec(return_type_spec, return_type_index, return_resolved_arg,
			MemberTemplateTypeUse::Return);
	}

	Token mangled_token(Token::Type::Identifier, mangled_name,
						orig_decl.identifier_token().line(), orig_decl.identifier_token().column(),
						orig_decl.identifier_token().file_index());

	// Create the new function declaration
	auto [new_func_decl_node, new_func_decl_ref] = emplace_node_ref<DeclarationNode>(substituted_return_type, mangled_token);
	auto [new_func_node, new_func_ref] = emplace_node_ref<FunctionDeclarationNode>(new_func_decl_ref, struct_name);
	auto register_member_instantiation = [&]() {
		gTemplateRegistry.registerInstantiation(key, new_func_node);
	};
	// Stamp the exact owning class identity so access policy can apply to the
	// instantiated member function instead of falling back to no owner.
	if (current_owner_type_index.is_valid()) {
		new_func_ref.set_access_owner_type_index(current_owner_type_index);
	}
	TemplateAstNodeVector instantiated_template_params;
	TemplateArgumentVector instantiated_template_args;
	if (outer_binding != nullptr) {
		appendOuterBindingSubstitutionInputs(
			*outer_binding,
			instantiated_template_params,
			instantiated_template_args);
	}
	for (const auto& template_param : template_params) {
		instantiated_template_params.push_back(
			ASTNode::emplace_node<TemplateParameterNode>(template_param));
	}
	for (const auto& template_arg : template_args) {
		instantiated_template_args.push_back(template_arg);
	}
	setOuterTemplateBindingsFromParams(
		new_func_ref,
		instantiated_template_params,
		instantiated_template_args);

	std::unordered_map<TypeIndex, TemplateTypeArg> default_type_sub_map;
	std::unordered_map<std::string_view, int64_t> default_nontype_sub_map;
	TemplateEnvironment outer_default_environment;
	TemplateEnvironment default_environment;
	if (outer_binding) {
		outer_default_environment = buildTemplateEnvironment(*outer_binding);
	}
	default_environment = buildTemplateEnvironment(
		std::span<const TemplateParameterNode>(template_params.data(), template_params.size()),
		template_args,
		outer_binding ? &outer_default_environment : nullptr);
	auto default_sub_map = buildSubstitutionParamMap(default_environment);
	for (size_t i = 0; i < template_params.size() && i < template_args.size(); ++i) {
		const auto& template_param = template_params[i];
		if (template_param.kind() == TemplateParameterKind::Type && !template_args[i].is_value) {
			auto type_it = getTypesByNameMap().find(template_param.nameHandle());
			if (type_it != getTypesByNameMap().end()) {
				default_type_sub_map[type_it->second->type_index_] = template_args[i];
			} else {
				default_type_sub_map[TypeIndex{getTypeInfoCount() + default_type_sub_map.size() + 1}] = template_args[i];
			}
		}
	}
	for (const auto& [param_name, default_arg] : default_sub_map.param_map) {
		if (default_arg.is_value) {
			default_nontype_sub_map[param_name] = default_arg.value;
			continue;
		}
		auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(param_name));
		if (type_it != getTypesByNameMap().end()) {
			default_type_sub_map[type_it->second->type_index_] = default_arg;
		}
	}

	// Save and reset pack_param_info_ so this instantiation can rebuild its local pack state.
	// ScopeGuard ensures restoration on every exit path, including early returns.
	auto saved_pack_param_info = std::move(pack_param_info_);
	ScopeGuard restore_pack_param_info([&]() {
		pack_param_info_ = std::move(saved_pack_param_info);
	});

	// Helper to extract the type name from a TypeSpecifierNode as a StringHandle.
	// Returns an invalid handle when the type is not a user-defined/alias/template type.
	auto getTypeName = [&](const TypeSpecifierNode& type_spec) -> StringHandle {
		if (type_spec.category() != TypeCategory::UserDefined &&
			type_spec.category() != TypeCategory::TypeAlias &&
			type_spec.category() != TypeCategory::Template) {
			return {};
		}
		StringHandle structured_name = getStructuredTypeName(type_spec);
		if (structured_name.isValid()) {
			return structured_name;
		}
		return type_spec.token().handle();
	};
	std::unordered_map<StringHandle, const TemplateParameterNode*, StringHash, StringEqual> tparam_nodes_by_name;
	for (const auto& template_param_node : template_params) {
		const auto& template_param = template_param_node;
		tparam_nodes_by_name.emplace(template_param.nameHandle(), &template_param);
	}
	TemplateVector<size_t, 8> template_param_arg_starts;
	TemplateVector<size_t, 8> template_param_arg_counts;
	template_param_arg_starts.reserve(template_params.size());
	template_param_arg_counts.reserve(template_params.size());
	for (size_t i = 0; i < template_params.size(); ++i) {
		template_param_arg_starts.push_back(SIZE_MAX);
		template_param_arg_counts.push_back(0);
	}
	{
		size_t template_arg_index = 0;
		for (size_t i = 0; i < template_params.size(); ++i) {
			const TemplateParameterNode& tparam = template_params[i];
			if (tparam.is_variadic()) {
				size_t pack_count = 0;
				if (deduction_info.has_value()) {
					const size_t function_pack_count =
						deduction_info->function_pack_call_arg_end > deduction_info->function_pack_call_arg_start
							? deduction_info->function_pack_call_arg_end - deduction_info->function_pack_call_arg_start
							: 0;
					const bool is_primary = tparam.nameHandle() ==
						deduction_info->function_pack_template_param_name;
					const bool is_co_pack =
						deduction_info->function_pack_dependent_param_names.count(tparam.nameHandle());
					if (is_primary || is_co_pack) {
						pack_count = function_pack_count;
					}
				}
				if (pack_count == 0) {
					size_t remaining_args = template_arg_index < template_args.size()
											 ? template_args.size() - template_arg_index
											 : 0;
					size_t required_after = countRequiredTemplateArgsAfter(
						template_params, i + 1);
					pack_count = remaining_args > required_after
								 ? remaining_args - required_after
								 : 0;
				}
				template_param_arg_starts[i] = template_arg_index;
				template_param_arg_counts[i] = pack_count;
				template_arg_index += pack_count;
				continue;
			}
			if (template_arg_index < template_args.size()) {
				template_param_arg_starts[i] = template_arg_index;
				template_param_arg_counts[i] = 1;
				++template_arg_index;
			}
		}
	}

	// Populate template_param_pack_sizes_ so substituteTemplateParameters can resolve
	// sizeof...(Pack) correctly for member function templates, including unnamed
	// function parameter packs where pack_param_info_ cannot help. Saved/restored
	// around both the body reparse path and the direct AST-substitution fallback so
	// nested instantiations do not observe stale pack metadata.
	auto saved_template_pack_sizes = std::move(template_param_pack_sizes_);
	ScopeGuard restore_template_pack_sizes([&]() {
		template_param_pack_sizes_ = std::move(saved_template_pack_sizes);
	});
	template_param_pack_sizes_.clear();
	for (size_t pi = 0; pi < template_params.size(); ++pi) {
		const auto& tparam = template_params[pi];
		if (tparam.is_variadic() && template_param_arg_starts[pi] != SIZE_MAX) {
			template_param_pack_sizes_.emplace_back(tparam.nameHandle(), template_param_arg_counts[pi]);
		}
	}

	auto getPackParameterName = [&](const TypeSpecifierNode& type_spec,
								   StringHandle& primary_pack_name,
								   std::unordered_set<StringHandle, StringHash, StringEqual>& dependent_pack_names) {
		primary_pack_name = {};
		dependent_pack_names.clear();
		StringHandle type_name_handle = getTypeName(type_spec);
		if (type_name_handle.isValid() && tparam_nodes_by_name.count(type_name_handle)) {
			primary_pack_name = type_name_handle;
			dependent_pack_names.insert(type_name_handle);
		}
		collectDependentTemplateParamNamesFromType(
			type_spec.type_index(),
			tparam_nodes_by_name,
			primary_pack_name,
			dependent_pack_names);
		// Ensure primary_pack_name refers to a variadic parameter. If the first
		// dependent name found is non-variadic (e.g. T in Foo<T, Ts>...), scan
		// the full dependent set to find a variadic one.
		if (primary_pack_name.isValid()) {
			auto it = tparam_nodes_by_name.find(primary_pack_name);
			if (it != tparam_nodes_by_name.end() && !it->second->is_variadic()) {
				for (StringHandle dep : dependent_pack_names) {
					auto dep_it = tparam_nodes_by_name.find(dep);
					if (dep_it != tparam_nodes_by_name.end() && dep_it->second->is_variadic()) {
						primary_pack_name = dep;
						break;
					}
				}
			}
		}
	};
	auto getTemplateParamPackBinding = [&](StringHandle pack_param_name) -> std::optional<std::pair<size_t, size_t>> {
		for (size_t i = 0; i < template_params.size(); ++i) {
			const auto& tparam = template_params[i];
			if (tparam.is_variadic() && tparam.nameHandle() == pack_param_name) {
				return std::pair<size_t, size_t>{
					template_param_arg_starts[i],
					template_param_arg_counts[i]};
			}
		}
		return std::nullopt;
	};


	// Copy parameters while substituting template arguments and expanding variadic packs.
	size_t materialized_param_index = 0;
	for (const auto& param : func_decl.parameter_nodes()) {
		if (param.is<DeclarationNode>()) {
			const DeclarationNode& param_decl = param.as<DeclarationNode>();
			const TypeSpecifierNode& param_type_spec = param_decl.type_specifier_node();

			// Expand true function-parameter packs (including wrapped nested element
			// types such as Wrap<Box<Ts>>...). Pack-ness comes only from the declarator
			// `...` flag; a non-pack parameter whose type merely mentions a pack inside
			// a template-id (e.g. const Node<U, Others...>&) stays a single parameter.
			// Once detected, getPackParameterName binds which variadic template param
			// drives per-element substitution for wrapped packs.
			bool handled_as_pack = false;
			bool is_pack_param = isTemplateFunctionParameterPack(param_decl);

			if (is_pack_param) {
				StringHandle primary_pack_name;
				std::unordered_set<StringHandle, StringHash, StringEqual> dependent_pack_names;
				getPackParameterName(
					param_type_spec,
					primary_pack_name,
					dependent_pack_names);
				auto pack_binding = getTemplateParamPackBinding(primary_pack_name);
				if (pack_binding.has_value()) {
					std::string_view orig_name = param_decl.identifier_token().value();
					for (size_t pi = 0; pi < pack_binding->second; ++pi) {
						TemplateAstNodeVector subst_params;
						TemplateArgumentVector subst_args;
						if (!buildSubstitutionForPackElement(
								primary_pack_name,
								pi,
								dependent_pack_names,
								std::span<const TemplateParameterNode>(template_params.data(), template_params.size()),
								template_param_arg_starts,
								template_param_arg_counts,
								template_args,
								subst_params,
								subst_args)) {
							continue;
						}

						ASTNode param_type = buildMaterializedParamType(
							param_type_spec,
							subst_params,
							subst_args);

						StringBuilder name_builder;
						name_builder.append(orig_name).append('_').append(pi);
						Token elem_token(Token::Type::Identifier, name_builder.commit(),
										 param_decl.identifier_token().line(),
										 param_decl.identifier_token().column(),
										 param_decl.identifier_token().file_index());
						new_func_ref.add_parameter_node(emplace_node<DeclarationNode>(param_type, elem_token));
					}
					pack_param_info_.push_back({orig_name, materialized_param_index, pack_binding->second});
					materialized_param_index += pack_binding->second;
					handled_as_pack = true;
				}
			}
			if (handled_as_pack)
				continue;

			// Resolve the template parameter type (to get function_signature if available)
			ASTNode original_param_type_node = param_decl.type_node();
			auto [param_type_index, resolved_arg] = resolve_template_type(param_type_spec.type_index());
			param_type_index = resolveDependentMemberPlaceholderFromOwnerArtifact(
				original_param_type_node,
				param_type_spec,
				param_type_index);
			const TypeInfo* original_param_type_info =
				tryGetTypeInfo(param_type_spec.type_index());
			if (func_decl.has_outer_template_bindings() &&
				!(original_param_type_info != nullptr &&
				  original_param_type_info->isDependentMemberType())) {
				if (auto resolved_outer = resolveDependentPlaceholderFromOuterBindings(
						original_param_type_info,
						func_decl.outer_template_param_names(),
						func_decl.outer_template_args())) {
					param_type_index = *resolved_outer;
				}
			}
			TemplateParameterVector member_template_resolution_params;
			TemplateArgumentVector member_template_resolution_args;
			if (func_decl.has_outer_template_bindings()) {
				for (size_t outer_index = 0;
					 outer_index < func_decl.outer_template_param_names().size() &&
					 outer_index < func_decl.outer_template_args().size();
					 ++outer_index) {
					member_template_resolution_params.push_back(
						rebuildOuterTemplateParameter(
							func_decl.outer_template_param_names()[outer_index],
							func_decl.outer_template_args()[outer_index]));
					member_template_resolution_args.push_back(
						toTemplateTypeArg(func_decl.outer_template_args()[outer_index]));
				}
			}
			for (const auto& template_param : template_params) {
				member_template_resolution_params.push_back(template_param);
			}
			for (const auto& template_arg : template_args) {
				member_template_resolution_args.push_back(template_arg);
			}
			const TypeInfo* semantic_param_type_info = original_param_type_info;
			if (semantic_param_type_info != nullptr &&
				(!semantic_param_type_info->isDependentMemberType() ||
				 !semantic_param_type_info->hasDependentQualifiedName()) &&
				param_type_spec.type_index().is_valid()) {
				ResolvedAliasTypeInfo resolved_param_alias =
					resolveAliasTypeInfo(param_type_spec.type_index());
				if (resolved_param_alias.terminal_type_info != nullptr) {
					semantic_param_type_info = resolved_param_alias.terminal_type_info;
				}
			}
			if (semantic_param_type_info != nullptr &&
				semantic_param_type_info->isDependentMemberType() &&
				semantic_param_type_info->hasDependentQualifiedName()) {
				if (const TypeInfo* resolved_dependent_param_type =
						resolveDependentMemberTypeSemantic(
							*semantic_param_type_info,
							member_template_resolution_params,
							member_template_resolution_args,
							current_owner_type_name);
					resolved_dependent_param_type != nullptr) {
					param_type_index =
						resolved_dependent_param_type->registeredTypeIndex().withCategory(
							resolved_dependent_param_type->typeEnum());
				}
			}
			ASTNode resolved_original_dependent_param_type;
			bool resolved_original_dependent_alias = false;
			if (semantic_param_type_info != nullptr &&
				semantic_param_type_info->isDependentMemberType() &&
				semantic_param_type_info->hasDependentQualifiedName()) {
				resolved_original_dependent_param_type =
					emplace_node<TypeSpecifierNode>(param_type_spec);
				if (resolveDependentMemberAlias(
						resolved_original_dependent_param_type,
						member_template_resolution_params,
						member_template_resolution_args) ==
					DependentAliasResolutionStatus::Resolved) {
					param_type_index =
						resolved_original_dependent_param_type
							.as<TypeSpecifierNode>()
							.type_index();
					resolved_original_dependent_alias = true;
				}
			}
			if (!resolved_original_dependent_alias) {
				param_type_index = resolveDependentMemberTemplateSubstitutionArtifacts(
					*this,
					&original_param_type_node,
					param_type_spec,
					member_template_resolution_params,
					member_template_resolution_args,
					param_type_index,
					true,
					true,
					true);
			}

			// Create the substituted parameter type specifier
			auto substituted_param_type = rebuildResolvedSubstitutedTypeSpec(param_type_spec, param_type_index, resolved_arg,
				MemberTemplateTypeUse::Parameter);
			if (resolved_original_dependent_alias) {
				substituted_param_type = resolved_original_dependent_param_type;
			}

			auto& substituted_param_type_spec = substituted_param_type.as<TypeSpecifierNode>();
			auto alias_type_spec_still_uses_active_template_param =
				[&](const TypeSpecifierNode& alias_type_spec) {
					if (typeSpecStillUsesDependentPlaceholder(alias_type_spec)) {
						return true;
					}
					StringHandle alias_type_name{};
					if (alias_type_spec.type_index().is_valid()) {
						if (const TypeInfo* alias_type_info =
								tryGetTypeInfo(alias_type_spec.type_index())) {
							alias_type_name = alias_type_info->name();
						}
					}
					if (!alias_type_name.isValid()) {
						alias_type_name = alias_type_spec.token().handle();
					}
					if (!alias_type_name.isValid()) {
						return false;
					}
					for (const TemplateParameterNode& active_template_param :
						 member_template_resolution_params) {
						if (active_template_param.nameHandle() == alias_type_name) {
							return true;
						}
					}
					return false;
				};
			if (const TypeInfo* param_type_info = tryGetTypeInfo(param_type_index);
				param_type_info != nullptr &&
				param_type_info->isTypeAlias()) {
				if (std::optional<TypeSpecifierNode> concrete_alias_type_spec =
						materialize_alias_target_from_instantiation_context(
							*param_type_info);
					concrete_alias_type_spec.has_value()) {
					merge_alias_target_type_spec(
						substituted_param_type_spec,
						*concrete_alias_type_spec);
				} else if (original_param_type_info != nullptr) {
					if (std::optional<TypeSpecifierNode> original_concrete_alias_type_spec =
							materialize_alias_target_from_instantiation_context(
								*original_param_type_info);
						original_concrete_alias_type_spec.has_value()) {
						merge_alias_target_type_spec(
							substituted_param_type_spec,
							*original_concrete_alias_type_spec);
					} else if (const TypeSpecifierNode* alias_type_spec = param_type_info->aliasTypeSpecifier();
						alias_type_spec != nullptr &&
						!alias_type_spec_still_uses_active_template_param(*alias_type_spec)) {
						merge_alias_target_type_spec(
							substituted_param_type_spec,
							*alias_type_spec);
					}
				} else if (const TypeSpecifierNode* alias_type_spec = param_type_info->aliasTypeSpecifier();
					alias_type_spec != nullptr &&
					!alias_type_spec_still_uses_active_template_param(*alias_type_spec)) {
					merge_alias_target_type_spec(
						substituted_param_type_spec,
						*alias_type_spec);
				}
			}
			normalizeSubstitutedTypeSpec(substituted_param_type_spec);
			if (semantic_param_type_info != nullptr &&
				semantic_param_type_info->isDependentMemberType() &&
				semantic_param_type_info->hasDependentQualifiedName()) {
				TypeIndex normalized_param_type_index = substituted_param_type_spec.type_index();
				const TypeInfo* normalized_param_type_info =
					normalized_param_type_index.is_valid()
						? tryGetTypeInfo(normalized_param_type_index)
						: nullptr;
				if (normalized_param_type_info != nullptr) {
					TypeSpecifierNode rebuilt_param_type_spec = buildSubstitutedTypeSpecifier(
						*this,
						param_type_spec,
						param_decl.type_node(),
						param_decl.identifier_token(),
						member_template_resolution_params,
						member_template_resolution_args,
						[this](const ASTNode& node, const auto& params, const auto& args) {
							return substituteTemplateParameters(node, params, args);
						},
						[this](const TypeSpecifierNode& type_spec, const auto& params, const auto& args) {
							return substitute_template_parameter(type_spec, params, args);
						},
						nullptr,
						TypeIndex{},
						TypeIndex{},
						false,
						true);
					ASTNode rebuilt_param_type = emplace_node<TypeSpecifierNode>(rebuilt_param_type_spec);
					if (resolveDependentMemberAlias(
							rebuilt_param_type,
							member_template_resolution_params,
							member_template_resolution_args) ==
						DependentAliasResolutionStatus::Resolved) {
						normalizeSubstitutedTypeSpec(rebuilt_param_type.as<TypeSpecifierNode>());
						substituted_param_type = rebuilt_param_type;
					}
				}
			}
			if (semantic_param_type_info != nullptr &&
				semantic_param_type_info->isDependentMemberType() &&
				semantic_param_type_info->hasDependentQualifiedName()) {
				auto has_member_template_segment =
					[](const TypeInfo* type_info) {
						if (type_info == nullptr) {
							return false;
						}
						const TypeInfo::DependentQualifiedNameRecord* dependent_record =
							type_info->hasDependentQualifiedName()
								? type_info->dependentQualifiedName()
								: nullptr;
						if (dependent_record == nullptr) {
							ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(
								type_info->registeredTypeIndex().withCategory(
									type_info->typeEnum()));
							if (resolved_alias.terminal_type_info != nullptr &&
								resolved_alias.terminal_type_info->hasDependentQualifiedName()) {
								dependent_record =
									resolved_alias.terminal_type_info->dependentQualifiedName();
							}
						}
						if (dependent_record == nullptr) {
							return false;
						}
						return std::ranges::any_of(
							dependent_record->member_chain,
							[](const auto& member) { return member.has_template_arguments; });
					};
				if (!has_member_template_segment(semantic_param_type_info)) {
					ASTNode concretized_param_type =
						emplace_node<TypeSpecifierNode>(substituted_param_type.as<TypeSpecifierNode>());
					if (resolveDependentMemberAlias(
							concretized_param_type,
							member_template_resolution_params,
							member_template_resolution_args) ==
						DependentAliasResolutionStatus::Resolved) {
						normalizeSubstitutedTypeSpec(
							concretized_param_type.as<TypeSpecifierNode>());
						substituted_param_type = concretized_param_type;
					}
				}
			}

			// Create the new parameter declaration
			auto new_param_decl = emplace_node<DeclarationNode>(substituted_param_type, param_decl.identifier_token());
			new_param_decl.as<DeclarationNode>().copyMetadataFrom(param_decl);
			if (param_decl.has_default_value()) {
				ExpressionSubstitutor substitutor(default_environment, *this);
				ASTNode substituted_default = substitutor.substitute(param_decl.default_value());
				if (substituted_default.is<ExpressionNode>() &&
					std::holds_alternative<ConstructorCallNode>(substituted_default.as<ExpressionNode>())) {
					substituted_default = substitute_template_params_in_expression(
						substituted_default, default_type_sub_map, default_nontype_sub_map, StringHandle{});
				}
				new_param_decl.as<DeclarationNode>().set_default_value(substituted_default);
			}
			applySubstitutedFunctionParameterArrayBounds(
				new_param_decl.as<DeclarationNode>(),
				template_params,
				inline_template_args);
			new_func_ref.add_parameter_node(new_param_decl);
			++materialized_param_index;
		}
	}

	copy_function_properties(new_func_ref, func_decl);
	materializeInstantiatedFunctionExplicit(new_func_ref, func_decl, template_params, inline_template_args);
	if (func_decl.has_noexcept_expression()) {
		ASTNode substituted_noexcept = substituteTemplateParameters(
			func_decl.noexcept_expression()->node(),
			template_params,
			inline_template_args,
			current_owner_type_index,
			!func_decl.is_static());
		if (func_decl.has_outer_template_bindings()) {
			TemplateParamNameVector outer_param_names;
			TemplateArgInfoVector outer_arg_infos;
			outer_param_names = func_decl.outer_template_param_names();
			outer_arg_infos = func_decl.outer_template_args();
			TemplateParameterVector typed_outer_params;
			typed_outer_params.reserve(outer_param_names.size());
			TemplateArgumentVector outer_args;
			outer_args.reserve(outer_arg_infos.size());
			for (size_t i = 0; i < outer_param_names.size() && i < outer_arg_infos.size(); ++i) {
				Token outer_token(Token::Type::Identifier, StringTable::getStringView(outer_param_names[i]), 0, 0, 0);
				TemplateParameterNode outer_param(outer_param_names[i], outer_token);
				typed_outer_params.push_back(outer_param);
				outer_args.push_back(toTemplateTypeArg(outer_arg_infos[i]));
			}
			substituted_noexcept = substituteTemplateParameters(
				substituted_noexcept,
				typed_outer_params,
				outer_args,
				current_owner_type_index,
				!func_decl.is_static());
		}
		if (outer_binding != nullptr) {
			TemplateParameterVector typed_outer_params;
			typed_outer_params.reserve(outer_binding->param_names.size());
			TemplateArgumentVector outer_args;
			outer_args.reserve(outer_binding->param_args.size());
			for (size_t i = 0;
				 i < outer_binding->param_names.size() &&
				 i < outer_binding->param_args.size();
				 ++i) {
				Token outer_token(
					Token::Type::Identifier,
					StringTable::getStringView(outer_binding->param_names[i]),
					0,
					0,
					0);
				typed_outer_params.push_back(
					TemplateParameterNode(outer_binding->param_names[i], outer_token));
				outer_args.push_back(outer_binding->param_args[i]);
			}
			substituted_noexcept = substituteTemplateParameters(
				substituted_noexcept,
				typed_outer_params,
				outer_args,
				current_owner_type_index,
				!func_decl.is_static());
		}
		new_func_ref.set_noexcept_expression(ExpressionHandle(substituted_noexcept));
		FunctionSignature exception_specification;
		exception_specification.is_noexcept = func_decl.is_noexcept();
		exception_specification.noexcept_expression = *new_func_ref.noexcept_expression();
		foldInstantiatedNoexceptSpecification(
			exception_specification,
			template_params,
			inline_template_args);
		new_func_ref.set_noexcept(exception_specification.is_noexcept);
		if (exception_specification.noexcept_expression.has_value()) {
			new_func_ref.set_noexcept_expression(
				*exception_specification.noexcept_expression);
		} else {
			new_func_ref.clear_noexcept_expression();
		}
	}

	auto orig_body = func_decl.get_definition();
	if (!materialize_body) {
		compute_and_set_mangled_name(new_func_ref);
		register_member_instantiation();
		return new_func_node;
	}

	auto finalize_member_template_name = [&]() {
		if (new_func_ref.is_materialized()) {
			finalize_function_signature_after_definition(new_func_ref);
		}
		if (!functionHasUnresolvedPlaceholderSignature(new_func_ref)) {
			NameMangling::trySetFunctionTemplateInstantiationName(template_func, new_func_ref, template_args);
		}
		compute_and_set_mangled_name(new_func_ref);
	};

	// Check if the template has a body position stored
	if (!func_decl.has_template_body_position()) {
		if (orig_body.has_value()) {
			ASTNode substituted_body = substituteTemplateParameters(
				*orig_body,
				template_params,
				inline_template_args,
				current_owner_type_index,
				!func_decl.is_static());
			if (func_decl.has_outer_template_bindings()) {
				TemplateParamNameVector outer_param_names;
				TemplateArgInfoVector outer_arg_infos;
				outer_param_names = func_decl.outer_template_param_names();
				outer_arg_infos = func_decl.outer_template_args();
				TemplateParameterVector typed_outer_params;
				typed_outer_params.reserve(outer_param_names.size());
				TemplateArgumentVector outer_args;
				outer_args.reserve(outer_arg_infos.size());
				for (size_t i = 0; i < outer_param_names.size() && i < outer_arg_infos.size(); ++i) {
					Token outer_token(Token::Type::Identifier, StringTable::getStringView(outer_param_names[i]), 0, 0, 0);
					TemplateParameterNode outer_param(outer_param_names[i], outer_token);
					typed_outer_params.push_back(outer_param);
					outer_args.push_back(toTemplateTypeArg(outer_arg_infos[i]));
				}
				substituted_body = substituteTemplateParameters(
					substituted_body,
					typed_outer_params,
					outer_args,
					current_owner_type_index,
					!func_decl.is_static());
			}
			if (outer_binding != nullptr) {
				TemplateParameterVector typed_outer_params;
				typed_outer_params.reserve(outer_binding->param_names.size());
				TemplateArgumentVector outer_args;
				outer_args.reserve(outer_binding->param_args.size());
				for (size_t i = 0;
					 i < outer_binding->param_names.size() &&
					 i < outer_binding->param_args.size();
					 ++i) {
					Token outer_token(
						Token::Type::Identifier,
						StringTable::getStringView(outer_binding->param_names[i]),
						0,
						0,
						0);
					typed_outer_params.push_back(
						TemplateParameterNode(outer_binding->param_names[i], outer_token));
					outer_args.push_back(outer_binding->param_args[i]);
				}
				substituted_body = substituteTemplateParameters(
					substituted_body,
					typed_outer_params,
					outer_args,
					current_owner_type_index,
					!func_decl.is_static());
			}
			new_func_ref.set_definition(substituted_body);
		}
		finalize_member_template_name();
		registerAndNormalizeLateMaterializedTopLevelNode(new_func_node);
		register_member_instantiation();
		return new_func_node;
	}

	// Install the lexical template bindings before re-parsing the saved body.
	FlashCpp::TemplateParameterScope template_scope;
	TemplateParamNameVector param_names;
	const auto body_parameters = out_of_line_member_template_body_parameters_.find(func_decl.template_body_position());
	const bool has_definition_parameters = body_parameters != out_of_line_member_template_body_parameters_.end();
	std::span<const TemplateParameterNode> body_template_params = template_params;
	if (has_definition_parameters) {
		const auto& [enclosing_names, function_parameters] = body_parameters->second;
		if (enclosing_names.size() != outer_default_environment.bindings.size() || function_parameters.size() != template_params.size()) {
			throw InternalError("Out-of-line member template body bindings do not match its declaration");
		}
		// The groups hold the concrete class arguments in declaration order.
		// Replace the spellings by position, including when two names are exchanged.
		for (size_t i = 0; i < enclosing_names.size(); ++i) {
			outer_default_environment.bindings[i].name = enclosing_names[i];
		}
		body_template_params = function_parameters;
	}
	TemplateEnvironment substitution_environment = buildTemplateEnvironment(body_template_params, template_args,
		outer_binding ? &outer_default_environment : nullptr);
	FlashCpp::ScopedState body_environment_guard(current_grouped_template_environment_, has_definition_parameters);
	if (has_definition_parameters) {
		current_grouped_template_environment_ = &substitution_environment;
		registerTypeParamsInScope(substitution_environment, template_scope);
		const auto& enclosing_names = body_parameters->second.enclosing_parameter_names;
		for (StringHandle name : enclosing_names) {
			param_names.push_back(name);
		}
		template_param_pack_sizes_.clear();
		for (const TemplateBinding& binding : substitution_environment.bindings) {
			param_names.push_back(binding.name);
			if (binding.is_pack) {
				template_param_pack_sizes_.emplace_back(binding.name, binding.args.size());
			}
		}
	} else {
		for (const TemplateParameterNode& parameter : template_params) {
			param_names.push_back(parameter.nameHandle());
		}
		registerTypeParamsInScope(template_params, template_args, template_scope);

		if (func_decl.has_outer_template_bindings()) {
			const TemplateParamNameVector outer_param_names = func_decl.outer_template_param_names();
			const TemplateArgInfoVector outer_arg_infos = func_decl.outer_template_args();
			const TemplateArgumentVector outer_args = toTemplateTypeArgList(outer_arg_infos);
			registerTypeParamsInScope(outer_param_names, outer_args, template_scope);
			param_names.insert(param_names.end(), outer_param_names.begin(), outer_param_names.end());
		}
		if (outer_binding != nullptr) {
			// The registry can supply concrete arguments for a partial specialization.
			registerOuterBindingInScope(*outer_binding, template_scope, nullptr);
			param_names.insert(param_names.end(), outer_binding->param_names.begin(), outer_binding->param_names.end());
		}
	}

	// Save current position
	SaveHandle current_pos = save_token_position();

	// Restore to the function body start (lexer only - keep AST nodes from previous instantiations)
	restore_lexer_position_only(func_decl.template_body_position());

	// Look up the struct type info
	auto struct_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(struct_name));
	if (struct_type_it == getTypesByNameMap().end()) {
		FLASH_LOG(Templates, Trace, "Struct type not found: ", struct_name);
		restore_token_position(current_pos);
		return std::nullopt;
	}

	const TypeInfo* struct_type_info = struct_type_it->second;
	TypeIndex struct_type_index = struct_type_info->type_index_;

	// Set up parsing context for the member function
	gSymbolTable.enter_scope(ScopeType::Function);
	FlashCpp::ScopedState guard_current_function(current_function_);
	current_function_ = &new_func_ref;

	// Find the struct node
	StructDeclarationNode* struct_node_ptr = nullptr;
	for (auto& node : ast_nodes_) {
		if (node.is<StructDeclarationNode>()) {
			auto& sn = node.as<StructDeclarationNode>();
			if (sn.name() == struct_name) {
				struct_node_ptr = &sn;
				break;
			}
		}
	}

	member_function_context_stack_.push_back({
		StringTable::getOrInternStringHandle(struct_name),
		struct_type_index,
		struct_node_ptr,
		nullptr	// local_struct_info - not needed for out-of-class member function definitions
	});

	// Add 'this' pointer to symbol table with pointee cv from the enclosing
	// member function so const-method bodies rank const overloads correctly.
	auto [this_type_node, this_type_ref] = emplace_node_ref<TypeSpecifierNode>(
		struct_type_index.withCategory(TypeCategory::Struct),
		64,	// Pointer size
		Token(),
		currentMemberFunctionThisCv(),
		ReferenceQualifier::None);
	this_type_ref.add_pointer_level(CVQualifier::None);

	Token this_token(Token::Type::Keyword, "this"sv, 0, 0, 0);
	auto this_decl = emplace_node<DeclarationNode>(this_type_node, this_token);
	gSymbolTable.insert("this"sv, this_decl);

	// Add parameters to symbol table
	for (const auto& param : new_func_ref.parameter_nodes()) {
		if (param.is<DeclarationNode>()) {
			const auto& param_decl = param.as<DeclarationNode>();
			gSymbolTable.insert(param_decl.identifier_token().value(), param);
		}
	}

	// Push class template pack info so sizeof...() from the enclosing class template
	// can be resolved during member function template body parsing.
	// E.g., sizeof...(_Elements) inside a member function template of tuple<int, float>.
	ClassTemplatePackGuard member_pack_guard(class_template_pack_stack_);
	{
		auto pack_it = class_template_pack_registry_.find(StringTable::getOrInternStringHandle(struct_name));
		if (pack_it != class_template_pack_registry_.end()) {
			member_pack_guard.push(pack_it->second);
		}
	}

	// Set up template parameter substitutions for body parsing so that non-type
	// parameters (e.g., N in "return N;") are resolved during parse_function_body().
	// This mirrors the setup performed by try_instantiate_single_template and
	// try_instantiate_template_explicit for free function templates.
	{
		FlashCpp::ScopedState guard_subs(template_param_substitutions_);
		populateTemplateParamSubstitutions(template_param_substitutions_, substitution_environment);

		// Phase 1 two-phase lookup (C++20 [temp.res]/9): record the template body's
		// opening-brace line so non-dependent calls inside the body use definition-time
		// lookup rather than point-of-instantiation lookup.  This mirrors the identical
		// setup in try_instantiate_single_template (Parser_Templates_Inst_Deduction.cpp).
		//
		// Reset unconditionally so stale state from a previous instantiation cannot
		// leak into this one — even when body_position is invalid or has no saved token.
		phase1_cutoff_line_ = 0;
		phase1_cutoff_file_idx_ = SIZE_MAX;
		phase1_violation_token_.reset();
		{
			SaveHandle body_position = func_decl.template_body_position();
			if (body_position < saved_tokens_.size() && saved_tokens_[body_position].has_value()) {
				const SavedToken& saved_token = *saved_tokens_[body_position];
				phase1_cutoff_line_ = saved_token.current_token_.line();
				phase1_cutoff_file_idx_ = saved_token.current_token_.file_index();
			}
			// If body_position is invalid or has no saved token (e.g. the template was
			// defined in a context where tokens were not saved), phase1_cutoff_line_
			// remains 0, is_valid() will return false below, and the context will not
			// be installed -- parsing proceeds without phase-1 cutoff for this body.
		}
		TemplateDefinitionLookupContext definition_lookup_context;
		// Prefer the pre-captured definition context stored at parse time (out-of-line
		// nested member function templates).  Fall back to rebuilding from the body
		// token's file/line when no pre-captured context is available.
		if (func_decl.has_definition_lookup_context()) {
			definition_lookup_context = func_decl.definition_lookup_context();
			// Keep the instantiation name current — it is not stored on the node.
			if (!definition_lookup_context.current_instantiation_name.isValid()) {
				definition_lookup_context.current_instantiation_name =
					StringTable::getOrInternStringHandle(struct_name);
			}
		} else {
			definition_lookup_context.setDefinitionLocation(
				SourceLocation::fromParts(
					phase1_cutoff_line_,
					0,
					phase1_cutoff_file_idx_));
			definition_lookup_context.definition_namespace = gSymbolTable.get_current_namespace_handle();
			definition_lookup_context.current_instantiation_name =
				StringTable::getOrInternStringHandle(struct_name);
		}
		ScopedDefinitionLookupContext ctx_scope(
			current_template_definition_lookup_context_,
			definition_lookup_context.is_valid() ? &definition_lookup_context : nullptr);

		// Push the definition namespace (e.g. namespace A for A::Box<T>::scale) so that
		// unqualified names declared in that namespace (e.g. A::helper) are visible during
		// body replay.  The guard is a no-op for global or invalid namespace handles.
		FlashCpp::SymbolTableNamespaceScope definition_ns_scope(definition_lookup_context.definition_namespace);

		// Parse the function body
		{
			FlashCpp::ScopedState guard_param_names(currentTemplateParamState());
			for (const auto& pn : param_names) {
				pushCurrentTemplateParamName(pn);
			}

			auto block_result = parse_function_body();  // handles function-try-blocks
			if (!block_result.is_error() && block_result.node().has_value()) {
				// Substitute template parameters in the body (handles sizeof..., fold expressions, etc.)
				ASTNode substituted_body = substituteTemplateParameters(
					*block_result.node(),
					body_template_params,
					inline_template_args,
					current_owner_type_index,
					!func_decl.is_static());
				new_func_ref.set_definition(substituted_body);
			}
		} // current_template_param_names_ restored here

		// Restore phase1 cutoff after body is parsed (same as try_instantiate_single_template).
		// Check for Phase 1 violations: a non-dependent name in the body that was only
		// declared after the template definition is ill-formed (C++20 [temp.res]/9).
		phase1_cutoff_line_ = 0;
		phase1_cutoff_file_idx_ = SIZE_MAX;
		if (phase1_violation_token_.has_value()) {
			auto tok = *phase1_violation_token_;
			phase1_violation_token_.reset();
			DiagnosticArgument name_argument = DiagnosticArgument::text(tok.value());
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::NonDependentNameNotDeclaredBeforeTemplateDefinition,
				DiagnosticSeverity::Error,
				lexer_.getSourceLocation(tok),
				"non-dependent name '{}' was not declared before the template definition (C++20 [temp.res]/9)",
				std::span<const DiagnosticArgument>(&name_argument, 1));
		}
	} // template_param_substitutions_ and definition_lookup_context restored here

	// Clean up context
	current_function_ = nullptr;
	member_function_context_stack_.pop_back();
	gSymbolTable.exit_scope();

	// Restore original position (lexer only - keep AST nodes we created)
	restore_lexer_position_only(current_pos);

	// template_scope RAII guard automatically removes temporary type infos

	// Add the instantiated function to the AST
	registerAndNormalizeLateMaterializedTopLevelNode(new_func_node);

	// Update the saved position to include this new node so it doesn't get erased
	if (current_pos < saved_tokens_.size() && saved_tokens_[current_pos].has_value()) {
		saved_tokens_[current_pos]->ast_nodes_size_ = ast_nodes_.size();
	}

	finalize_member_template_name();

	// Register the instantiation
	register_member_instantiation();

	return new_func_node;
}

// Instantiate a lazy member function on-demand
// This performs the template parameter substitution that was deferred during lazy registration
