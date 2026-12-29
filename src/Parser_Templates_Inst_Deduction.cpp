#include "Parser.h"
#include "FrontendContext.h"
#include "SemanticAnalysis.h"
#include "AstTraversal.h"
#include "ConstExprEvaluator.h"
#include "ExpressionSubstitutor.h"
#include "InlineAlwaysAnalysis.h"
#include "NameMangling.h"
#include "OverloadResolution.h"
#include "ParserTemplateClassShared.h"
#include "TemplateFunctionSignatureShape.h"
#include "TemplateRegistry_Pattern.h"
#include "TypeTraitEvaluator.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <numeric>

namespace {

// Candidate sets are usually very small. Keep maximality flags in a register
// and fall back to heap storage only for unusually large overload sets.
class CandidateMaximalityFlags {
public:
	explicit CandidateMaximalityFlags(size_t size) : size_(size) {
		if (size_ <= 64) {
			bits_ = size_ == 64 ? ~uint64_t{0} : (uint64_t{1} << size_) - 1;
		} else {
			overflow_.assign(size_, true);
		}
	}

	bool isMaximal(size_t index) const {
		if (size_ <= 64) {
			return ((bits_ >> index) & 1u) != 0;
		}
		return overflow_[index];
	}

	void clear(size_t index) {
		if (size_ <= 64) {
			bits_ &= ~(uint64_t{1} << index);
		} else {
			overflow_[index] = false;
		}
	}

	size_t count() const {
		if (size_ <= 64) {
			return static_cast<size_t>(std::popcount(bits_));
		}
		return static_cast<size_t>(std::ranges::count(overflow_, true));
	}

private:
	size_t size_ = 0;
	uint64_t bits_ = 0;
	std::vector<bool> overflow_;
};

template <typename RegisterFn>
void forEachEnvironmentBinding(
	const TemplateEnvironment& environment,
	RegisterFn&& register_fn) {
	if (environment.parent != nullptr) {
		forEachEnvironmentBinding(*environment.parent, register_fn);
	}
	for (const TemplateBinding& binding : environment.bindings) {
		register_fn(binding);
	}
}

} // namespace

static void logTemplateRequiresClauseFailure(
	bool emit_parser_error,
	std::string_view template_name,
	const ConstraintEvaluationResult& constraint_result,
	std::string_view args_str) {
	if (emit_parser_error) {
		FLASH_LOG(Parser, Error, "constraint not satisfied for template function '", template_name, "'");
		FLASH_LOG(Parser, Error, "  ", constraint_result.error_message);
		if (!constraint_result.failed_requirement.empty()) {
			FLASH_LOG(Parser, Error, "  failed requirement: ", constraint_result.failed_requirement);
		}
		if (!constraint_result.suggestion.empty()) {
			FLASH_LOG(Parser, Error, "  suggestion: ", constraint_result.suggestion);
		}
		FLASH_LOG(Parser, Error, "  template arguments: ", args_str);
		return;
	}

	FLASH_LOG(Templates, Trace, "constraint not satisfied for template function '", template_name, "'");
	FLASH_LOG(Templates, Trace, "  ", constraint_result.error_message);
	if (!constraint_result.failed_requirement.empty()) {
		FLASH_LOG(Templates, Trace, "  failed requirement: ", constraint_result.failed_requirement);
	}
	if (!constraint_result.suggestion.empty()) {
		FLASH_LOG(Templates, Trace, "  suggestion: ", constraint_result.suggestion);
	}
	FLASH_LOG(Templates, Trace, "  template arguments: ", args_str);
}

// Enter all ancestor namespace scopes for a source namespace (outermost first).
// Returns the number of scopes pushed (to be passed to exitSourceNamespaceScopes).
static int enterSourceNamespaceScopes(NamespaceHandle source_namespace) {
	if (!source_namespace.isValid() || source_namespace.isGlobal()) {
		return 0;
	}
	// Collect chain from innermost to outermost (excluding global)
	TemplateVector<NamespaceHandle, 8> chain;
	NamespaceHandle cur = source_namespace;
	while (cur.isValid() && !cur.isGlobal()) {
		chain.push_back(cur);
		cur = gNamespaceRegistry.getParent(cur);
	}
	// Push from outermost to innermost so lookup finds ancestors first
	for (int i = static_cast<int>(chain.size()) - 1; i >= 0; --i) {
		gSymbolTable.enter_namespace(chain[i]);
	}
	return static_cast<int>(chain.size());
}

static void exitSourceNamespaceScopes(int entered) {
	for (int i = 0; i < entered; ++i) {
		gSymbolTable.exit_scope();
	}
}

// SoftProbe cycle detectors are LIFO (RAII push/pop). InlineVector + StringHandle
// beats unordered_set here: nesting stays shallow and handle compares are cheap.

static bool templateCycleStackContains(const TemplateCycleStack& stack, StringHandle key) {
	return std::find(stack.begin(), stack.end(), key) != stack.end();
}

struct TemplateCycleStackGuard {
	TemplateCycleStack& stack;

	TemplateCycleStackGuard(TemplateCycleStack& stack_in, StringHandle key)
		: stack(stack_in) {
		stack.push_back(key);
	}

	~TemplateCycleStackGuard() {
		assert(!stack.empty());
		stack.pop_back();
	}

	TemplateCycleStackGuard(const TemplateCycleStackGuard&) = delete;
	TemplateCycleStackGuard& operator=(const TemplateCycleStackGuard&) = delete;
};

static TemplateCycleStack g_trailing_return_in_progress;
static TemplateCycleStack g_body_parse_in_progress;
static TemplateCycleStack g_body_reparse_in_progress;

void resetTemplateCycleStacks() {
	g_trailing_return_in_progress.clear();
	g_body_parse_in_progress.clear();
	g_body_reparse_in_progress.clear();
}

static bool isForwardingReferenceParameter(
	const TypeSpecifierNode& type,
	std::span<const TemplateParameterNode> template_params) {
	if (!type.is_rvalue_reference() || type.cv_qualifier() != CVQualifier::None)
		return false;

	const StringHandle type_name = getStructuredTypeName(type);
	if (!type_name.isValid())
		return false;

	for (const TemplateParameterNode& template_param : template_params) {
		if (template_param.kind() == TemplateParameterKind::Type &&
			template_param.nameHandle() == type_name) {
			return true;
		}
	}
	return false;
}

template <typename ParamContainer>
static bool defaultExpressionReferencesTemplateParams(
	const ASTNode& expr,
	const ParamContainer& template_params) {
	TemplateParamNameVector param_names;
	for (const auto& param : template_params) {
		param_names.push_back(param.nameHandle());
	}

	auto is_template_param = [&](StringHandle name) {
		return std::find(param_names.begin(), param_names.end(), name) != param_names.end();
	};

	return AstTraversal::visitASTUntil(expr, [&](const ASTNode& current) {
		if (current.is<TemplateParameterReferenceNode>()) {
			return true;
		}
		if (current.is<IdentifierNode>()) {
			return is_template_param(current.as<IdentifierNode>().nameHandle());
		}
		if (current.is<TypeSpecifierNode>()) {
			return is_template_param(current.as<TypeSpecifierNode>().token().handle());
		}
		if (current.is<QualifiedIdentifierNode>()) {
			const QualifiedIdentifierNode& qualified_identifier = current.as<QualifiedIdentifierNode>();
			std::string_view namespace_name =
				gNamespaceRegistry.getQualifiedName(qualified_identifier.namespace_handle());
			if (namespace_name.empty()) {
				return false;
			}
			auto type_it = getTypesByNameMap().find(
				StringTable::getOrInternStringHandle(namespace_name));
			return type_it != getTypesByNameMap().end() &&
				   type_it->second != nullptr &&
				   (type_it->second->isDependentPlaceholder() ||
					type_it->second->is_incomplete_instantiation_);
		}
		return false;
	});
}

static void appendInstantiationContextBindingsToSubstitutionMap(
	const TypeInfo::InstantiationContext* context,
	SubstitutionParamMap& sub_map) {
	if (context == nullptr) {
		return;
	}
	appendInstantiationContextBindingsToSubstitutionMap(context->parent, sub_map);
	if (context->hasInstantiationContextBindings()) {
		for (const auto& binding : context->bindings) {
			if (!binding.name.isValid() || binding.args.empty()) {
				continue;
			}
			std::string_view binding_name =
				StringTable::getStringView(binding.name);
			if (binding_name.empty()) {
				continue;
			}
			if (std::ranges::find(sub_map.param_order, binding_name) ==
				sub_map.param_order.end()) {
				sub_map.param_order.push_back(binding_name);
				sub_map.param_map[binding_name] =
					toTemplateTypeArg(binding.args.front());
			}
		}
		return;
	}
	for (size_t i = 0;
		 i < context->param_names.size() &&
		 i < context->param_args().size();
		 ++i) {
		if (!context->param_names[i].isValid()) {
			continue;
		}
		std::string_view binding_name =
			StringTable::getStringView(context->param_names[i]);
		if (binding_name.empty()) {
			continue;
		}
		if (std::ranges::find(sub_map.param_order, binding_name) ==
			sub_map.param_order.end()) {
			sub_map.param_order.push_back(binding_name);
			sub_map.param_map[binding_name] =
				toTemplateTypeArg(context->param_args()[i]);
		}
	}
}

bool Parser::isTemplateFunctionParameterPack(const DeclarationNode& func_param_decl) {
	return func_param_decl.is_parameter_pack();
}

TypeInfo& registerTemplateTypeBinding(
	StringHandle param_name,
	const TemplateTypeArg& arg) {
	TypeIndex registered_type_index = arg.type_index;
	if (registered_type_index.is_valid()) {
		registered_type_index = registered_type_index.withCategory(arg.typeEnum());
	} else {
		registered_type_index = nativeTypeIndex(arg.typeEnum());
		if (!registered_type_index.is_valid()) {
			registered_type_index = TypeIndex{0, arg.typeEnum()};
		}
	}
	TypeSpecifierNode alias_spec = makeTypeSpecifierFromTemplateTypeArg(arg, Token());
	alias_spec.set_type_index(registered_type_index.withCategory(arg.typeEnum()));
	TypeInfo& type_info = add_type_alias_copy(
		param_name,
		registered_type_index.withCategory(arg.typeEnum()),
		getTypeSizeFromTemplateArgument(arg),
		alias_spec);
	if (is_builtin_type(arg.typeEnum())) {
		type_info.fallback_size_bits_ = get_type_size_bits(arg.category());
	} else if (const TypeInfo* arg_type_info = tryGetTypeInfo(arg.type_index)) {
		type_info.fallback_size_bits_ = arg_type_info->sizeInBits().value;
	} else {
		type_info.fallback_size_bits_ = 0;
	}
	return type_info;
}

static void resetTypeIndirection(TypeSpecifierNode& type_spec) {
	const TypeSpecifierNode empty_spec;
	type_spec.copy_indirection_from(empty_spec);
}

static void mergeAliasAndUseSiteTypeSpec(
	TypeSpecifierNode& resolved_spec,
	const TypeSpecifierNode& use_site_spec,
	const TypeSpecifierNode* alias_type_spec) {
	resolved_spec.set_cv_qualifier(use_site_spec.cv_qualifier());
	resetTypeIndirection(resolved_spec);
	if (alias_type_spec) {
		resolved_spec.add_cv_qualifier(alias_type_spec->cv_qualifier());
		for (const auto& pointer_level : alias_type_spec->pointer_levels()) {
			resolved_spec.add_pointer_level(pointer_level.cv_qualifier);
		}
		if (alias_type_spec->reference_qualifier() != ReferenceQualifier::None) {
			resolved_spec.set_reference_qualifier(alias_type_spec->reference_qualifier());
		}
		if (alias_type_spec->is_array()) {
			resolved_spec.set_array_dimensions(alias_type_spec->array_dimensions());
		}
		if (alias_type_spec->has_function_signature()) {
			resolved_spec.set_function_signature(alias_type_spec->function_signature());
		}
	}
	for (const auto& pointer_level : use_site_spec.pointer_levels()) {
		resolved_spec.add_pointer_level(pointer_level.cv_qualifier);
	}
	if (use_site_spec.reference_qualifier() != ReferenceQualifier::None || resolved_spec.reference_qualifier() != ReferenceQualifier::None) {
		resolved_spec.set_reference_qualifier(
			collapseTemplateArgumentReferenceQualifier(
				resolved_spec.reference_qualifier(),
				use_site_spec.reference_qualifier()));
	}
	if (use_site_spec.is_array()) {
		resolved_spec.set_array_dimensions(use_site_spec.array_dimensions());
	}
	if (use_site_spec.has_function_signature()) {
		resolved_spec.set_function_signature(use_site_spec.function_signature());
	}
}

Parser::DependentAliasResolutionStatus Parser::resolveDependentMemberAlias(
	ASTNode& type_node,
	std::span<const TemplateParameterNode> template_params,
	std::span<const TemplateTypeArg> template_args) {
	if (!type_node.is<TypeSpecifierNode>())
		return DependentAliasResolutionStatus::NotApplicable;
	auto& ts = type_node.as<TypeSpecifierNode>();
	if (ts.category() != TypeCategory::UserDefined &&
		ts.category() != TypeCategory::TypeAlias &&
		ts.category() != TypeCategory::Template)
		return DependentAliasResolutionStatus::NotApplicable;
	TypeIndex idx = ts.type_index();
	const TypeInfo* type_info = tryGetTypeInfo(idx);
	if (!type_info)
		return DependentAliasResolutionStatus::StillDependent;

	std::string_view type_name = StringTable::getStringView(type_info->name());
	auto emplaceResolvedSpec = [&](const TypeInfo* resolved_info) {
		ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(resolved_info->registeredTypeIndex());
		TypeIndex resolved_type_index = resolved_alias.type_index.is_valid()
			? resolved_alias.type_index.withCategory(resolved_alias.typeEnum())
			: resolved_info->registeredTypeIndex();
		int resolved_size_bits = resolved_info->hasStoredSize()
			? static_cast<int>(resolved_info->sizeInBits().value)
			: get_type_size_bits(resolved_type_index.category());
		TypeSpecifierNode resolved_spec(
			resolved_type_index,
			resolved_size_bits,
			ts.token(),
			CVQualifier::None,
			ReferenceQualifier::None);
		mergeAliasAndUseSiteTypeSpec(resolved_spec, ts, resolved_info->aliasTypeSpecifier());
		type_node = emplace_node<TypeSpecifierNode>(resolved_spec);
		return DependentAliasResolutionStatus::Resolved;
	};
	auto tryResolveCurrentTypeNodeFromSemanticRecord =
		[&]() -> std::optional<DependentAliasResolutionStatus> {
		if (!type_node.is<TypeSpecifierNode>()) {
			return std::nullopt;
		}
		const auto& current_type_spec = type_node.as<TypeSpecifierNode>();
		const TypeInfo* current_type_info =
			tryGetTypeInfo(current_type_spec.type_index());
		if (current_type_info == nullptr) {
			return std::nullopt;
		}

		const TypeInfo* current_semantic_type_info = current_type_info;
		if (!current_semantic_type_info->isDependentMemberType() ||
			!current_semantic_type_info->hasDependentQualifiedName()) {
			ResolvedAliasTypeInfo resolved_alias =
				resolveAliasTypeInfo(current_type_spec.type_index());
			if (resolved_alias.terminal_type_info != nullptr) {
				current_semantic_type_info = resolved_alias.terminal_type_info;
			}
		}

		if (!current_semantic_type_info->isDependentMemberType() ||
			!current_semantic_type_info->hasDependentQualifiedName()) {
			return std::nullopt;
		}
		FLASH_LOG(Templates, Trace, "resolveDependentMemberAlias semantic path for ",
				  StringTable::getStringView(current_semantic_type_info->name()));
		if (const TypeInfo* resolved_dependent_type =
				resolveDependentMemberTypeSemantic(
					*current_semantic_type_info,
					template_params,
					template_args,
					StringHandle{});
			resolved_dependent_type != nullptr) {
			return emplaceResolvedSpec(resolved_dependent_type);
		}
		if (current_type_info != current_semantic_type_info &&
			current_type_info->hasInstantiationContext()) {
			SubstitutionParamMap sub_map =
				buildSubstitutionParamMap(template_params, template_args);
			appendInstantiationContextBindingsToSubstitutionMap(
				current_type_info->instantiationContext(),
				sub_map);
			appendInstantiationContextBindingsToSubstitutionMap(
				current_semantic_type_info->instantiationContext(),
				sub_map);
			ExpressionSubstitutor contextual_substitutor(
				sub_map.param_map,
				*this,
				sub_map.param_order);
			if (const TypeInfo* resolved_with_alias_context =
					contextual_substitutor.resolveDependentMemberTypeForSubstitution(
						*current_semantic_type_info);
				resolved_with_alias_context != nullptr) {
				return emplaceResolvedSpec(resolved_with_alias_context);
			}
		}
		if (const TypeInfo* materialized_member_alias =
				materializeInstantiatedMemberAliasTarget(
					current_type_spec,
					template_params,
					template_args);
			materialized_member_alias != nullptr) {
			return emplaceResolvedSpec(materialized_member_alias);
		}
		FLASH_LOG(Templates, Trace, "resolveDependentMemberAlias semantic path still dependent for ",
				  StringTable::getStringView(current_semantic_type_info->name()));
		return std::nullopt;
	};

	if (std::optional<DependentAliasResolutionStatus> resolved_status =
			tryResolveCurrentTypeNodeFromSemanticRecord();
		resolved_status.has_value()) {
		return *resolved_status;
	}

	if (const StructTypeInfo* owner_struct = type_info->getStructInfo();
		owner_struct && type_name.find("::") == std::string_view::npos) {
		std::string_view token_name = ts.token().value();
		std::string_view owner_name = StringTable::getStringView(owner_struct->name);
		if (!token_name.empty() && token_name != owner_name) {
			StringHandle qualified_alias_handle = StringTable::getOrInternStringHandle(
				StringBuilder().append(owner_struct->name).append("::").append(token_name).commit());
			auto qualified_type_it = getTypesByNameMap().find(qualified_alias_handle);
			if (qualified_type_it != getTypesByNameMap().end() &&
				qualified_type_it->second != nullptr &&
				!qualified_type_it->second->is_incomplete_instantiation_) {
				return emplaceResolvedSpec(qualified_type_it->second);
			}
		}
	}

	if (auto direct_alias = gTemplateRegistry.lookup_alias_template(type_name);
		direct_alias.has_value() && direct_alias->is<TemplateAliasNode>()) {
		const auto& alias_node = direct_alias->as<TemplateAliasNode>();
		type_node = substituteTemplateParameters(
			ASTNode(&alias_node.target_type()),
			template_params,
			template_args);
		if (!type_node.is<TypeSpecifierNode>())
			return DependentAliasResolutionStatus::StillDependent;
		idx = type_node.as<TypeSpecifierNode>().type_index();
		type_info = tryGetTypeInfo(idx);
		if (!type_info)
			return DependentAliasResolutionStatus::StillDependent;
		type_name = StringTable::getStringView(type_info->name());
		FLASH_LOG(Templates, Trace, "Resolved dependent alias through substitution: ", type_name);
		if (std::optional<DependentAliasResolutionStatus> resolved_status =
				tryResolveCurrentTypeNodeFromSemanticRecord();
			resolved_status.has_value()) {
			return *resolved_status;
		}
	}

	auto sep_pos = type_name.find("::");
	if (sep_pos == std::string_view::npos)
		return DependentAliasResolutionStatus::NotApplicable;

	return DependentAliasResolutionStatus::StillDependent;
}

const TypeInfo* Parser::resolveDependentMemberTypeSemantic(
	const TypeInfo& dependent_type_info,
	std::span<const TemplateParameterNode> template_params,
	std::span<const TemplateTypeArg> template_args,
	StringHandle current_owner_type_name) {
	if (!dependent_type_info.isDependentMemberType() ||
		!dependent_type_info.hasDependentQualifiedName()) {
		return nullptr;
	}

	SubstitutionParamMap sub_map =
		buildSubstitutionParamMap(template_params, template_args);
	for (const TemplateParamSubstitution& substitution :
		 template_param_substitutions_) {
		if (!substitution.param_name.isValid() ||
			substitution.is_pack) {
			continue;
		}
		std::string_view binding_name =
			StringTable::getStringView(substitution.param_name);
		if (binding_name.empty() ||
			std::ranges::find(sub_map.param_order, binding_name) !=
				sub_map.param_order.end()) {
			continue;
		}

		std::optional<TemplateTypeArg> bound_arg;
		if (substitution.is_type_param) {
			bound_arg = substitution.substituted_type;
		} else if (substitution.is_template_template_param &&
				   substitution.concrete_template_name.isValid()) {
			TemplateTypeArg template_arg =
				TemplateTypeArg::makeTemplate(substitution.concrete_template_name);
			template_arg.template_decl_id = substitution.concrete_template_decl_id;
			template_arg.template_owner_specialization = substitution.concrete_template_owner;
			bound_arg = template_arg;
		} else if (substitution.is_value_param) {
			bound_arg = substitution.typed_value_identity.has_value()
				? TemplateTypeArg::makeValueIdentity(
					  *substitution.typed_value_identity)
				: TemplateTypeArg(
					  substitution.value,
					  substitution.value_type);
		}
		if (bound_arg.has_value()) {
			sub_map.param_order.push_back(binding_name);
			sub_map.param_map[binding_name] = *bound_arg;
		}
	}
	appendInstantiationContextBindingsToSubstitutionMap(
		dependent_type_info.instantiationContext(),
		sub_map);

	std::optional<TemplateEnvironment> parent_environment;
	if (dependent_type_info.hasInstantiationContext()) {
		parent_environment = buildTemplateEnvironment(
			*dependent_type_info.instantiationContext());
	}
	TemplateEnvironment substitution_environment =
		buildTemplateEnvironment(
			template_params,
			template_args,
			parent_environment.has_value()
				? &*parent_environment
				: nullptr);
	std::unordered_map<
		StringHandle,
		std::vector<TemplateTypeArg>,
		TransparentStringHash,
		std::equal_to<>> pack_map;
	forEachEnvironmentBinding(
		substitution_environment,
		[&](const TemplateBinding& binding) {
			if (binding.is_pack && binding.name.isValid()) {
				std::vector<TemplateTypeArg>& pack_args =
					pack_map[binding.name];
				pack_args.assign(
					binding.args.begin(),
					binding.args.end());
			}
		});
	ExpressionSubstitutor substitutor(
		sub_map.param_map,
		pack_map,
		*this,
		sub_map.param_order);
	if (current_owner_type_name.isValid()) {
		substitutor.setCurrentOwnerTypeName(current_owner_type_name);
	}
	return substitutor.resolveDependentMemberTypeForSubstitution(dependent_type_info);
}

static bool hasUsableTemplateFunctionDefinition(const FunctionDeclarationNode& func_decl) {
	return func_decl.has_template_body_position() ||
		   func_decl.is_materialized() ||
		   func_decl.is_deleted();
}

static bool hasTemplateFunctionBodyDefinition(const FunctionDeclarationNode& func_decl) {
	return func_decl.has_template_body_position() ||
		   func_decl.is_materialized();
}

static StringHandle makeOverloadDiscriminatedFunctionTemplateKeyName(
	std::string_view template_name,
	const FunctionDeclarationNode& func_decl) {
	const Token& overload_token = func_decl.decl_node().identifier_token();
	StringBuilder builder;
	return StringTable::getOrInternStringHandle(
		builder
			.append(template_name)
			.append("$olsrc")
			.append(static_cast<uint64_t>(overload_token.file_index()))
			.append("_")
			.append(static_cast<uint64_t>(overload_token.line()))
			.append("_")
			.append(static_cast<uint64_t>(overload_token.column()))
			.commit());
}

static bool hasLaterUsableTemplateDefinitionWithMatchingShape(
	std::span<const ASTNode> overloads,
	size_t current_index) {
	if (current_index >= overloads.size() ||
		!overloads[current_index].is<TemplateFunctionDeclarationNode>()) {
		return false;
	}
	const TemplateFunctionDeclarationNode& current_template =
		overloads[current_index].as<TemplateFunctionDeclarationNode>();
	const FunctionDeclarationNode& current_decl = current_template.function_decl_node();
	for (size_t candidate_index = current_index + 1; candidate_index < overloads.size(); ++candidate_index) {
		if (!overloads[candidate_index].is<TemplateFunctionDeclarationNode>()) {
			continue;
		}
		const TemplateFunctionDeclarationNode& candidate_template =
			overloads[candidate_index].as<TemplateFunctionDeclarationNode>();
		const FunctionDeclarationNode& candidate_decl = candidate_template.function_decl_node();
		if (!hasTemplateFunctionBodyDefinition(candidate_decl)) {
			continue;
		}
		if (!templateParameterListsHaveMatchingShape(
				current_template.template_parameters(),
				candidate_template.template_parameters())) {
			continue;
		}
		if (functionDeclarationsHaveMatchingShape(current_decl, candidate_decl, SignatureTypeMatchMode::AllowStructuralFallback)) {
			return true;
		}
	}
	return false;
}

// Compute a structural specificity score for a function template overload.
// A higher score means the overload's parameter types are more constrained/specific.
// Parameters whose type token is a bare template param (e.g. Type in swap(Type&,Type&))
// score 0 for that parameter; concrete/instantiated types (e.g. pair<F,S>) score higher.
// This is used in SFINAE overload selection to prefer the most-specialized overload.
static int computeTemplateFunctionSpecificity(const TemplateFunctionDeclarationNode& template_func) {
	// Build set of template parameter name handles for quick lookup.
	std::unordered_set<StringHandle, StringHandleHash> param_name_handles;
	for (const auto& tp : template_func.template_parameters()) {
		param_name_handles.insert(tp.nameHandle());
	}

	int score = 0;
	for (const auto& p : template_func.function_decl_node().parameter_nodes()) {
		if (!p.is<DeclarationNode>()) continue;
		const TypeSpecifierNode& ts = p.as<DeclarationNode>().type_specifier_node();

		// Check whether this param's type token matches a template parameter name.
		// If it does, it's a bare template param (low specificity).
		StringHandle tok_handle = ts.token().handle();
		bool is_bare_template_param = tok_handle.isValid() && param_name_handles.count(tok_handle) > 0;

		if (is_struct_type(ts.category()) || ts.category() == TypeCategory::UserDefined) {
			if (!is_bare_template_param) {
				// Named concrete type (e.g., pair<F,S>) — significantly more specific.
				if (const TypeInfo* ti = tryGetTypeInfo(ts.type_index())) {
					if (ti->isTemplateInstantiation()) {
						score += 2 + static_cast<int>(ti->templateArgs().size());
						for (const TypeInfo::TemplateArgInfo& argument : ti->templateArgs()) {
							score += templateArgumentSpecificityScore(argument);
						}
					} else {
						score += 2; // concrete named non-template-instantiation struct
					}
				} else {
					score += 2; // named type without TypeInfo (e.g., dependent instantiation)
				}
			}
			// bare template param → contributes 0 here
		} else if (ts.category() != TypeCategory::Invalid) {
			// Concrete built-in type → 1
			score += 1;
		}

		score += static_cast<int>(ts.runtime_pointer_depth());
		if (ts.is_lvalue_reference()) score += 1;
		if (ts.is_rvalue_reference()) score += 1;
		if (ts.is_const()) score += 1;
	}
	return score;
}

bool Parser::tryAppendDefaultTemplateArg(
	const TemplateParameterNode& param,
	std::span<const TemplateParameterNode> template_params,
	TemplateArgumentVector& template_args,
	NamespaceHandle source_namespace) {
	FLASH_LOG_FORMAT(Templates, Trace,
					 "tryAppendDefaultTemplateArg: param='{}', has_default={}, has_default_pos={}, source_ns={}",
					 param.name(), param.has_default(), param.has_default_value_position(),
					 source_namespace.isValid() ? gNamespaceRegistry.getQualifiedName(source_namespace) : "(none)");
	if (!param.has_default()) {
		return false;
	}

	const ASTNode& default_node = param.default_value();
	const TemplateSubstitutionFailurePolicy failure_policy = currentTemplateSubstitutionFailurePolicy();
	auto publicationRootCount = [this]() -> size_t {
		size_t count = ast_nodes_.size();
		if (!frontend_publication_checkpoints_.empty()) {
			count += frontend_publication_checkpoints_.back().deferred_front_roots.size();
		}
		return count;
	};
	TemplateEnvironment default_arg_environment = buildTemplateEnvironment(
		template_params,
		std::span<const TemplateTypeArg>(template_args.data(), template_args.size()),
		nullptr);

	auto appendEvaluatedNonTypeArg = [&](const ASTNode& expr) -> bool {
		TemplateParameterVector evaluation_params;
		evaluation_params.reserve(template_params.size());
		for (const TemplateParameterNode& template_param : template_params) {
			evaluation_params.push_back(template_param);
		}
		TemplateParamNameViewVector evaluation_param_names;
		evaluation_param_names.reserve(evaluation_params.size());
		for (const TemplateParameterNode& template_param : evaluation_params) {
			evaluation_param_names.push_back(template_param.name());
		}
		if (std::optional<TemplateTypeArg> evaluated_default =
				substituteAndEvaluateNonTypeDefault(
					expr,
					evaluation_params,
					std::span<const TemplateTypeArg>(template_args.data(), template_args.size()),
					std::span<const std::string_view>(
						evaluation_param_names.data(),
						evaluation_param_names.size()));
			evaluated_default.has_value()) {
			template_args.push_back(*evaluated_default);
			default_arg_environment = buildTemplateEnvironment(
				template_params,
				std::span<const TemplateTypeArg>(template_args.data(), template_args.size()),
				nullptr);
			return true;
		}

		ConstExpr::EvaluationContext eval_ctx(gSymbolTable, *this);
		eval_ctx.template_environment = default_arg_environment;
		auto eval_sub_map = buildSubstitutionParamMap(default_arg_environment);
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
		auto eval_result = ConstExpr::Evaluator::evaluate(expr, eval_ctx);
		if (eval_result.success()) {
			template_args.push_back(templateTypeArgFromEvalResult(eval_result));
			return true;
		}
		if (eval_result.error_type == ConstExpr::EvalErrorType::TemplateDependentExpression &&
			failure_policy == TemplateSubstitutionFailurePolicy::ShapeOnly) {
			if (!param.has_type()) {
				throw InternalError("Non-type template parameter with a dependent default value must declare an explicit type");
			}
			TemplateTypeArg dependent_default = TemplateTypeArg::makeDependentValue(param.nameHandle(), param.type_specifier_node().type());
			dependent_default.dependent_expr = expr;
			template_args.push_back(std::move(dependent_default));
			return true;
		}
		return false;
	};

	bool non_type_reparse_published_root = false;
	auto tryReparseNonTypeDefaultArg = [&]() -> bool {
		if (!param.has_default_value_position()) {
			return false;
		}
		const size_t roots_before = publicationRootCount();

		FlashCpp::ScopedState guard_ptb(parsing_template_depth_);
		FlashCpp::ScopedState guard_param_names(currentTemplateParamState());
		FlashCpp::ScopedState guard_subs(template_param_substitutions_);
		FlashCpp::ScopedState guard_sfinae_map(sfinae_type_map_);
		// A dependent non-type default such as requires(Guard<sizeof(T)> g) { g.value; }
		// needs the owner specialization materialized during the reparse. Reuse the
		// default-argument mode selection: required instantiations stay hard and
		// commit before a later deduction failure discards the enclosing candidate.
		const TemplateInstantiationMode reparse_mode = selectTemplateInstantiationMode(false);
		ScopedParserInstantiationContext guard_instantiation_mode(*this, reparse_mode, StringHandle{});
		parsing_template_depth_ = 0;
		clearCurrentTemplateParameters();
		template_param_substitutions_.clear();
		populateTemplateParamSubstitutions(template_param_substitutions_, default_arg_environment);
		// Keep parameter names active so earlier NTTPs in defaults such as
		// `bool = (Sz <= Tp::size)` are recognized and value-substituted,
		// matching trailing-return reparse.
		for (const TemplateParameterNode& template_param : template_params) {
			pushCurrentTemplateParamName(template_param.nameHandle());
		}
		sfinae_type_map_.clear();

		SaveHandle sfinae_pos = save_token_position();
		restore_lexer_position_only(param.default_value_position());

		FlashCpp::TemplateParameterScope sfinae_scope;
		registerTypeParamsInScope(template_params, template_args, sfinae_scope, &sfinae_type_map_);

		int entered_ns = enterSourceNamespaceScopes(source_namespace);
		auto source_namespace_guard = ScopeGuard([&]() {
			exitSourceNamespaceScopes(entered_ns);
		});
		auto reparse_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::TemplateTypeArg);
		restore_lexer_position_only(sfinae_pos);

		if (reparse_result.is_error() || !reparse_result.node().has_value() ||
			!reparse_result.node()->is<ExpressionNode>()) {
			FLASH_LOG_FORMAT(Templates, Trace,
							 "SFINAE: non-type default template arg re-parse failed for param '{}', rejecting overload",
							 param.name());
			return false;
		}

		const bool appended = appendEvaluatedNonTypeArg(*reparse_result.node());
		if (appended && reparse_mode == TemplateInstantiationMode::HardUse && publicationRootCount() != roots_before) {
			non_type_reparse_published_root = true;
		}
		return appended;
	};
	auto resolveInjectedOwnerDefault = [&](const TypeSpecifierNode& type_spec) {
		TemplateTypeArg default_arg(type_spec);
		const StructDeclarationNode* pattern_owner = nullptr;
		TypeIndex owner_type_index{};
		if (!member_function_context_stack_.empty()) {
			const MemberFunctionContext& owner_context =
				member_function_context_stack_.back();
			pattern_owner = owner_context.struct_node;
			owner_type_index = owner_context.struct_type_index;
		} else if (!struct_parsing_context_stack_.empty()) {
			const StructParsingContext& owner_context =
				struct_parsing_context_stack_.back();
			pattern_owner =
				owner_context.injected_class_pattern_node != nullptr
					? owner_context.injected_class_pattern_node
					: owner_context.struct_node;
			if (owner_context.local_struct_info != nullptr &&
				owner_context.local_struct_info->own_type_index_.has_value()) {
				owner_type_index =
					*owner_context.local_struct_info->own_type_index_;
			} else {
				auto owner_it = getTypesByNameMap().find(
					StringTable::getOrInternStringHandle(
						owner_context.struct_name));
				if (owner_it != getTypesByNameMap().end() &&
					owner_it->second != nullptr) {
					owner_type_index =
						owner_it->second->registeredTypeIndex();
				}
			}
		}
		if (pattern_owner != nullptr &&
			pattern_owner->injected_class_pattern_declaration() != nullptr) {
			pattern_owner =
				pattern_owner->injected_class_pattern_declaration();
		}
		if (pattern_owner == nullptr ||
			type_spec.injected_class_declaration() != pattern_owner) {
			return default_arg;
		}
		if (!owner_type_index.is_valid()) {
			throw InternalError("Current-instantiation default argument lacks a concrete owner");
		}
		const TypeInfo* owner_info = tryGetTypeInfo(owner_type_index);
		if (owner_info == nullptr) {
			throw InternalError("Current-instantiation default argument owner is not registered");
		}
		return resolveTypeInfoToTemplateArg(*owner_info, type_spec);
	};
	if (param.kind() == TemplateParameterKind::Type) {
		if (param.has_default_value_position() && !template_args.empty()) {
			FlashCpp::ScopedState guard_ptb(parsing_template_depth_);
			FlashCpp::ScopedState guard_param_names(currentTemplateParamState());
			FlashCpp::ScopedState guard_subs(template_param_substitutions_);
			FlashCpp::ScopedState guard_sfinae_map(sfinae_type_map_);
			// A dependent nested-name default such as typename Writer<sizeof(T)>::type
			// requires the owner specialization to be materialized before the nested
			// name resolves, so it uses the committed hard-use path. A decltype
			// default is an immediate-context SFINAE probe and must stay soft: a
			// deleted or otherwise invalid call there rejects the candidate.
			SaveHandle default_arg_mode_pos = save_token_position();
			restore_lexer_position_only(param.default_value_position());
			const bool requires_hard_use = peek() == "typename"_tok;
			restore_lexer_position_only(default_arg_mode_pos);
			discard_saved_token(default_arg_mode_pos);
			parsing_template_depth_ = 0;
			clearCurrentTemplateParameters();
			template_param_substitutions_.clear();
			populateTemplateParamSubstitutions(template_param_substitutions_, default_arg_environment);
			sfinae_type_map_.clear();

			// The hard-use branch materializes the nested-name owner that the
			// default depends on, so its required publication effects stay
			// observable even if a later deduction step rejects the candidate.
			// Enclosing speculative transactions roll back all candidate-local
			// state; required hard-use publications are replayed outside the
			// rolled-back probe. The decltype branch is an immediate-context probe:
			// its candidate-local publications are committed only when the reparse
			// succeeds. Both reparses still open a scratch transaction so failed
			// parses roll back candidate-local roots, declarations, types, and
			// diagnostics instead of leaking them.
			auto reparseDefaultArgType = [&]() -> bool {
				SaveHandle sfinae_pos = save_token_position();
				restore_lexer_position_only(param.default_value_position());

				FlashCpp::TemplateParameterScope sfinae_scope;
				registerTypeParamsInScope(template_params, template_args, sfinae_scope, &sfinae_type_map_);

				int entered_ns = enterSourceNamespaceScopes(source_namespace);
				FLASH_LOG_FORMAT(Templates, Trace, "SFINAE reparse: entered_ns={}, current_ns={}", entered_ns,
					gSymbolTable.get_current_namespace_handle().isValid() ? gNamespaceRegistry.getQualifiedName(gSymbolTable.get_current_namespace_handle()) : "(global)");
				auto reparse_result = parse_type_specifier();
				exitSourceNamespaceScopes(entered_ns);
				restore_lexer_position_only(sfinae_pos);
				discard_saved_token(sfinae_pos);

				if (reparse_result.is_error() || !reparse_result.node().has_value() ||
					!reparse_result.node()->is<TypeSpecifierNode>()) {
					FLASH_LOG_FORMAT(Templates, Trace, "SFINAE: default template arg re-parse failed for param '{}', rejecting overload", param.name());
					return false;
				}
				const TypeSpecifierNode& reparsed_type = reparse_result.node()->as<TypeSpecifierNode>();
				TemplateTypeArg default_arg(reparsed_type);
				if (is_builtin_type(default_arg.typeEnum())) {
					default_arg.type_index = nativeTypeIndex(default_arg.typeEnum());
				} else {
					default_arg = resolveInjectedOwnerDefault(reparsed_type);
				}
				template_args.push_back(default_arg);
				return true;
			};
			auto runTypeDefaultReparse = [&](TemplateInstantiationMode mode, bool required) -> bool {
				FrontendContext* context = frontendContext();
				ScopedParserInstantiationContext guard_instantiation_mode(*this, mode, StringHandle{});
				if (context == nullptr) {
					return reparseDefaultArgType();
				}
				const bool enclosing_transaction = context->hasOpenPublicationTransaction();
				std::vector<TemplateTypeArg> replay_args(template_args.begin(), template_args.end());
				const size_t roots_before = publicationRootCount();
				ScopedParserCheckpointDeferral checkpoint_deferral(*this);
				FrontendScratchTransaction transaction = context->beginScratchTransaction();
				ScopedParserCheckpointSuppression checkpoint_suppression(*this);
				const bool reparsed = reparseDefaultArgType();
				checkpoint_suppression.suppress();
				if (reparsed) {
					transaction.commit();
				} else {
					transaction.rollback();
				}
				if (reparsed && required && enclosing_transaction && publicationRootCount() != roots_before) {
					recordRequiredDefaultArgPublication(param, template_params, replay_args, source_namespace);
				}
				return reparsed;
			};
			if (requires_hard_use) {
				return runTypeDefaultReparse(TemplateInstantiationMode::HardUse, true);
			}
			return runTypeDefaultReparse(TemplateInstantiationMode::SoftProbe, false);
		}

		if (!default_node.is<TypeSpecifierNode>()) {
			return false;
		}

		const TypeSpecifierNode& default_type = default_node.as<TypeSpecifierNode>();
		TemplateTypeArg default_arg(default_type);
		if (is_builtin_type(default_arg.typeEnum())) {
			default_arg.type_index = nativeTypeIndex(default_arg.typeEnum());
		} else {
			default_arg = resolveInjectedOwnerDefault(default_type);
		}
		template_args.push_back(default_arg);
		return true;
	}

	if (param.kind() == TemplateParameterKind::NonType) {
		auto evaluateNonTypeDefault = [&]() -> bool {
			if (force_reparse_required_default_arg_) {
				return param.has_default_value_position() && tryReparseNonTypeDefaultArg();
			}
			if (!default_node.is<ExpressionNode>()) {
				return tryReparseNonTypeDefaultArg();
			}
			TemplateParameterVector params_vec(template_params);
			ASTNode substituted_default = substituteNonTypeDefaultExpression(
				default_node, params_vec,
				std::span<const TemplateTypeArg>(template_args.data(), template_args.size()));
			if (appendEvaluatedNonTypeArg(substituted_default)) {
				return true;
			}

			if (tryReparseNonTypeDefaultArg()) {
				return true;
			}

			if (defaultExpressionReferencesTemplateParams(default_node, template_params)) {
				if (failure_policy == TemplateSubstitutionFailurePolicy::ShapeOnly) {
					if (!param.has_type()) {
						return false;
					}
					TemplateTypeArg dependent_default = TemplateTypeArg::makeDependentValue(param.nameHandle(), param.type_specifier_node().type());
					dependent_default.dependent_expr = default_node;
					template_args.push_back(std::move(dependent_default));
					default_arg_environment = buildTemplateEnvironment(template_params, std::span<const TemplateTypeArg>(template_args.data(), template_args.size()), nullptr);
					return true;
				}
				return false;
			}

			return appendEvaluatedNonTypeArg(default_node);
		};
		FrontendContext* context = frontendContext();
		if (context == nullptr) {
			return evaluateNonTypeDefault();
		}
		const bool enclosing_transaction = context->hasOpenPublicationTransaction();
		std::vector<TemplateTypeArg> replay_args(template_args.begin(), template_args.end());
		ScopedParserCheckpointDeferral checkpoint_deferral(*this);
		FrontendScratchTransaction transaction = context->beginScratchTransaction();
		ScopedParserCheckpointSuppression checkpoint_suppression(*this);
		const bool appended = evaluateNonTypeDefault();
		checkpoint_suppression.suppress();
		if (appended) {
			transaction.commit();
		} else {
			transaction.rollback();
		}
		if (appended && enclosing_transaction && non_type_reparse_published_root) {
			recordRequiredDefaultArgPublication(param, template_params, replay_args, source_namespace);
		}
		return appended;
	}

	if (param.kind() == TemplateParameterKind::Template && default_node.is<TypeSpecifierNode>()) {
		const TypeSpecifierNode& default_type = default_node.as<TypeSpecifierNode>();
		StringHandle tpl_name_handle = StringTable::getOrInternStringHandle(default_type.token().value());
		if (const TypeInfo* type_info = tryGetTypeInfo(default_type.type_index())) {
			tpl_name_handle = type_info->name();
		}
		TemplateTypeArg default_template_arg = TemplateTypeArg::makeTemplate(tpl_name_handle);
		stampPublishedTemplateArgumentIdentity(default_template_arg, tpl_name_handle);
		template_args.push_back(default_template_arg);
		return true;
	}

	return false;
}

// Helper: register type-kind template parameters as TypeInfo / getTypesByNameMap() entries so
// that body re-parsing can resolve their names.  Non-type (value) parameters are
// intentionally skipped: makeValue() leaves base_type as the value-type (e.g. Type::Int
// for int N), so registering it as a TypeInfo entry would erroneously add a type named
// "N" to getTypesByNameMap() and confuse subsequent type lookups.
// Template-template parameters are also skipped for the same reason.
//
// Reference metadata for template bindings lives on alias_type_spec_ via registerTemplateTypeBinding.
void registerTypeParamsInScope(
	const TemplateParamNameVector& param_names,
	const TemplateArgumentVector& type_args,
	FlashCpp::TemplateParameterScope& scope) {
	for (size_t i = 0; i < param_names.size() && i < type_args.size(); ++i) {
		const TemplateTypeArg& arg = type_args[i];
		if (arg.is_value)
			continue;  // Non-type (value) params must NOT be registered as TypeInfo
		if (arg.is_template_template_arg)
			continue;  // Template-template params don't represent concrete types
		auto& type_info = registerTemplateTypeBinding(param_names[i], arg);
		scope.addParameter(&type_info);
	}
}

void registerTypeParamsInScope(
	const TemplateEnvironment& environment,
	FlashCpp::TemplateParameterScope& scope) {
	forEachEnvironmentBinding(
		environment,
		[&](const TemplateBinding& binding) {
			if (binding.is_pack || binding.args.empty()) {
				return;
			}
			const TemplateTypeArg& arg = binding.args.front();
			if (arg.is_value || arg.is_template_template_arg) {
				return;
			}
			auto& type_info = registerTemplateTypeBinding(binding.name, arg);
			scope.addParameter(&type_info);
		});
}

void registerTypeParamsInScope(
	const TemplateEnvironment& environment,
	FlashCpp::TemplateParameterScope& scope,
	std::unordered_map<StringHandle, TypeIndex, StringHash, StringEqual>* sfinae_map) {
	forEachEnvironmentBinding(
		environment,
		[&](const TemplateBinding& binding) {
			if (binding.is_pack || binding.args.empty()) {
				return;
			}
			const TemplateTypeArg& arg = binding.args.front();
			if (arg.is_value || arg.is_template_template_arg) {
				return;
			}
			auto& type_info = registerTemplateTypeBinding(binding.name, arg);
			scope.addParameter(&type_info);
			if (sfinae_map) {
				(*sfinae_map)[type_info.name()] = arg.type_index;
			}
		});
}

// ─────────────────────────────────────────────────────────────────────────────
// registerTypeParamsInScope — ASTNode-based overload for SFINAE trailing-return
// type re-parse.  Takes the raw template_param_nodes ASTNode vector (handles
// mixed TemplateParameterNode / non-TemplateParameterNode safely), plus an
// optional sfinae_map to populate alongside getTypesByNameMap().  Unlike the
// string_view overloads above, it does not need a pre-built param_names vector,
// so the caller avoids index-alignment issues.
// ─────────────────────────────────────────────────────────────────────────────
void registerTypeParamsInScope(
	const TemplateParameterVector& template_param_nodes,
	std::span<const TemplateTypeArg> template_args,
	FlashCpp::TemplateParameterScope& scope) {
	forEachNonPackTemplateParamArgBinding(
		template_param_nodes,
		template_args,
		[&](const TemplateParameterNode& param, const TemplateTypeArg& arg, size_t) {
			if (arg.is_value || arg.is_template_template_arg)
				return;
			auto& type_info = registerTemplateTypeBinding(param.nameHandle(), arg);
			scope.addParameter(&type_info);
		});
}

void registerTypeParamsInScope(
	const TemplateAstNodeVector& template_param_nodes,
	std::span<const TemplateTypeArg> template_args,
	FlashCpp::TemplateParameterScope& scope) {
	forEachNonPackTemplateParamArgBinding(
		template_param_nodes,
		template_args,
		[&](const TemplateParameterNode& param, const TemplateTypeArg& arg, size_t) {
			if (arg.is_value || arg.is_template_template_arg)
				return;
			auto& type_info = registerTemplateTypeBinding(param.nameHandle(), arg);
			scope.addParameter(&type_info);
		});
}

void registerTypeParamsInScope(
	const TemplateParameterVector& template_param_nodes,
	std::span<const TemplateTypeArg> template_args,
	FlashCpp::TemplateParameterScope& scope,
	std::unordered_map<StringHandle, TypeIndex, StringHash, StringEqual>* sfinae_map) {
	forEachNonPackTemplateParamArgBinding(
		template_param_nodes,
		template_args,
		[&](const TemplateParameterNode& param, const TemplateTypeArg& arg, size_t) {
			if (arg.is_value || arg.is_template_template_arg)
				return;
			auto& type_info = registerTemplateTypeBinding(param.nameHandle(), arg);
			scope.addParameter(&type_info);
			if (sfinae_map)
				(*sfinae_map)[type_info.name()] = arg.type_index;
		});
}

void registerTypeParamsInScope(
	const TemplateAstNodeVector& template_param_nodes,
	std::span<const TemplateTypeArg> template_args,
	FlashCpp::TemplateParameterScope& scope,
	std::unordered_map<StringHandle, TypeIndex, StringHash, StringEqual>* sfinae_map) {
	forEachNonPackTemplateParamArgBinding(
		template_param_nodes,
		template_args,
		[&](const TemplateParameterNode& param, const TemplateTypeArg& arg, size_t) {
			if (arg.is_value || arg.is_template_template_arg)
				return;
			auto& type_info = registerTemplateTypeBinding(param.nameHandle(), arg);
			scope.addParameter(&type_info);
			if (sfinae_map)
				(*sfinae_map)[type_info.name()] = arg.type_index;
		});
}

void registerTypeParamsInScope(
	std::span<const TemplateParameterNode> template_param_nodes,
	std::span<const TemplateTypeArg> template_args,
	FlashCpp::TemplateParameterScope& scope) {
	forEachNonPackTemplateParamArgBinding(
		template_param_nodes,
		template_args,
		[&](const TemplateParameterNode& param, const TemplateTypeArg& arg, size_t) {
			if (arg.is_value || arg.is_template_template_arg)
				return;
			auto& type_info = registerTemplateTypeBinding(param.nameHandle(), arg);
			scope.addParameter(&type_info);
		});
}

void registerTypeParamsInScope(
	std::span<const TemplateParameterNode> template_param_nodes,
	std::span<const TemplateTypeArg> template_args,
	FlashCpp::TemplateParameterScope& scope,
	std::unordered_map<StringHandle, TypeIndex, StringHash, StringEqual>* sfinae_map) {
	forEachNonPackTemplateParamArgBinding(
		template_param_nodes,
		template_args,
		[&](const TemplateParameterNode& param, const TemplateTypeArg& arg, size_t) {
			if (arg.is_value || arg.is_template_template_arg)
				return;
			auto& type_info = registerTemplateTypeBinding(param.nameHandle(), arg);
			scope.addParameter(&type_info);
			if (sfinae_map)
				(*sfinae_map)[type_info.name()] = arg.type_index;
		});
}

// ─────────────────────────────────────────────────────────────────────────────
// registerOuterBindingInScope
// ─────────────────────────────────────────────────────────────────────────────
// Register the outer-class template parameter bindings (e.g., T→int carried by
// OuterTemplateBinding) into getTypesByNameMap() and the given TemplateParameterScope.
// Optionally also populates sfinae_map for the SFINAE trailing-return path.
// Called from both the body-reparse and SFINAE paths of
// try_instantiate_member_function_template_explicit / _core.
// ─────────────────────────────────────────────────────────────────────────────
void registerOuterBindingInScope(
	const OuterTemplateBinding& outer_binding,
	FlashCpp::TemplateParameterScope& scope,
	std::unordered_map<StringHandle, TypeIndex, StringHash, StringEqual>* sfinae_map) {
	auto register_type_binding = [&](StringHandle param_name, const TemplateTypeArg& arg, uint32_t size) -> TypeInfo& {
		if (arg.type_index.is_valid()) {
			return add_type_alias_copy(
				param_name,
				arg.type_index.withCategory(arg.typeEnum()),
				size);
		}
		return add_template_param_type(param_name, arg.typeEnum(), size);
	};
	for (size_t i = 0; i < outer_binding.param_names.size() && i < outer_binding.param_args.size(); ++i) {
		const TemplateTypeArg& arg = outer_binding.param_args[i];
		uint32_t size = get_type_size_bits(arg.typeEnum());
		if (const TypeInfo* arg_type_info = tryGetTypeInfo(arg.type_index))
			size = static_cast<uint32_t>(arg_type_info->sizeInBits().value);
		auto& type_info = register_type_binding(
			outer_binding.param_names[i], arg, size);
		scope.addParameter(&type_info);
		if (sfinae_map)
			(*sfinae_map)[type_info.name()] = arg.type_index;
	}
}

// ─────────────────────────────────────────────────────────────────────────────
// populateTemplateParamSubstitutions
// ─────────────────────────────────────────────────────────────────────────────
// Populate a TemplateParamSubstitution vector from a normalized template
// environment for body-reparse paths. Non-type and template-template entries
// are converted to value/type/template-template substitutions so parse_block()
// can resolve references like "return N;" without touching getTypesByNameMap().
// ─────────────────────────────────────────────────────────────────────────────
void Parser::populateTemplateParamSubstitutions(
	TemplateVector<TemplateParamSubstitution, 4>& subs,
	const TemplateEnvironment& environment) {
	for (const TemplateBinding& binding : environment.bindings) {
		for (const TemplateTypeArg& arg : binding.args) {
			if (arg.is_template_template_arg) {
			}
		}
	}
	auto make_substitution = [](StringHandle param_name, const TemplateTypeArg& arg) {
		TemplateParamSubstitution subst;
		subst.param_name = param_name;
		if (arg.is_template_template_arg) {
			subst.is_template_template_param = true;
			subst.concrete_template_name = arg.template_name_handle;
			subst.concrete_template_decl_id = arg.template_decl_id;
			subst.concrete_template_owner = arg.template_owner_specialization;
			return subst;
		}
		if (arg.is_value) {
			subst.is_value_param = true;
			subst.value = arg.value;
			subst.value_type = arg.typeEnum();
			if (arg.has_typed_value_identity)
				subst.typed_value_identity = *arg.typedValueIdentity();
			return subst;
		}
		subst.is_type_param = true;
		subst.substituted_type = arg;
		return subst;
	};
	forEachEnvironmentBinding(
		environment,
		[&](const TemplateBinding& binding) {
			if (binding.is_pack) {
				TemplateParamSubstitution pack_substitution;
				pack_substitution.param_name = binding.name;
				pack_substitution.is_pack = true;
				pack_substitution.pack_args.assign(
					binding.args.begin(),
					binding.args.end());
				FLASH_LOG_FORMAT(
					Templates,
					Debug,
					"Registered template parameter pack substitution '{}' with {} argument(s)",
					StringTable::getStringView(binding.name),
					binding.args.size());
				subs.push_back(std::move(pack_substitution));
				return;
			}
			if (binding.args.empty()) {
				return;
			}
			TemplateTypeArg arg = binding.args.front();
			if (binding.kind == TemplateParameterKind::Template) {
				arg.is_template_template_arg = true;
				if (!arg.template_name_handle.isValid()) {
					if (arg.type_index.is_valid()) {
						if (const TypeInfo* ti = tryGetTypeInfo(arg.type_index)) {
							arg.template_name_handle = ti->name_;
						}
					}
					if (!arg.template_name_handle.isValid() && arg.dependent_name.isValid()) {
						arg.template_name_handle = arg.dependent_name;
					}
				}
			}
			subs.push_back(make_substitution(binding.name, arg));
		});
}
// ─────────────────────────────────────────────────────────────────────────────
// Shared helper: re-parse a template function body with concrete argument
// substitution and set the result as new_func_ref's definition.
//
// Called by both try_instantiate_template_explicit and try_instantiate_single_template
// after cycle detection has passed.  Pack-parameter state management and cycle
// detection remain the responsibility of the callers because they differ
// between the two paths.
void Parser::reparse_template_function_body(
	FunctionDeclarationNode& new_func_ref,
	const FunctionDeclarationNode& func_decl,
	std::span<const TemplateParameterNode> template_params,
	std::span<const TemplateTypeArg> template_args,
	TemplateDeclId template_decl_id) {
	// Depth guard: function-template body replay can recursively re-enter via
	// expressions inside the body that instantiate further templates.  libstdc++
	// headers like <string_view>, <vector>, and <iterator> reach dozens of nested
	// replay frames through iterator_traits / __normal_iterator SFINAE chains,
	// and each frame carries substantial parser state, quickly exhausting the
	// thread's 16MB stack.  Bail out cleanly before we hit the guard page so the
	// caller sees an error instead of a SIGSEGV.
	static size_t s_body_replay_depth = 0;
	static bool s_body_replay_depth_warned = false;
	static constexpr size_t MAX_BODY_REPLAY_DEPTH = 24;
	++s_body_replay_depth;
	struct DepthGuard {
		~DepthGuard() {
			if (--s_body_replay_depth == 0) {
				s_body_replay_depth_warned = false;
			}
		}
	} depth_guard;
	if (s_body_replay_depth > MAX_BODY_REPLAY_DEPTH) {
		if (!s_body_replay_depth_warned) {
			FLASH_LOG(Templates, Error, "Max template function body replay depth (", MAX_BODY_REPLAY_DEPTH,
					  ") exceeded. Possible recursive template instantiation in function body.");
			s_body_replay_depth_warned = true;
		}
		return;
	}
	// pack_param_info_ must be set up by the caller before entering here.
	// Both callers (try_instantiate_template_explicit and try_instantiate_single_template)
	// correctly compute it from the expanded parameter list and own the save/restore
	// lifecycle around this call.  We do not touch pack_param_info_ here to avoid
	// duplicating that logic with a version that is broken for complex pack types such as
	// std::pair<Args,int>... (where type_name != tparam.name()).

	// Collect parameter names and register TypeInfo entries for type params.
	FlashCpp::TemplateParameterScope template_scope;
	// Published function templates parse their bodies only during replay. Keep
	// the published owner active for this body window so replayed type
	// parameters receive the same canonical TemplateParameter stamp as the
	// declaration. Empty IDs deliberately clear an enclosing context for the
	// still-deferred member-template families.
	FlashCpp::ScopedStateCopy guard_active_template_decl(active_template_decl_id_);
	active_template_decl_id_ = template_decl_id;
	FlashCpp::ScopedStateCopy guard_published_function_body_replay(
		is_replaying_published_function_template_body_);
	is_replaying_published_function_template_body_ = true;
	FlashCpp::ScopedStateCopy guard_function_template_local_class_owner(
		active_function_template_local_class_owner_);
	const Token function_token = func_decl.decl_node().identifier_token();
	active_function_template_local_class_owner_ = {
		template_decl_id,
		new_func_ref.namespace_handle(),
		function_token,
		template_args};
	TemplateParamNameVector param_names;
	param_names.reserve(template_params.size());
	for (const TemplateParameterNode& template_param : template_params) {
		param_names.push_back(template_param.nameHandle());
	}
	registerTypeParamsInScope(template_params, template_args, template_scope);

	// Save lexer position and function context.
	SaveHandle current_pos = save_token_position();
	FlashCpp::ScopedState guard_current_function(current_function_);

	// Restore lexer to the template body start.
	restore_lexer_position_only(func_decl.template_body_position());

	const int entered_namespace_count = enterSourceNamespaceScopes(func_decl.namespace_handle());
	auto exit_source_namespace = ScopeGuard([&]() {
		exitSourceNamespaceScopes(entered_namespace_count);
	});

	// Enter function scope, set current function, register parameters.
	gSymbolTable.enter_scope(ScopeType::Function);
	current_function_ = &new_func_ref;
	for (const auto& param : new_func_ref.parameter_nodes()) {
		if (param.is<DeclarationNode>()) {
			gSymbolTable.insert(param.as<DeclarationNode>().identifier_token().value(), param);
		}
	}

	// Populate template_param_substitutions_ so the body parser can resolve
	// non-type params (e.g., "return N;") and type params used in variable
	// template instantiations inside the body.
	{
		FlashCpp::ScopedState guard_subs(template_param_substitutions_);
		TemplateInstantiationContext substitution_context = buildTemplateInstantiationContext(
			template_params,
			template_args,
			nullptr,
			currentTemplateSubstitutionFailurePolicy());
		TemplateEnvironment& substitution_environment = substitution_context.environment;
		populateTemplateParamSubstitutions(template_param_substitutions_, substitution_environment);

		// Phase 1 (C++20 [temp.res]/9): record the template body's opening-brace line so
		// createBoundIdentifier can detect names that were not visible at definition time.
		{
			SaveHandle body_position = func_decl.template_body_position();
			if (body_position < saved_tokens_.size() && saved_tokens_[body_position].has_value()) {
				const SavedToken& saved_token = *saved_tokens_[body_position];
				phase1_cutoff_line_ = saved_token.current_token_.line();
				phase1_cutoff_file_idx_ = saved_token.current_token_.file_index();
				phase1_violation_token_.reset();
			}
		}
		TemplateDefinitionLookupContext definition_lookup_context;
		definition_lookup_context.setDefinitionLocation(
			SourceLocation::fromParts(
				phase1_cutoff_line_,
				0,
				phase1_cutoff_file_idx_));
		definition_lookup_context.definition_namespace = gSymbolTable.get_current_namespace_handle();
		if (current_function_ != nullptr && !current_function_->parent_struct_name().empty()) {
			definition_lookup_context.current_instantiation_name =
				StringTable::getOrInternStringHandle(current_function_->parent_struct_name());
		}
		substitution_context.definition_lookup_context = definition_lookup_context.is_valid()
			? &definition_lookup_context
			: nullptr;
		ScopedDefinitionLookupContext ctx_scope(
			current_template_definition_lookup_context_,
			substitution_context.definition_lookup_context);

		// Parse the body, substitute template parameters, then install as definition.
		{
			FlashCpp::ScopedState guard_param_names(currentTemplateParamState());
			for (const auto& pn : param_names) {
				pushCurrentTemplateParamName(pn);
			}

			auto block_result = parse_function_body();  // handles function-try-blocks
			if (!block_result.is_error() && block_result.node().has_value()) {
				new_func_ref.set_definition(
					substituteTemplateParameters(*block_result.node(), substitution_context));
			}
		}  // current_template_param_names_ restored here by ScopedState
	} // template_param_substitutions_ restored here by ScopedState

	// Clean up scope.
	current_function_ = nullptr;
	gSymbolTable.exit_scope();
	restore_lexer_position_only(current_pos);
	discard_saved_token(current_pos);

	// Check for Phase 1 violations (after full cleanup so RAII guards are still in scope).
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
	// template_scope RAII guard removes TypeInfo entries automatically.
}

namespace {
void collectDependentTemplateParamNamesFromTemplateArgRecursive(
	const TypeInfo::TemplateArgInfo& pattern_arg,
	const std::unordered_map<StringHandle, const TemplateParameterNode*, StringHash, StringEqual>&
		tparam_nodes_by_name,
	StringHandle& primary_name,
	std::unordered_set<StringHandle, StringHash, StringEqual>& dependent_param_names) {
	if (pattern_arg.dependent_name.isValid()) {
		auto param_it = tparam_nodes_by_name.find(pattern_arg.dependent_name);
		if (param_it != tparam_nodes_by_name.end()) {
			dependent_param_names.insert(pattern_arg.dependent_name);
			if (!primary_name.isValid()) {
				primary_name = pattern_arg.dependent_name;
			}
		}
	}

	const TypeInfo* nested_pattern_info = tryGetTypeInfo(pattern_arg.type_index);
	if (nested_pattern_info == nullptr || !nested_pattern_info->isTemplateInstantiation()) {
		return;
	}

	for (const auto& nested_arg : nested_pattern_info->templateArgs()) {
		collectDependentTemplateParamNamesFromTemplateArgRecursive(
			nested_arg,
			tparam_nodes_by_name,
			primary_name,
			dependent_param_names);
	}
}

std::optional<TemplateTypeArg> extractNestedTemplateArgFromTemplateArgRecursive(
	const TypeInfo::TemplateArgInfo& pattern_arg,
	const TypeInfo::TemplateArgInfo& concrete_arg,
	StringHandle dependent_name) {
	if (pattern_arg.dependent_name == dependent_name) {
		if (concrete_arg.is_value) {
			return TemplateTypeArg::makeValue(concrete_arg.intValue(), concrete_arg.typeEnum());
		}
		return TemplateTypeArg::makeTypeSpecifier(*makeTypeSpecifierFromTemplateArgInfo(concrete_arg, Token()));
	}

	const TypeInfo* nested_pattern_info = tryGetTypeInfo(pattern_arg.type_index);
	const TypeInfo* nested_concrete_info = tryGetTypeInfo(concrete_arg.type_index);
	if (nested_pattern_info == nullptr || nested_concrete_info == nullptr ||
		!nested_pattern_info->isTemplateInstantiation() ||
		!nested_concrete_info->isTemplateInstantiation() ||
		nested_pattern_info->baseTemplateName() != nested_concrete_info->baseTemplateName()) {
		return std::nullopt;
	}

	const auto& pattern_args = nested_pattern_info->templateArgs();
	const auto& concrete_args = nested_concrete_info->templateArgs();
	for (size_t i = 0; i < pattern_args.size() && i < concrete_args.size(); ++i) {
		auto nested_match = extractNestedTemplateArgFromTemplateArgRecursive(
			pattern_args[i],
			concrete_args[i],
			dependent_name);
		if (nested_match.has_value()) {
			return nested_match;
		}
	}

	return std::nullopt;
}

const TemplateParameterNode* findTemplateParameterByName(
	std::span<const TemplateParameterNode> template_params,
	StringHandle name) {
	const auto it = std::ranges::find(
		template_params,
		name,
		&TemplateParameterNode::nameHandle);
	return it == template_params.end() ? nullptr : &*it;
}

template <typename DeductionMap>
bool recordDeducedTemplateType(
	DeductionMap& deductions,
	StringHandle name,
	const TemplateTypeArg& argument) {
	if constexpr (requires { deductions.emplace(name, argument); }) {
		auto [existing, inserted] = deductions.emplace(name, argument);
		return inserted || existing->second == argument;
	} else {
		const auto existing = std::ranges::find(
			deductions,
			name,
			&NamedTemplateTypeDeduction::name);
		if (existing != deductions.end()) {
			return existing->argument == argument;
		}
		deductions.push_back(NamedTemplateTypeDeduction{name, argument});
		return true;
	}
}

template <typename PackCollection>
TemplateArgumentVector* findDeducedTemplateArgPack(
	PackCollection& packs,
	StringHandle name) {
	if constexpr (requires { packs.find(name); }) {
		auto existing = packs.find(name);
		return existing == packs.end() ? nullptr : &existing->second;
	} else {
		auto existing = std::ranges::find(
			packs,
			name,
			&NamedTemplateArgPackDeduction::name);
		return existing == packs.end() ? nullptr : &existing->arguments;
	}
}

template <typename PackCollection>
TemplateArgumentVector& getOrCreateDeducedTemplateArgPack(
	PackCollection& packs,
	StringHandle name) {
	if constexpr (requires { packs.try_emplace(name); }) {
		return packs.try_emplace(name).first->second;
	} else {
		if (TemplateArgumentVector* existing =
				findDeducedTemplateArgPack(packs, name)) {
			return *existing;
		}
		packs.push_back(NamedTemplateArgPackDeduction{name, {}});
		return packs.back().arguments;
	}
}

template <typename PackEntry>
StringHandle getDeducedTemplateArgPackName(const PackEntry& entry) {
	if constexpr (requires { entry.first; }) {
		return entry.first;
	} else {
		return entry.name;
	}
}

template <typename PackEntry>
TemplateArgumentVector& getDeducedTemplateArgPackArguments(PackEntry& entry) {
	if constexpr (requires { entry.second; }) {
		return entry.second;
	} else {
		return entry.arguments;
	}
}

template <typename DeductionMap, typename PackMap>
std::optional<bool> preDeduceTemplateArgsFromTemplateArgRecursive(
	const TypeInfo::TemplateArgInfo& pattern_arg,
	const TypeInfo::TemplateArgInfo& concrete_arg,
	std::span<const TemplateParameterNode> template_params,
	DeductionMap& param_name_to_arg,
	PackMap& param_name_to_pack_args,
	int recursion_depth);

template <typename PackMap>
bool mergeDeducedTemplateArgPacks(
	PackMap& destination,
	PackMap& source,
	int recursion_depth) {
	for (auto& source_entry : source) {
		const StringHandle pack_name =
			getDeducedTemplateArgPackName(source_entry);
		TemplateArgumentVector& deduced_args =
			getDeducedTemplateArgPackArguments(source_entry);
		TemplateArgumentVector* existing_args =
			findDeducedTemplateArgPack(destination, pack_name);
		if (existing_args == nullptr) {
			if constexpr (requires { destination.try_emplace(pack_name); }) {
				destination.emplace(pack_name, std::move(deduced_args));
			} else {
				destination.push_back(NamedTemplateArgPackDeduction{
					pack_name,
					std::move(deduced_args)});
			}
		} else if (!std::ranges::equal(*existing_args, deduced_args)) {
			FLASH_LOG_FORMAT(
				Templates,
				Error,
				"[depth={}]: Conflicting deduction for template parameter pack '{}'",
				recursion_depth,
				StringTable::getStringView(pack_name));
			return false;
		}
	}
	return true;
}

template <typename DeductionMap, typename PackMap>
std::optional<bool> preDeduceTemplateArgsFromTemplateArgLists(
	std::span<const TypeInfo::TemplateArgInfo> pattern_args,
	std::span<const TypeInfo::TemplateArgInfo> concrete_args,
	std::span<const TemplateParameterNode> template_params,
	DeductionMap& param_name_to_arg,
	PackMap& param_name_to_pack_args,
	int recursion_depth) {
	bool produced_deduction = false;
	size_t concrete_index = 0;
	for (size_t pattern_index = 0;
		 pattern_index < pattern_args.size();
		 ++pattern_index) {
		const auto& pattern_arg = pattern_args[pattern_index];
		const TemplateParameterNode* template_param =
			findTemplateParameterByName(template_params, pattern_arg.dependent_name);
		const bool expands_template_pack =
			pattern_arg.is_pack &&
			template_param != nullptr &&
			template_param->is_variadic();
		const size_t trailing_pattern_count = pattern_args.size() - pattern_index - 1;
		if (expands_template_pack &&
			concrete_args.size() - concrete_index < trailing_pattern_count) {
			return std::nullopt;
		}
		if (!expands_template_pack && concrete_index >= concrete_args.size()) {
			return std::nullopt;
		}
		const size_t concrete_end = expands_template_pack
			? concrete_args.size() - trailing_pattern_count
			: concrete_index + 1;
		PackMap expansion_pack_args;
		PackMap& target_pack_args = expands_template_pack
			? expansion_pack_args
			: param_name_to_pack_args;
		for (; concrete_index < concrete_end; ++concrete_index) {
			auto nested_result = preDeduceTemplateArgsFromTemplateArgRecursive(
				pattern_arg,
				concrete_args[concrete_index],
				template_params,
				param_name_to_arg,
				target_pack_args,
				recursion_depth);
			if (!nested_result.has_value()) {
				return std::nullopt;
			}
			produced_deduction = produced_deduction || *nested_result;
		}
		if (expands_template_pack &&
			!mergeDeducedTemplateArgPacks(
				param_name_to_pack_args,
				expansion_pack_args,
				recursion_depth)) {
			return std::nullopt;
		}
	}
	if (concrete_index != concrete_args.size()) {
		return std::nullopt;
	}
	return produced_deduction;
}

template <typename DeductionMap, typename PackMap>
std::optional<bool> preDeduceTemplateArgsFromTemplateArgRecursive(
	const TypeInfo::TemplateArgInfo& pattern_arg,
	const TypeInfo::TemplateArgInfo& concrete_arg,
	std::span<const TemplateParameterNode> template_params,
	DeductionMap& param_name_to_arg,
	PackMap& param_name_to_pack_args,
	int recursion_depth) {
	bool produced_deduction = false;

	if (pattern_arg.dependent_name.isValid()) {
		const TemplateParameterNode* template_param =
			findTemplateParameterByName(template_params, pattern_arg.dependent_name);
		if (template_param != nullptr) {
			TemplateTypeArg new_arg = concrete_arg.is_value
				? TemplateTypeArg::makeValue(concrete_arg.intValue(), concrete_arg.typeEnum())
				: TemplateTypeArg::makeTypeSpecifier(*makeTypeSpecifierFromTemplateArgInfo(concrete_arg, Token()));
			if (template_param->is_variadic()) {
				getOrCreateDeducedTemplateArgPack(
					param_name_to_pack_args,
					pattern_arg.dependent_name)
					.push_back(std::move(new_arg));
			} else {
				if (!recordDeducedTemplateType(
						param_name_to_arg,
						pattern_arg.dependent_name,
						new_arg)) {
					FLASH_LOG_FORMAT(Templates, Error,
									 "[depth={}]: Conflicting deduction for template param '{}'",
									 recursion_depth,
									 StringTable::getStringView(pattern_arg.dependent_name));
					return std::nullopt;
				}
			}
			produced_deduction = true;
		}
	}

	const TypeInfo* nested_pattern_info = tryGetTypeInfo(pattern_arg.type_index);
	const TypeInfo* nested_concrete_info = tryGetTypeInfo(concrete_arg.type_index);
	if (nested_pattern_info == nullptr || nested_concrete_info == nullptr ||
		!nested_pattern_info->isTemplateInstantiation() ||
		!nested_concrete_info->isTemplateInstantiation() ||
		nested_pattern_info->baseTemplateName() != nested_concrete_info->baseTemplateName()) {
		return produced_deduction;
	}

	const auto& pattern_args = nested_pattern_info->templateArgs();
	const auto& concrete_args = nested_concrete_info->templateArgs();
	auto nested_result = preDeduceTemplateArgsFromTemplateArgLists(
		std::span<const TypeInfo::TemplateArgInfo>(pattern_args.data(), pattern_args.size()),
		std::span<const TypeInfo::TemplateArgInfo>(concrete_args.data(), concrete_args.size()),
		template_params,
		param_name_to_arg,
		param_name_to_pack_args,
		recursion_depth);
	if (!nested_result.has_value()) {
		return std::nullopt;
	}
	return produced_deduction || *nested_result;
}
}

void Parser::collectDependentTemplateParamNamesFromType(
	TypeIndex pattern_type_index,
	const std::unordered_map<StringHandle, const TemplateParameterNode*, StringHash, StringEqual>&
		tparam_nodes_by_name,
	StringHandle& primary_name,
	std::unordered_set<StringHandle, StringHash, StringEqual>& dependent_param_names) {
	const TypeInfo* pattern_info = tryGetTypeInfo(pattern_type_index);
	if (pattern_info == nullptr) {
		return;
	}
	if (!primary_name.isValid()) {
		StringHandle direct_name = pattern_info->name();
		if (tparam_nodes_by_name.count(direct_name)) {
			primary_name = direct_name;
			dependent_param_names.insert(direct_name);
		}
	}
	if (!pattern_info->isTemplateInstantiation()) {
		return;
	}
	for (const auto& pattern_arg : pattern_info->templateArgs()) {
		collectDependentTemplateParamNamesFromTemplateArgRecursive(
			pattern_arg,
			tparam_nodes_by_name,
			primary_name,
			dependent_param_names);
	}
}

std::optional<TemplateTypeArg> Parser::extractNestedTemplateArgForDependentName(
	TypeIndex pattern_type_index,
	TypeIndex concrete_type_index,
	StringHandle dependent_name) {
	const TypeInfo* pattern_info = tryGetTypeInfo(pattern_type_index);
	const TypeInfo* concrete_info = tryGetTypeInfo(concrete_type_index);
	if (pattern_info == nullptr || concrete_info == nullptr ||
		!pattern_info->isTemplateInstantiation() ||
		!concrete_info->isTemplateInstantiation() ||
		pattern_info->baseTemplateName() != concrete_info->baseTemplateName()) {
		return std::nullopt;
	}

	const auto& pattern_args = pattern_info->templateArgs();
	const auto& concrete_args = concrete_info->templateArgs();
	for (size_t i = 0; i < pattern_args.size() && i < concrete_args.size(); ++i) {
		auto nested_match = extractNestedTemplateArgFromTemplateArgRecursive(
			pattern_args[i],
			concrete_args[i],
			dependent_name);
		if (nested_match.has_value()) {
			return nested_match;
		}
	}

	return std::nullopt;
}

std::optional<bool> Parser::preDeduceTemplateArgsFromMatchingTypes(
	const TypeSpecifierNode& pattern_type,
	const TypeSpecifierNode& concrete_type,
	std::span<const TemplateParameterNode> template_params,
	std::unordered_map<StringHandle, TemplateTypeArg, StringHash, StringEqual>& param_name_to_arg,
	DeducedTemplateArgPackMap& param_name_to_pack_args,
	int recursion_depth) {
	const TypeInfo* pattern_info = tryGetTypeInfo(pattern_type.type_index());
	const TypeInfo* concrete_info = tryGetTypeInfo(concrete_type.type_index());
	if (pattern_info == nullptr || concrete_info == nullptr ||
		!pattern_info->isTemplateInstantiation() ||
		!concrete_info->isTemplateInstantiation() ||
		pattern_info->baseTemplateName() != concrete_info->baseTemplateName()) {
		return false;
	}

	bool produced_deduction = false;
	const auto& pattern_args = pattern_info->templateArgs();
	const auto& concrete_args = concrete_info->templateArgs();
	DeducedTemplateArgPackMap slot_pack_args;
	auto deduction_result = preDeduceTemplateArgsFromTemplateArgLists(
		std::span<const TypeInfo::TemplateArgInfo>(pattern_args.data(), pattern_args.size()),
		std::span<const TypeInfo::TemplateArgInfo>(concrete_args.data(), concrete_args.size()),
		template_params,
		param_name_to_arg,
		slot_pack_args,
		recursion_depth);
	if (!deduction_result.has_value()) {
		return std::nullopt;
	}
	produced_deduction = *deduction_result;

	if (!mergeDeducedTemplateArgPacks(
			param_name_to_pack_args,
			slot_pack_args,
			recursion_depth)) {
		return std::nullopt;
	}

	return produced_deduction;
}

std::optional<bool> Parser::preDeduceTemplateArgsFromMatchingTypes(
	const TypeSpecifierNode& pattern_type,
	const TypeSpecifierNode& concrete_type,
	std::span<const TemplateParameterNode> template_params,
	NamedTemplateTypeDeductionVector& param_name_to_arg,
	DeducedTemplateArgPackMap& param_name_to_pack_args,
	int recursion_depth) {
	const TypeInfo* pattern_info = tryGetTypeInfo(pattern_type.type_index());
	const TypeInfo* concrete_info = tryGetTypeInfo(concrete_type.type_index());
	if (pattern_info == nullptr || concrete_info == nullptr ||
		!pattern_info->isTemplateInstantiation() ||
		!concrete_info->isTemplateInstantiation() ||
		pattern_info->baseTemplateName() != concrete_info->baseTemplateName()) {
		return false;
	}

	const auto& pattern_args = pattern_info->templateArgs();
	const auto& concrete_args = concrete_info->templateArgs();
	DeducedTemplateArgPackMap slot_pack_args;
	const auto deduction_result = preDeduceTemplateArgsFromTemplateArgLists(
		std::span<const TypeInfo::TemplateArgInfo>(pattern_args.data(), pattern_args.size()),
		std::span<const TypeInfo::TemplateArgInfo>(concrete_args.data(), concrete_args.size()),
		template_params,
		param_name_to_arg,
		slot_pack_args,
		recursion_depth);
	if (!deduction_result.has_value()) {
		return std::nullopt;
	}

	if (!mergeDeducedTemplateArgPacks(
			param_name_to_pack_args,
			slot_pack_args,
			recursion_depth)) {
		return std::nullopt;
	}
	return deduction_result;
}

std::optional<bool> Parser::preDeduceTemplateArgsFromMatchingTypes(
	const TypeSpecifierNode& pattern_type,
	const TypeSpecifierNode& concrete_type,
	std::span<const TemplateParameterNode> template_params,
	NamedTemplateTypeDeductionVector& param_name_to_arg,
	NamedTemplateArgPackDeductionVector& param_name_to_pack_args,
	int recursion_depth) {
	const TypeInfo* pattern_info = tryGetTypeInfo(pattern_type.type_index());
	const TypeInfo* concrete_info = tryGetTypeInfo(concrete_type.type_index());
	if (pattern_info == nullptr || concrete_info == nullptr ||
		!pattern_info->isTemplateInstantiation() ||
		!concrete_info->isTemplateInstantiation() ||
		pattern_info->baseTemplateName() != concrete_info->baseTemplateName()) {
		return false;
	}

	const auto& pattern_args = pattern_info->templateArgs();
	const auto& concrete_args = concrete_info->templateArgs();
	NamedTemplateArgPackDeductionVector slot_pack_args;
	const auto deduction_result = preDeduceTemplateArgsFromTemplateArgLists(
		std::span<const TypeInfo::TemplateArgInfo>(pattern_args.data(), pattern_args.size()),
		std::span<const TypeInfo::TemplateArgInfo>(concrete_args.data(), concrete_args.size()),
		template_params,
		param_name_to_arg,
		slot_pack_args,
		recursion_depth);
	if (!deduction_result.has_value()) {
		return std::nullopt;
	}

	if (!mergeDeducedTemplateArgPacks(
			param_name_to_pack_args,
			slot_pack_args,
			recursion_depth)) {
		return std::nullopt;
	}
	return deduction_result;
}

std::optional<Parser::CallArgDeductionInfo> Parser::buildDeductionMapFromCallArgs(
	const TemplateParameterVector& template_params,
	std::span<const ASTNode> func_params,
	std::span<const TypeSpecifierNode> arg_types,
	int recursion_depth,
	const std::unordered_map<StringHandle, TemplateTypeArg, StringHash, StringEqual>*
		prebound_template_args) {
	NamedTemplateTypeDeductionVector prebound_deductions;
	if (prebound_template_args != nullptr) {
		prebound_deductions.reserve(prebound_template_args->size());
		for (const auto& [name, argument] : *prebound_template_args) {
			prebound_deductions.push_back(NamedTemplateTypeDeduction{name, argument});
		}
	}
	return buildDeductionMapFromCallArgs(
		template_params,
		func_params,
		arg_types,
		recursion_depth,
		std::span<const NamedTemplateTypeDeduction>(
			prebound_deductions.data(),
			prebound_deductions.size()));
}

std::optional<Parser::CallArgDeductionInfo> Parser::buildDeductionMapFromCallArgs(
	const TemplateParameterVector& template_params,
	std::span<const ASTNode> func_params,
	std::span<const TypeSpecifierNode> arg_types,
	int recursion_depth,
	std::span<const NamedTemplateTypeDeduction> prebound_template_args) {
	CallArgDeductionInfo deduction_info;
	auto& param_name_to_arg = deduction_info.param_name_to_arg;
	for (const NamedTemplateTypeDeduction& prebound : prebound_template_args) {
		param_name_to_arg.emplace(prebound.name, prebound.argument);
	}
	auto& pre_deduced_arg_indices = deduction_info.pre_deduced_arg_indices;
	auto& func_param_to_call_arg_index = deduction_info.func_param_to_call_arg_index;

	// Build map of template parameter names for O(1) lookup; also used by the
	// direct-param pre-deduction pass below to identify which function-param
	// types correspond to template type parameters.
	std::unordered_map<StringHandle, const TemplateParameterNode*, StringHash, StringEqual> tparam_nodes_by_name;
	for (const auto& tparam_node : template_params) {
		tparam_nodes_by_name.emplace(tparam_node.nameHandle(), &tparam_node);
	}

	auto getNonTypeTemplateParamCategoryOrInt = [&](StringHandle param_name) -> TypeCategory {
		auto it = tparam_nodes_by_name.find(param_name);
		if (it == tparam_nodes_by_name.end() || it->second->kind() != TemplateParameterKind::NonType ||
			!it->second->has_type()) {
			return TypeCategory::Int;
		}
		return it->second->type_specifier_node().type();
	};

	auto recordPreDeducedArg = [&](StringHandle param_name, const TemplateTypeArg& new_arg,
								  std::string_view kind_label, std::string_view value_label) -> bool {
		auto [it, inserted] = param_name_to_arg.emplace(param_name, new_arg);
		if (!inserted && !(it->second == new_arg)) {
			FLASH_LOG_FORMAT(Templates, Error,
							 "[depth={}]: Conflicting deduction for {} param '{}'",
							 recursion_depth, kind_label, StringTable::getStringView(param_name));
			return false;
		}
		if (inserted) {
			FLASH_LOG_FORMAT(Templates, Trace,
							 "[depth={}]: Pre-deduced {} param '{}' = {}",
							 recursion_depth, kind_label, StringTable::getStringView(param_name), value_label);
		}
		return true;
	};

	auto tryMatchArrayBoundExpression =
		[&](const ASTNode& bound_expr, size_t concrete_bound) -> bool {
		std::unordered_map<TypeIndex, TemplateTypeArg> type_substitution_map;
		std::unordered_map<std::string_view, int64_t> nontype_substitution_map;
		for (const auto& [name, deduced_arg] : param_name_to_arg) {
			if (deduced_arg.is_value) {
				nontype_substitution_map[StringTable::getStringView(name)] = deduced_arg.value;
			}
		}

		ASTNode substituted_expr = substitute_template_params_in_expression(
			bound_expr, type_substitution_map, nontype_substitution_map, StringHandle{});

		if (substituted_expr.is<ExpressionNode>()) {
			const ExpressionNode& substituted_node = substituted_expr.as<ExpressionNode>();
			if (std::holds_alternative<IdentifierNode>(substituted_node)) {
				StringHandle dependent_name = StringTable::getOrInternStringHandle(
					std::get<IdentifierNode>(substituted_node).name());
				auto param_it = tparam_nodes_by_name.find(dependent_name);
				if (param_it != tparam_nodes_by_name.end() &&
					param_it->second->kind() == TemplateParameterKind::NonType) {
					TemplateTypeArg new_arg = TemplateTypeArg::makeValue(
						static_cast<int64_t>(concrete_bound),
						getNonTypeTemplateParamCategoryOrInt(dependent_name));
					return recordPreDeducedArg(
						dependent_name,
						new_arg,
						"non-type",
						std::to_string(static_cast<unsigned long long>(concrete_bound)));
				}
			}
		}

		ConstExpr::EvaluationContext eval_ctx(gSymbolTable, *this);
		eval_ctx.template_environment.bindings.reserve(param_name_to_arg.size());
		for (const auto& [deduced_name, deduced_arg] : param_name_to_arg) {
			TemplateBinding binding;
			binding.name = deduced_name;
			binding.kind = deduced_arg.is_template_template_arg
				? TemplateParameterKind::Template
				: (deduced_arg.is_value ? TemplateParameterKind::NonType : TemplateParameterKind::Type);
			binding.is_pack = false;
			binding.args.push_back(deduced_arg);
			eval_ctx.template_environment.bindings.push_back(std::move(binding));
		}
		auto eval_result = ConstExpr::Evaluator::evaluate(substituted_expr, eval_ctx);
		return eval_result.success() &&
			   eval_result.as_int() == static_cast<int64_t>(concrete_bound);
	};

	auto countRequiredFunctionArgsAfter = [&](size_t start_index) {
		size_t required_args = 0;
		for (size_t param_index = start_index; param_index < func_params.size(); ++param_index) {
			if (!func_params[param_index].is<DeclarationNode>()) {
				continue;
			}
			const auto& param_decl = func_params[param_index].as<DeclarationNode>();
			if (param_decl.is_parameter_pack() || param_decl.has_default_value()) {
				continue;
			}
			++required_args;
		}
		return required_args;
	};
	func_param_to_call_arg_index.assign(func_params.size(), SIZE_MAX);
	size_t call_arg_index = 0;
	size_t abbreviated_auto_param_index = 0;
	for (size_t i = 0; i < func_params.size(); ++i) {
		if (!func_params[i].is<DeclarationNode>()) {
			continue;
		}
		const DeclarationNode& func_param_decl = func_params[i].as<DeclarationNode>();
		const TypeSpecifierNode& direct_fp_type = func_param_decl.type_specifier_node();
		if (direct_fp_type.category() == TypeCategory::Auto) {
			while (abbreviated_auto_param_index < template_params.size() &&
				   template_params[abbreviated_auto_param_index].kind() != TemplateParameterKind::Type) {
				++abbreviated_auto_param_index;
			}
			if (abbreviated_auto_param_index < template_params.size()) {
				deduction_info.positional_deducible_param_names.insert(
					template_params[abbreviated_auto_param_index].nameHandle());
				++abbreviated_auto_param_index;
			}
		}
		StringHandle direct_fp_type_name = getStructuredTypeName(direct_fp_type);
		auto direct_param_it = tparam_nodes_by_name.find(direct_fp_type_name);
		if (direct_param_it != tparam_nodes_by_name.end() &&
			direct_param_it->second->kind() == TemplateParameterKind::Type &&
			direct_fp_type.runtime_pointer_depth() == 0) {
			// Only mark a template type parameter as positionally deducible when the
			// function-parameter type is NOT pointer-qualified (i.e. T, T&, const T& etc.).
			// For pointer patterns like U* or U**, the base name U is the underlying type
			// but cannot be deduced positionally without first stripping the extra pointer
			// levels from the call argument.  Positional deduction for these cases would
			// incorrectly bind U=int for a plain-int argument to pick(U*).
			// The legacy pointer-stripping deduction path in tryDeduceCandidate handles
			// these cases correctly, and deduceTemplateCandidateViability will fall back
			// to std::nullopt (SFINAE) when the call arg lacks sufficient pointer depth.
			deduction_info.positional_deducible_param_names.insert(direct_fp_type_name);
		}
		// Function-parameter packs are identified solely by the declarator `...`
		// flag. Nested pack mentions inside a template-id do not make a pack.
		bool is_pack = isTemplateFunctionParameterPack(func_param_decl);
		if (is_pack) {
			size_t required_after = countRequiredFunctionArgsAfter(i + 1);
			deduction_info.function_pack_call_arg_start = call_arg_index;
			deduction_info.function_pack_call_arg_end = arg_types.size() >= required_after
														 ? arg_types.size() - required_after
														 : call_arg_index;
			call_arg_index = deduction_info.function_pack_call_arg_end;
			// Record which template-parameter pack this function-parameter pack expands.
			// The type specifier for e.g. "Ts... args" carries "Ts" as either its token
			// value or its TypeInfo name.  This name is later used by the explicit-deduction
			// loop to gate the call-arg-slice size check on only the matching template pack.
			{
				const TypeSpecifierNode& fp_type = func_param_decl.type_specifier_node();
				// Prioritise TypeInfo::name() over the token handle: for class-template
				// inner member function template pack parameters the token handle is
				// often invalid/empty, while the TypeInfo name is always populated.
				// This matches the priority order used in the detection block above.
				StringHandle pack_type_name = getStructuredTypeName(fp_type);
				if (!tparam_nodes_by_name.count(pack_type_name)) {
					pack_type_name = {};
				}
				collectDependentTemplateParamNamesFromType(
					fp_type.type_index(),
					tparam_nodes_by_name,
					pack_type_name,
					deduction_info.function_pack_dependent_param_names);
				if (pack_type_name.isValid()) {
					deduction_info.function_pack_dependent_param_names.insert(pack_type_name);
				}
				deduction_info.function_pack_template_param_name = pack_type_name;
				deduction_info.function_pack_element_type_index = fp_type.type_index();
				deduction_info.function_pack_element_pattern = fp_type;
			}
			continue;
		}
		if (call_arg_index >= arg_types.size()) {
			break;
		}
		func_param_to_call_arg_index[i] = call_arg_index++;
	}

	for (size_t i = 0; i < func_params.size(); ++i) {
		if (!func_params[i].is<DeclarationNode>())
			continue;
		size_t concrete_arg_index = func_param_to_call_arg_index[i];
		if (concrete_arg_index == SIZE_MAX || concrete_arg_index >= arg_types.size()) {
			continue;
		}
		const DeclarationNode& func_param_decl = func_params[i].as<DeclarationNode>();
		const TypeSpecifierNode& fp_type = func_param_decl.type_specifier_node();
		const TypeSpecifierNode& ca_type = arg_types[concrete_arg_index];
		// If both the function parameter and the call argument are struct template
		// instantiations of the same base template, match their template args pairwise
		// to deduce any template parameters that appear as dependent entries.
		TypeIndex fp_idx = fp_type.type_index();
		TypeIndex ca_idx = ca_type.type_index();
		const TypeInfo* fp_info = tryGetTypeInfo(fp_idx);
		const TypeInfo* ca_info = tryGetTypeInfo(ca_idx);
		if (fp_info && ca_info &&
			fp_info->isTemplateInstantiation() && ca_info->isTemplateInstantiation() &&
			fp_info->baseTemplateName() == ca_info->baseTemplateName()) {
			auto slot_produced_deduction = preDeduceTemplateArgsFromMatchingTypes(
				fp_type,
				ca_type,
				std::span<const TemplateParameterNode>(
					template_params.data(),
					template_params.size()),
				param_name_to_arg,
				deduction_info.param_name_to_pack_args,
				recursion_depth);
			if (!slot_produced_deduction.has_value()) {
				return std::nullopt;
			}
			if (*slot_produced_deduction) {
				pre_deduced_arg_indices.insert(concrete_arg_index);
			}
		}

		if (func_param_decl.is_array() && ca_type.is_array()) {
			const size_t pattern_dim_count = func_param_decl.array_dimension_count();
			const size_t concrete_dim_count = ca_type.array_dimension_count();
			// A pointer-to-array parameter such as `T (*)[N]` decays its array
			// argument one level before matching the pointee bounds. The removed
			// outermost argument bound is not part of T.
			const bool parameter_is_pointer_to_array =
				fp_type.has_pointee_array_declarator() ||
				fp_type.runtime_pointer_depth() > 0;
			const size_t concrete_dim_offset =
				parameter_is_pointer_to_array ? 1 : 0;
			if (pattern_dim_count + concrete_dim_offset <= concrete_dim_count) {
				bool slot_produced_deduction = false;

				TypeIndex array_fp_idx = fp_type.type_index();
				if (const TypeInfo* fp_type_info = tryGetTypeInfo(array_fp_idx)) {
					StringHandle fp_name = fp_type_info->name();
					auto param_it = tparam_nodes_by_name.find(fp_name);
					if (param_it != tparam_nodes_by_name.end() &&
						param_it->second->kind() == TemplateParameterKind::Type &&
						!param_name_to_arg.count(fp_name)) {
						TypeSpecifierNode deduced_element_type = ca_type;
						deduced_element_type.set_reference_qualifier(ReferenceQualifier::None);
						const auto& concrete_dims = ca_type.array_dimensions();
						const size_t remaining_start =
							concrete_dim_offset + pattern_dim_count;
						if (remaining_start <= concrete_dims.size()) {
							std::vector<size_t> remaining_dims(
								concrete_dims.begin() + remaining_start,
								concrete_dims.end());
							deduced_element_type.set_array_dimensions(remaining_dims);
							deduced_element_type.set_pointee_array_declarator(false);
							TemplateTypeArg new_arg = TemplateTypeArg::makeTypeSpecifier(deduced_element_type);
							if (!recordPreDeducedArg(fp_name, new_arg, "type", new_arg.toString())) {
								return std::nullopt;
							}
							slot_produced_deduction = true;
						}
					}
				}

				bool all_dims_matched = true;
				const auto& pattern_dims = func_param_decl.array_dimensions();
				const auto& concrete_dims = ca_type.array_dimensions();
				for (size_t dim_index = 0; dim_index < pattern_dim_count; ++dim_index) {
					if (!tryMatchArrayBoundExpression(
							pattern_dims[dim_index],
							concrete_dims[concrete_dim_offset + dim_index])) {
						all_dims_matched = false;
						break;
					}
					slot_produced_deduction = true;
				}

				if (!all_dims_matched) {
					return std::nullopt;
				}
				if (slot_produced_deduction) {
					pre_deduced_arg_indices.insert(concrete_arg_index);
				}
			}
		}
	}

	// Handle the case where a function parameter IS directly a non-variadic template type
	// parameter (e.g., template<typename T> T func(Widget& w, T b) — T is the 2nd param).
	// Without this, the main loop would naively consume the 1st call argument for T.
	// Deduce non-variadic template type parameters directly from function parameter types.
	// For example, in template<typename T, typename U, typename... Rest> func(T, U, Rest...),
	// T and U can be pre-deduced from call args 0 and 1 respectively.
	// IMPORTANT: Skip variadic FUNCTION parameter packs — those are handled by the main
	// loop's pack-fill path and must not be pre-consumed here.
	// NOTE: We no longer gate this on !has_variadic_tparam. When a template has a variadic
	// type parameter, non-pack function params that directly correspond to non-pack template
	// params can still be safely pre-deduced; only the pack function param slots are skipped.
	for (size_t i = 0; i < func_params.size(); ++i) {
		if (!func_params[i].is<DeclarationNode>())
			continue;
		const DeclarationNode& fp_decl = func_params[i].as<DeclarationNode>();
		// Skip parameter packs — their deduction is handled by the main loop.
		if (fp_decl.is_parameter_pack())
			continue;
		size_t concrete_arg_index = func_param_to_call_arg_index[i];
		if (concrete_arg_index == SIZE_MAX || concrete_arg_index >= arg_types.size()) {
			continue;
		}
		const TypeSpecifierNode& fp_type = fp_decl.type_specifier_node();
		const TypeSpecifierNode& ca_type = arg_types[concrete_arg_index];

		// Deduce through pointer-qualified parameters such as P = T* and A = int*.
		if (fp_type.runtime_pointer_depth() > 0 && !fp_type.is_array() && !fp_decl.is_array()) {
			TypeIndex fp_idx = fp_type.type_index();
			const TypeInfo* fp_type_info = tryGetTypeInfo(fp_idx);
			StringHandle fp_name = fp_type_info != nullptr ? fp_type_info->name() : StringHandle{};
			if (!fp_name.isValid()) {
				fp_name = fp_type.token().handle();
			}
			auto param_it = tparam_nodes_by_name.find(fp_name);
			if (param_it != tparam_nodes_by_name.end() &&
				param_it->second->kind() == TemplateParameterKind::Type &&
				!param_name_to_arg.count(fp_name)) {
				if (ca_type.pointer_depth() < fp_type.pointer_depth()) {
					return std::nullopt;
				}
				TemplateTypeArg new_arg = TemplateTypeArg::makeTypeSpecifier(ca_type);
				new_arg.pointer_depth =
					static_cast<uint8_t>(new_arg.pointer_depth - fp_type.pointer_depth());
				if (!new_arg.pointer_cv_qualifiers.empty()) {
					std::vector<CVQualifier> remaining_pointer_cv;
					const size_t remove_count = std::min<size_t>(
						fp_type.pointer_depth(),
						new_arg.pointer_cv_qualifiers.size());
					for (size_t cv_index = remove_count;
						 cv_index < new_arg.pointer_cv_qualifiers.size();
						 ++cv_index) {
						remaining_pointer_cv.push_back(new_arg.pointer_cv_qualifiers[cv_index]);
					}
					new_arg.pointer_cv_qualifiers = std::move(remaining_pointer_cv);
				}
				if (fp_type.reference_qualifier() == ReferenceQualifier::None) {
					new_arg.ref_qualifier = ReferenceQualifier::None;
				}
				if (!recordPreDeducedArg(fp_name, new_arg, "type", new_arg.toString())) {
					return std::nullopt;
				}
				pre_deduced_arg_indices.insert(concrete_arg_index);
				continue;
			}
		}

		// Only handle directly-typed params (pointer_depth 0 covers T, T&, const T&).
		// Pointer-to-template (T*) cases are handled via substitution elsewhere.
		// Array declarators use a separate deduction path so T in T(&)[N] binds to the
		// element type instead of the whole array type.
		if (fp_type.runtime_pointer_depth() != 0 || fp_type.is_array() || fp_decl.is_array())
			continue;

		StringHandle fp_name = getStructuredTypeName(fp_type);
		if (!fp_name.isValid()) {
			continue;
		}
		if (!tparam_nodes_by_name.count(fp_name))
			continue;  // not a template parameter
		if (param_name_to_arg.count(fp_name))
			continue;  // already deduced

		// Deduce: fp_name -> ca_type (call argument type for this parameter slot)
		TemplateTypeArg new_arg = TemplateTypeArg::makeTypeSpecifier(ca_type);
		if (fp_type.reference_qualifier() == ReferenceQualifier::None) {
			// C++20 [temp.deduct.call]: for by-value parameters, top-level cv/ref on the
			// call argument do not participate in deduction. Keep the underlying type
			// identity, but drop the argument's top-level reference/cv wrapper.
			new_arg.ref_qualifier = ReferenceQualifier::None;
			new_arg.cv_qualifier = CVQualifier::None;
		} else if (fp_type.reference_qualifier() == ReferenceQualifier::LValueReference) {
			// For plain lvalue-reference parameters (T&, const T&), deduction binds T to the
			// referred-to type rather than to a reference type. The parameter's own cv on the
			// referred-to type is ignored, but cv carried by a plain T& argument participates.
			new_arg.ref_qualifier = ReferenceQualifier::None;
			const auto argument_cv = static_cast<uint8_t>(new_arg.cv_qualifier);
			const auto parameter_cv = static_cast<uint8_t>(fp_type.cv_qualifier());
			new_arg.cv_qualifier = static_cast<CVQualifier>(argument_cv & ~parameter_cv);
		} else if (fp_type.reference_qualifier() == ReferenceQualifier::RValueReference) {
			const bool is_forwarding_reference =
				isForwardingReferenceParameter(fp_type, template_params);
			if (is_forwarding_reference) {
				// C++20 [temp.deduct.call]: when P is a forwarding reference and the
				// argument is an lvalue, deduction uses an lvalue reference to the
				// argument type. For an rvalue, T is the non-reference argument type.
				new_arg.ref_qualifier = ca_type.is_lvalue_reference()
					? ReferenceQualifier::LValueReference
					: ReferenceQualifier::None;
				new_arg.cv_qualifier = ca_type.cv_qualifier();
			} else {
				if (ca_type.is_lvalue_reference()) {
					return std::nullopt;
				}
				new_arg.ref_qualifier = ReferenceQualifier::None;
				const auto argument_cv = static_cast<uint8_t>(new_arg.cv_qualifier);
				const auto parameter_cv = static_cast<uint8_t>(fp_type.cv_qualifier());
				new_arg.cv_qualifier = static_cast<CVQualifier>(argument_cv & ~parameter_cv);
			}
		}
		param_name_to_arg.emplace(fp_name, new_arg);
		pre_deduced_arg_indices.insert(concrete_arg_index);
		FLASH_LOG_FORMAT(Templates, Trace,
						 "[depth={}]: Direct-param pre-deduced type param '{}' = type {} from func param {} / call arg {}",
						 recursion_depth, StringTable::getStringView(fp_name),
						 static_cast<int>(ca_type.type()), i, concrete_arg_index);
	}

	return deduction_info;
}

std::optional<Parser::CallArgDeductionInfo> Parser::buildDeductionMapFromCallArgs(
	const TemplateParameterVector& template_params,
	const FunctionDeclarationNode& func_decl,
	std::span<const TypeSpecifierNode> arg_types,
	int recursion_depth,
	const std::unordered_map<StringHandle, TemplateTypeArg, StringHash, StringEqual>* prebound_template_args) {
	return buildDeductionMapFromCallArgs(
		template_params,
		func_decl.parameter_nodes(),
		arg_types,
		recursion_depth,
		prebound_template_args);
}

std::optional<Parser::CallArgDeductionInfo> Parser::buildDeductionMapFromCallArgs(
	const TemplateParameterVector& template_params,
	const FunctionDeclarationNode& func_decl,
	std::span<const TypeSpecifierNode> arg_types,
	int recursion_depth,
	std::span<const NamedTemplateTypeDeduction> prebound_template_args) {
	return buildDeductionMapFromCallArgs(
		template_params,
		func_decl.parameter_nodes(),
		arg_types,
		recursion_depth,
		prebound_template_args);
}

bool Parser::functionTemplateAcceptsCallArgumentCount(
	const FunctionDeclarationNode& func_decl,
	size_t argument_count) {
	const size_t min_required_args = countMinRequiredArgs(func_decl);
	if (argument_count < min_required_args) {
		return false;
	}
	if (func_decl.is_variadic()) {
		return true;
	}

	for (const auto& param_node : func_decl.parameter_nodes()) {
		if (!param_node.is<DeclarationNode>()) {
			continue;
		}
		if (isTemplateFunctionParameterPack(param_node.as<DeclarationNode>())) {
			return true;
		}
	}

	return argument_count <= func_decl.parameter_nodes().size();
}

void Parser::applySubstitutedFunctionParameterArrayBounds(
	DeclarationNode& param_decl,
	std::span<const TemplateParameterNode> template_params,
	std::span<const TemplateTypeArg> template_args) {
	TypeSpecifierNode& type_spec = param_decl.type_specifier_node();
	if (type_spec.has_pointee_array_declarator()) {
		// Substitution/normalize uses pointer object size (64). Indexing needs
		// the element size, matching a directly written `int a[2][3]` parameter.
		TypeSpecifierNode element_spec = type_spec;
		element_spec.set_pointee_array_declarator(false);
		while (element_spec.pointer_depth() > 0) {
			element_spec.remove_pointer_level();
		}
		const int element_size_bits = getTypeSpecSizeBits(element_spec);
		if (element_size_bits > 0) {
			type_spec.set_size_in_bits(element_size_bits);
		}
	}

	if (!param_decl.is_array()) {
		return;
	}

	auto report_unresolved_bound = [&]() {
		throw makeStructuredCompileError(
			context_.diagnostics(),
			DiagnosticId::FunctionTemplateArrayBoundUnresolved,
			DiagnosticSeverity::Error,
			lexer_.getSourceLocation(param_decl.identifier_token()),
			"Function parameter array bound must be a positive constant expression",
			{});
	};

	auto bound_parameter_name = [](const ASTNode& dimension_expr) -> StringHandle {
		if (!dimension_expr.is<ExpressionNode>()) {
			return {};
		}
		const ExpressionNode& expr = dimension_expr.as<ExpressionNode>();
		if (const auto* parameter_ref = std::get_if<TemplateParameterReferenceNode>(&expr)) {
			return parameter_ref->param_name();
		}
		if (const auto* identifier = std::get_if<IdentifierNode>(&expr)) {
			return identifier->getOrInternNameHandle();
		}
		return {};
	};
	auto try_resolve_dimension = [&](const ASTNode& dimension_expr) -> std::optional<size_t> {
		const StringHandle dimension_parameter_name = bound_parameter_name(dimension_expr);
		if (dimension_parameter_name.isValid()) {
			if (const TemplateTypeArg* arg = findTemplateArgByName(
					StringTable::getStringView(dimension_parameter_name),
					template_params,
					template_args);
				arg != nullptr && arg->is_value && arg->value > 0) {
				return static_cast<size_t>(arg->value);
			}
		}
		const std::optional<TemplateTypeArg> bound = evaluateDependentNTTPExpression(dimension_expr, template_params, template_args);
		if (!bound.has_value() || !bound->is_value || bound->value <= 0) {
			return std::nullopt;
		}
		return static_cast<size_t>(bound->value);
	};
	auto resolve_dimension = [&](const ASTNode& dimension_expr) -> size_t {
		const std::optional<size_t> resolved = try_resolve_dimension(dimension_expr);
		if (!resolved.has_value()) {
			report_unresolved_bound();
		}
		return *resolved;
	};

	// C++20 [dcl.ptr]/1: a pointer-to-array parameter (`T (*p)[N]`) keeps its
	// bounds on the pointee as an ordered declarator. A dependent bound is stored
	// as an unevaluated array component plus the declaration's bound expression,
	// so resolve it for the instantiated signature. A bound that stays dependent
	// keeps the component unevaluated and the canonical encoder fails closed.
	if (type_spec.has_pointee_array_declarator() && type_spec.has_ordered_declarator() && !param_decl.array_dimensions().empty()) {
		size_t array_components = 0;
		for (const DeclaratorComponent& component : type_spec.declarator_components()) {
			if (component.kind == DeclaratorComponentKind::Array || component.kind == DeclaratorComponentKind::UnknownBoundArray) {
				++array_components;
			}
		}
		if (array_components == param_decl.array_dimensions().size() &&
			resolveOrderedDeclaratorArrayBounds(type_spec, param_decl.array_dimensions(), try_resolve_dimension)) {
			param_decl.set_array_dimensions({});
		}
		return;
	}

	if (type_spec.is_reference() || type_spec.is_rvalue_reference()) {
		// A reference-to-array parameter keeps its bound outside the reference,
		// but the instantiated type specifier can arrive as a bare T&. Publish
		// the resolved bounds there so canonical identity sees the array.
		if (type_spec.array_dimensions().empty()) {
			std::vector<size_t> resolved_dims;
			resolved_dims.reserve(param_decl.array_dimension_count());
			for (const auto& dimension : param_decl.array_dimensions()) {
				resolved_dims.push_back(resolve_dimension(dimension));
			}
			if (!resolved_dims.empty()) {
				type_spec.set_array_dimensions(resolved_dims);
			}
			param_decl.set_array_dimensions({});
		}
		return;
	}

	if (param_decl.array_dimension_count() <= 1) {
		return;
	}
	if (!type_spec.has_pointee_array_declarator() || !type_spec.array_dimensions().empty()) {
		return;
	}

	std::vector<size_t> resolved_dims;
	const auto dimensions = param_decl.array_dimensions();
	resolved_dims.reserve(dimensions.size() - 1);
	for (size_t i = 1; i < dimensions.size(); ++i) {
		resolved_dims.push_back(resolve_dimension(dimensions[i]));
	}
	if (!resolved_dims.empty()) {
		type_spec.set_pointee_array_dimensions(resolved_dims);
	}
	param_decl.set_array_dimensions({});
}

bool Parser::materializeTemplateFunctionParameters(
	FunctionDeclarationNode& new_func_ref,
	const FunctionTemplateInstantiationContext& instantiation_context,
	const FunctionTemplateBindingData& binding_data,
	FunctionTemplateInstantiationFlags instantiation_flags) {
	const FunctionDeclarationNode& func_decl = instantiation_context.func_decl;
	std::span<const TemplateParameterNode> template_params = instantiation_context.template_params;
	std::span<const TemplateTypeArg> template_args = instantiation_context.template_args;
	const std::span<const TypeSpecifierNode>* arg_types = binding_data.arg_types;
	const std::span<const size_t>* template_param_arg_starts = binding_data.template_param_arg_starts;
	const std::span<const size_t>* template_param_arg_counts = binding_data.template_param_arg_counts;
	const std::optional<CallArgDeductionInfo>* deduction_info = binding_data.deduction_info;
	const int recursion_depth = instantiation_context.recursion_depth;
	const bool use_explicit_materialization =
		hasInstantiationFlag(instantiation_flags, FunctionTemplateInstantiationFlags::ExplicitMaterialization);
	size_t arg_type_index = 0;
	if (use_explicit_materialization) {
		if (template_param_arg_starts == nullptr || template_param_arg_counts == nullptr) {
			return false;
		}
		struct PackBinding {
			size_t start_index;
			size_t count;
		};
		auto getPackParameterName = [&](const TypeSpecifierNode& type_spec) -> std::string_view {
			if (deduction_info != nullptr && deduction_info->has_value() &&
				(*deduction_info)->function_pack_template_param_name.isValid()) {
				return StringTable::getStringView((*deduction_info)->function_pack_template_param_name);
			}
			if (!type_spec.token().value().empty()) {
				return type_spec.token().value();
			}
			if (const TypeInfo* type_info = tryGetTypeInfo(type_spec.type_index())) {
				return StringTable::getStringView(type_info->name());
			}
			return {};
		};
		auto cloneNonVariadicTemplateParam = [&](const TemplateParameterNode& param) {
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
		};
		auto getTemplateParamPackBinding = [&](std::string_view pack_param_name) -> std::optional<PackBinding> {
			for (size_t template_param_index = 0; template_param_index < template_params.size(); ++template_param_index) {
				const TemplateParameterNode* template_param_ptr = tryGetTemplateParameterNode(template_params[template_param_index]);
				if (template_param_ptr == nullptr) {
					continue;
				}
				const auto& template_param = *template_param_ptr;
				if (template_param.is_variadic() && template_param.name() == pack_param_name) {
					return PackBinding{
						(*template_param_arg_starts)[template_param_index],
						(*template_param_arg_counts)[template_param_index]};
				}
			}
			return std::nullopt;
		};
		auto buildPackElementParamName = [&](const DeclarationNode& declaration, size_t pack_element_offset) {
			StringBuilder param_name_builder;
			param_name_builder.append(declaration.identifier_token().value());
			param_name_builder.append('_');
			param_name_builder.append(pack_element_offset);
			return param_name_builder.commit();
		};
		auto buildSubstitutionForPackElement =
			[&](std::string_view pack_param_name, size_t pack_element_offset,
				TemplateAstNodeVector& subst_params,
				TemplateArgumentVector& subst_args) -> bool {
				auto pack_binding = getTemplateParamPackBinding(pack_param_name);
				if (!pack_binding.has_value() || pack_element_offset >= pack_binding->count) {
					return false;
				}
				size_t template_arg_index = 0;
				for (size_t template_param_index = 0; template_param_index < template_params.size(); ++template_param_index) {
					const TemplateParameterNode* template_param_ptr = tryGetTemplateParameterNode(template_params[template_param_index]);
					if (template_param_ptr == nullptr) {
						continue;
					}
					const auto& template_param = *template_param_ptr;
					if (template_param.is_variadic()) {
						const bool is_primary = (template_param.name() == pack_param_name);
						const bool is_co_pack = deduction_info != nullptr && deduction_info->has_value() && !is_primary &&
							(*deduction_info)->function_pack_dependent_param_names.count(template_param.nameHandle());
						if (is_primary || is_co_pack) {
							if (template_arg_index + pack_element_offset < template_args.size()) {
								subst_params.push_back(emplace_node<TemplateParameterNode>(
									cloneNonVariadicTemplateParam(template_param)));
								subst_args.push_back(template_args[template_arg_index + pack_element_offset]);
							}
						}
						template_arg_index += (*template_param_arg_counts)[template_param_index];
						continue;
					}
					if (template_arg_index >= template_args.size()) {
						break;
					}
					subst_params.push_back(emplace_node<TemplateParameterNode>(template_param));
					subst_args.push_back(template_args[template_arg_index]);
					++template_arg_index;
				}
				return true;
			};
		auto buildMaterializedParamType =
			[&](const DeclarationNode& original_param_decl,
				const TemplateAstNodeVector& materialized_template_params,
				const TemplateArgumentVector& materialized_template_args) {
				const TypeSpecifierNode& original_param_type = original_param_decl.type_specifier_node();
				TemplateParameterVector typed_params;
				typed_params.reserve(materialized_template_params.size());
				for (const ASTNode& param_node : materialized_template_params) {
					if (const TemplateParameterNode* typed_param = tryGetTemplateParameterNode(param_node);
						typed_param != nullptr) {
						typed_params.push_back(*typed_param);
					}
				}

				TypeSpecifierNode substituted_param_type = buildSubstitutedTypeSpecifier(
					*this,
					original_param_type,
					original_param_decl.type_node(),
					original_param_decl.identifier_token(),
					typed_params,
					materialized_template_args,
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
				substituteCanonicalMemberFunctionPointerOwner(
					substituted_param_type,
					original_param_type,
					instantiation_context.template_func.template_decl_id(),
					std::span<const TemplateParameterNode>(typed_params.data(), typed_params.size()),
					std::span<const TemplateTypeArg>(
						materialized_template_args.data(), materialized_template_args.size()),
					[this](const TypeInfo& owner, std::span<const TemplateTypeArg> args) {
						return materializeCanonicalOwnerTypeForLookup(owner, args);
					});
				ASTNode param_type = emplace_node<TypeSpecifierNode>(substituted_param_type);
				resolveDependentMemberAlias(param_type, typed_params, materialized_template_args);
				normalizeSubstitutedTypeSpec(param_type.as<TypeSpecifierNode>());
				return param_type;
			};

		for (size_t i = 0; i < func_decl.parameter_nodes().size(); ++i) {
			const auto& param = func_decl.parameter_nodes()[i];
			if (!param.is<DeclarationNode>()) {
				continue;
			}
			const DeclarationNode& param_decl = param.as<DeclarationNode>();
			const TypeSpecifierNode& orig_param_type = param_decl.type_specifier_node();
			if (param_decl.is_parameter_pack()) {
				size_t pack_start_index = arg_type_index;
				std::string_view pack_param_name = getPackParameterName(orig_param_type);
				auto pack_binding = getTemplateParamPackBinding(pack_param_name);
				if (pack_binding.has_value()) {
					for (size_t pack_element_offset = 0; pack_element_offset < pack_binding->count; ++pack_element_offset) {
						TemplateAstNodeVector subst_params;
						TemplateArgumentVector subst_args;
						if (!buildSubstitutionForPackElement(pack_param_name, pack_element_offset, subst_params, subst_args)) {
							continue;
						}
						ASTNode param_type = buildMaterializedParamType(param_decl, subst_params, subst_args);
						std::string_view param_name = buildPackElementParamName(param_decl, pack_element_offset);
						Token param_token(Token::Type::Identifier,
										  param_name,
										  param_decl.identifier_token().line(),
										  param_decl.identifier_token().column(),
										  param_decl.identifier_token().file_index());
						auto new_param_decl = emplace_node<DeclarationNode>(param_type, param_token);
						new_func_ref.add_parameter_node(new_param_decl);
						arg_type_index++;
					}
				}
				size_t pack_size = arg_type_index - pack_start_index;
				pack_param_info_.push_back({param_decl.identifier_token().value(), pack_start_index, pack_size});
				continue;
			}

			TemplateAstNodeVector flat_subst_params;
			TemplateArgumentVector flat_subst_args;
			{
				size_t flat_arg_idx = 0;
				for (size_t j = 0; j < template_params.size(); ++j) {
					const TemplateParameterNode* tp = tryGetTemplateParameterNode(template_params[j]);
					if (!tp) {
						continue;
					}
					const size_t count = (*template_param_arg_counts)[j];
					if (tp->is_variadic()) {
						for (size_t k = 0; k < count; ++k) {
							if (flat_arg_idx + k < template_args.size()) {
								flat_subst_params.push_back(emplace_node<TemplateParameterNode>(
									cloneNonVariadicTemplateParam(*tp)));
								flat_subst_args.push_back(template_args[flat_arg_idx + k]);
							}
						}
						flat_arg_idx += count;
						continue;
					}
					if (flat_arg_idx < template_args.size()) {
						flat_subst_params.push_back(emplace_node<TemplateParameterNode>(*tp));
						flat_subst_args.push_back(template_args[flat_arg_idx]);
					}
					++flat_arg_idx;
				}
			}
			ASTNode param_type = buildMaterializedParamType(param_decl, flat_subst_params, flat_subst_args);
			auto new_param_decl = emplace_node<DeclarationNode>(param_type, param_decl.identifier_token());
			new_param_decl.as<DeclarationNode>().copyMetadataFrom(param_decl);
			applySubstitutedFunctionParameterArrayBounds(
				new_param_decl.as<DeclarationNode>(),
				flat_subst_params,
				flat_subst_args);
			new_func_ref.add_parameter_node(new_param_decl);
			arg_type_index++;
		}
		return true;
	}

	if (arg_types == nullptr) {
		return false;
	}
	for (size_t i = 0; i < func_decl.parameter_nodes().size(); ++i) {
		const auto& param = func_decl.parameter_nodes()[i];
		if (!param.is<DeclarationNode>()) {
			continue;
		}
		const DeclarationNode& param_decl = param.as<DeclarationNode>();
		if (param_decl.is_parameter_pack()) {
			size_t pack_start_index = arg_type_index;
			const TypeSpecifierNode& orig_param_type = param_decl.type_specifier_node();
			bool is_forwarding_reference =
				isForwardingReferenceParameter(orig_param_type, template_params);
			while (arg_type_index < arg_types->size()) {
				const TypeSpecifierNode& arg_type = (*arg_types)[arg_type_index];
				const CVQualifier materialized_cv = orig_param_type.reference_qualifier() == ReferenceQualifier::None
					? CVQualifier::None
					: static_cast<CVQualifier>(
						static_cast<uint8_t>(orig_param_type.cv_qualifier()) |
						static_cast<uint8_t>(arg_type.cv_qualifier()));
				ASTNode param_type = emplace_node<TypeSpecifierNode>(
					arg_type.type(),
					arg_type.qualifier(),
					arg_type.size_in_bits(),
					Token(), materialized_cv);
				param_type.as<TypeSpecifierNode>().set_type_index(arg_type.type_index());
				if (is_forwarding_reference) {
					if (arg_type.is_lvalue_reference()) {
						param_type.as<TypeSpecifierNode>().set_reference_qualifier(ReferenceQualifier::LValueReference);
					} else if (arg_type.is_rvalue_reference()) {
						param_type.as<TypeSpecifierNode>().set_reference_qualifier(ReferenceQualifier::RValueReference);
					} else {
						param_type.as<TypeSpecifierNode>().set_reference_qualifier(ReferenceQualifier::RValueReference);
					}
				}
				for (const auto& ptr_level : arg_type.pointer_levels()) {
					param_type.as<TypeSpecifierNode>().add_pointer_level(ptr_level.cv_qualifier);
				}
				StringBuilder param_name_builder;
				param_name_builder.append(param_decl.identifier_token().value());
				param_name_builder.append('_');
				param_name_builder.append(arg_type_index - pack_start_index);
				std::string_view param_name = param_name_builder.commit();
				Token param_token(Token::Type::Identifier,
								  param_name,
								  param_decl.identifier_token().line(),
								  param_decl.identifier_token().column(),
								  param_decl.identifier_token().file_index());
				auto new_param_decl = emplace_node<DeclarationNode>(param_type, param_token);
				new_func_ref.add_parameter_node(new_param_decl);
				arg_type_index++;
			}
			size_t pack_size = arg_type_index - pack_start_index;
			pack_param_info_.push_back({param_decl.identifier_token().value(), pack_start_index, pack_size});
			continue;
		}

		const TypeSpecifierNode& orig_param_type = param_decl.type_specifier_node();
		ASTNode param_type;
		if (orig_param_type.category() == TypeCategory::Auto && arg_type_index < arg_types->size()) {
			const TypeSpecifierNode& deduced_arg_type = (*arg_types)[arg_type_index];
			CVQualifier cv = static_cast<CVQualifier>(
				static_cast<uint8_t>(deduced_arg_type.cv_qualifier()) |
				static_cast<uint8_t>(orig_param_type.cv_qualifier()));
			param_type = emplace_node<TypeSpecifierNode>(
				deduced_arg_type.type(),
				TypeQualifier::None,
				deduced_arg_type.size_in_bits(),
				orig_param_type.token(),
				cv);
			param_type.as<TypeSpecifierNode>().set_type_index(deduced_arg_type.type_index());
			if (deduced_arg_type.has_function_signature()) {
				param_type.as<TypeSpecifierNode>().set_function_signature(deduced_arg_type.function_signature());
			}
			for (const auto& ptr_level : deduced_arg_type.pointer_levels()) {
				param_type.as<TypeSpecifierNode>().add_pointer_level(ptr_level.cv_qualifier);
			}
			if (orig_param_type.pointer_depth() > deduced_arg_type.pointer_depth()) {
				const auto& orig_levels = orig_param_type.pointer_levels();
				for (size_t pl = deduced_arg_type.pointer_depth(); pl < orig_param_type.pointer_depth(); ++pl) {
					param_type.as<TypeSpecifierNode>().add_pointer_level(orig_levels[pl].cv_qualifier);
				}
			}
		} else {
			TypeIndex override_type_index = TypeIndex{};
			TypeIndex substituted_type_index = substitute_template_parameter(
				orig_param_type, template_params, template_args);
			if (substituted_type_index.category() == TypeCategory::UserDefined &&
				substituted_type_index == orig_param_type.type_index() &&
				tryGetTypeInfo(substituted_type_index) &&
				tryGetTypeInfo(substituted_type_index)->isTemplateInstantiation() &&
				i < arg_types->size() &&
				(*arg_types)[i].category() == TypeCategory::Struct) {
				override_type_index = (*arg_types)[i].type_index();
				FLASH_LOG_FORMAT(Templates, Trace,
								 "[depth={}]: Using call-site Struct type_index={} for dependent-placeholder param",
								 recursion_depth, override_type_index);
			}
			TypeSpecifierNode substituted_param_type = buildSubstitutedTypeSpecifier(
				*this,
				orig_param_type,
				param_decl.type_node(),
				param_decl.identifier_token(),
				template_params,
				template_args,
				[this](const ASTNode& node, const auto& params, const auto& args) {
					return substituteTemplateParameters(node, params, args);
				},
				[this](const TypeSpecifierNode& type_spec, const auto& params, const auto& args) {
					return substitute_template_parameter(type_spec, params, args);
				},
				nullptr,
				TypeIndex{},
				override_type_index,
				false,
				true);
			substituteCanonicalMemberFunctionPointerOwner(
				substituted_param_type,
				orig_param_type,
				instantiation_context.template_func.template_decl_id(),
				template_params,
				template_args,
				[this](const TypeInfo& owner, std::span<const TemplateTypeArg> args) {
					return materializeCanonicalOwnerTypeForLookup(owner, args);
				});
			param_type = emplace_node<TypeSpecifierNode>(substituted_param_type);
		}

		if (orig_param_type.is_rvalue_reference() && arg_type_index < arg_types->size() &&
			isForwardingReferenceParameter(orig_param_type, template_params)) {
			const TypeSpecifierNode& arg_type = (*arg_types)[arg_type_index];
			if (arg_type.is_lvalue_reference()) {
				param_type.as<TypeSpecifierNode>().set_reference_qualifier(ReferenceQualifier::LValueReference);
			} else if (arg_type.is_rvalue_reference()) {
				param_type.as<TypeSpecifierNode>().set_reference_qualifier(ReferenceQualifier::RValueReference);
			} else if (arg_type.is_reference()) {
				param_type.as<TypeSpecifierNode>().set_reference_qualifier(arg_type.reference_qualifier());
			} else {
				param_type.as<TypeSpecifierNode>().set_reference_qualifier(ReferenceQualifier::RValueReference);
			}
		} else if (orig_param_type.is_lvalue_reference()) {
			param_type.as<TypeSpecifierNode>().set_reference_qualifier(ReferenceQualifier::LValueReference);
		} else if (orig_param_type.is_rvalue_reference()) {
			param_type.as<TypeSpecifierNode>().set_reference_qualifier(ReferenceQualifier::RValueReference);
		}

		resolveDependentMemberAlias(param_type, template_params, template_args);
		TypeSpecifierNode& resolved_param_type = param_type.as<TypeSpecifierNode>();
		const ResolvedAliasTypeInfo param_alias_info = resolveAliasTypeInfo(resolved_param_type.type_index());
		TypeIndex resolved_param_alias_index = param_alias_info.type_index;
		if (!resolved_param_alias_index.is_valid() && param_alias_info.typeEnum() != TypeCategory::Invalid) {
			resolved_param_alias_index = nativeTypeIndex(param_alias_info.typeEnum());
			if (!resolved_param_alias_index.is_valid()) {
				resolved_param_alias_index = TypeIndex{0, param_alias_info.typeEnum()};
			}
		}
		if (resolved_param_alias_index.category() != TypeCategory::Invalid &&
			(resolved_param_alias_index != resolved_param_type.type_index() ||
			 resolved_param_type.category() != param_alias_info.typeEnum())) {
			resolved_param_type.set_type_index(resolved_param_alias_index.withCategory(param_alias_info.typeEnum()));
		}
		resolved_param_type.add_pointer_levels(static_cast<int>(param_alias_info.pointer_depth));
		if (resolved_param_type.reference_qualifier() == ReferenceQualifier::None &&
			param_alias_info.reference_qualifier != ReferenceQualifier::None) {
			resolved_param_type.set_reference_qualifier(param_alias_info.reference_qualifier);
		}
		if (!resolved_param_type.has_function_signature() && param_alias_info.function_signature.has_value()) {
			resolved_param_type.set_function_signature(*param_alias_info.function_signature);
		}
		if (const int resolved_size_bits = getTypeSpecSizeBits(resolved_param_type); resolved_size_bits > 0) {
			resolved_param_type.set_size_in_bits(resolved_size_bits);
		}

		auto new_param_decl = emplace_node<DeclarationNode>(param_type, param_decl.identifier_token());
		new_param_decl.as<DeclarationNode>().copyMetadataFrom(param_decl);
		applySubstitutedFunctionParameterArrayBounds(
			new_param_decl.as<DeclarationNode>(),
			template_params,
			template_args);
		new_func_ref.add_parameter_node(new_param_decl);
		if (arg_type_index < arg_types->size()) {
			arg_type_index++;
		}
	}
	return true;
}

std::optional<ASTNode> Parser::finalizeInstantiatedFunction(
	ASTNode new_func_node,
	FunctionDeclarationNode& new_func_ref,
	const FunctionTemplateInstantiationContext& instantiation_context,
	std::string_view mangled_name,
	FunctionTemplateInstantiationFlags instantiation_flags) {
	const FunctionDeclarationNode& func_decl = instantiation_context.func_decl;
	std::string_view template_name = instantiation_context.template_name;
	const FlashCpp::TemplateInstantiationKey& key = instantiation_context.key;
	const uintptr_t overload_id = instantiation_context.overload_id;
	const bool cacheable_instantiation =
		hasInstantiationFlag(instantiation_flags, FunctionTemplateInstantiationFlags::CacheableInstantiation);
	const bool commit_instantiation =
		hasInstantiationFlag(instantiation_flags, FunctionTemplateInstantiationFlags::CommitInstantiation);
	const bool register_instantiation =
		hasInstantiationFlag(instantiation_flags, FunctionTemplateInstantiationFlags::RegisterInstantiation);
	const bool memoize_body_reparse_failure =
		hasInstantiationFlag(instantiation_flags, FunctionTemplateInstantiationFlags::MemoizeBodyReparseFailure);
	const bool run_inline_heuristic =
		hasInstantiationFlag(instantiation_flags, FunctionTemplateInstantiationFlags::RunInlineHeuristic);
	const bool use_explicit_materialization =
		hasInstantiationFlag(instantiation_flags, FunctionTemplateInstantiationFlags::ExplicitMaterialization);
	const bool skip_body_materialization =
		hasInstantiationFlag(instantiation_flags, FunctionTemplateInstantiationFlags::SkipBodyMaterialization);
	copy_function_properties(new_func_ref, func_decl);
	if (func_decl.has_noexcept_expression()) {
		FunctionSignature exception_specification;
		exception_specification.is_noexcept = func_decl.is_noexcept();
		exception_specification.noexcept_expression = *func_decl.noexcept_expression();
		exception_specification = substituteTemplateFunctionSignature(
			std::move(exception_specification),
			instantiation_context.template_params,
			instantiation_context.template_args);
		new_func_ref.set_noexcept(exception_specification.is_noexcept);
		if (exception_specification.noexcept_expression.has_value()) {
			new_func_ref.set_noexcept_expression(
				*exception_specification.noexcept_expression);
		} else {
			new_func_ref.clear_noexcept_expression();
		}
	}

	if (run_inline_heuristic) {
		const bool is_reference_identity =
			isReferenceIdentityInlineCandidate(new_func_ref);
		new_func_ref.set_inline_always(is_reference_identity);
		if (is_reference_identity) {
			FLASH_LOG(Templates, Trace, "Marked template instantiation as inline_always (reference identity): ",
					  new_func_ref.decl_node().identifier_token().value());
		} else {
			FLASH_LOG(Templates, Trace, "Template instantiation is not a reference identity (not force-inlining): ",
					  new_func_ref.decl_node().identifier_token().value());
		}
	}

	if (new_func_ref.is_materialized()) {
		finalize_function_signature_after_definition(new_func_ref);
	}
	if ((commit_instantiation || use_explicit_materialization) && !skip_body_materialization && !functionHasUnresolvedPlaceholderSignature(new_func_ref)) {
		NameMangling::trySetFunctionTemplateInstantiationName(instantiation_context.template_func, new_func_ref, instantiation_context.template_args);
	}
	compute_and_set_mangled_name(new_func_ref);

	if (register_instantiation) {
		if (use_explicit_materialization) {
			gTemplateRegistry.registerInstantiation(key, new_func_node);
		} else if (cacheable_instantiation && commit_instantiation) {
			gTemplateRegistry.registerInstantiation(key, new_func_node);
		}
	}

	if ((commit_instantiation || use_explicit_materialization) &&
		!skip_body_materialization) {
		gSymbolTable.insertGlobal(mangled_name, new_func_node);
	}

	if (use_explicit_materialization) {
		if (new_func_ref.is_materialized() && !functionHasUnresolvedPlaceholderSignature(new_func_ref)) {
			registerAndNormalizeLateMaterializedTopLevelNode(new_func_node);
		}
		return new_func_node;
	}

	const auto& func_definition = new_func_ref.get_definition();
	const bool has_unresolved_signature = functionHasUnresolvedPlaceholderSignature(new_func_ref);
	FLASH_LOG_FORMAT(Templates, Trace,
		"'{}': has_body={}, has_unresolved_signature={}, registering={}",
		template_name, func_definition.has_value(), has_unresolved_signature,
		func_definition.has_value() && !has_unresolved_signature && commit_instantiation);
	if (func_definition.has_value() && !has_unresolved_signature && commit_instantiation) {
		registerAndNormalizeLateMaterializedTopLevelNode(new_func_node);
	}

	(void)memoize_body_reparse_failure;
	(void)overload_id;
	return new_func_node;
}

std::optional<ASTNode> Parser::instantiateBoundFunctionTemplate(
	const FunctionTemplateInstantiationContext& instantiation_context,
	const FunctionTemplateBindingData& binding_data,
	FunctionTemplateInstantiationFlags instantiation_flags) {
	std::string_view template_name = instantiation_context.template_name;
	const FunctionDeclarationNode& func_decl = instantiation_context.func_decl;
	std::span<const TemplateParameterNode> template_params = instantiation_context.template_params;
	std::span<const TemplateTypeArg> template_args = instantiation_context.template_args;
	const FlashCpp::TemplateInstantiationKey& key = instantiation_context.key;
	const uintptr_t overload_id = instantiation_context.overload_id;
	const std::span<const size_t>* template_param_arg_starts = binding_data.template_param_arg_starts;
	const std::span<const size_t>* template_param_arg_counts = binding_data.template_param_arg_counts;
	const std::optional<CallArgDeductionInfo>* deduction_info = binding_data.deduction_info;
	const std::optional<TypeSpecifierNode>* reparsed_trailing_return_type = binding_data.reparsed_trailing_return_type;
	const bool use_explicit_materialization =
		hasInstantiationFlag(instantiation_flags, FunctionTemplateInstantiationFlags::ExplicitMaterialization);
	const bool cacheable_instantiation =
		hasInstantiationFlag(instantiation_flags, FunctionTemplateInstantiationFlags::CacheableInstantiation);
	const bool commit_instantiation =
		hasInstantiationFlag(instantiation_flags, FunctionTemplateInstantiationFlags::CommitInstantiation);
	const bool register_instantiation =
		hasInstantiationFlag(instantiation_flags, FunctionTemplateInstantiationFlags::RegisterInstantiation);
	const bool skip_body_materialization =
		hasInstantiationFlag(instantiation_flags, FunctionTemplateInstantiationFlags::SkipBodyMaterialization);
	const DeclarationNode& orig_decl = func_decl.decl_node();
	std::string_view mangled_base_name = template_name;
	if (key.base_template.isValid()) {
		mangled_base_name = StringTable::getStringView(key.base_template);
	}
	std::string_view mangled_name = gTemplateRegistry.mangleTemplateName(mangled_base_name, template_args);
	const StringHandle mangled_name_handle = StringTable::getOrInternStringHandle(mangled_name);

	auto apply_resolved_alias_metadata_local = [&](TypeSpecifierNode& type_spec) {
		if (!type_spec.type_index().is_valid()) {
			return;
		}
		const ResolvedAliasTypeInfo alias_info = resolveAliasTypeInfo(type_spec.type_index());
		TypeIndex resolved_alias_index = alias_info.type_index;
		if (!resolved_alias_index.is_valid() && alias_info.typeEnum() != TypeCategory::Invalid) {
			resolved_alias_index = nativeTypeIndex(alias_info.typeEnum());
			if (!resolved_alias_index.is_valid()) {
				resolved_alias_index = TypeIndex{0, alias_info.typeEnum()};
			}
		}
		if (resolved_alias_index.category() != TypeCategory::Invalid &&
			(resolved_alias_index != type_spec.type_index() ||
			 type_spec.category() != alias_info.typeEnum())) {
			type_spec.set_type_index(resolved_alias_index.withCategory(alias_info.typeEnum()));
		}
		type_spec.add_pointer_levels(static_cast<int>(alias_info.pointer_depth));
		if (type_spec.reference_qualifier() == ReferenceQualifier::None &&
			alias_info.reference_qualifier != ReferenceQualifier::None) {
			type_spec.set_reference_qualifier(alias_info.reference_qualifier);
		}
		if (!type_spec.has_function_signature() && alias_info.function_signature.has_value()) {
			type_spec.set_function_signature(*alias_info.function_signature);
		}
		const int resolved_size_bits = getTypeSpecSizeBits(type_spec);
		if (resolved_size_bits > 0) {
			type_spec.set_size_in_bits(resolved_size_bits);
		}
	};

	const bool should_reparse_trailing_return_type =
		func_decl.has_trailing_return_type_position();

	auto resolveMaterializedTrailingReturnType = [&](FunctionDeclarationNode& target_func) -> bool {
		if (!should_reparse_trailing_return_type) {
			return true;
		}

		if (templateCycleStackContains(g_trailing_return_in_progress, mangled_name_handle)) {
			FLASH_LOG(Templates, Warning, "Cycle detected in trailing return type for '", template_name, "' (mangled: '", mangled_name, "')");
			return false;
		}
		TemplateCycleStackGuard trailing_return_guard(g_trailing_return_in_progress, mangled_name_handle);

		FlashCpp::ScopedState guard_ptb(parsing_template_depth_);
		FlashCpp::ScopedState guard_param_names(currentTemplateParamState());
		FlashCpp::ScopedState guard_subs(template_param_substitutions_);
		FlashCpp::ScopedState guard_sfinae_map(sfinae_type_map_);
		ScopedParserInstantiationContext guard_instantiation_mode(*this, TemplateInstantiationMode::SoftProbe, StringHandle{});
		parsing_template_depth_ = 0;
		clearCurrentTemplateParameters();
		TemplateEnvironment substitution_environment = buildTemplateEnvironment(
			template_params,
			template_args,
			nullptr);
		template_param_substitutions_.clear();
		populateTemplateParamSubstitutions(
			template_param_substitutions_,
			substitution_environment);
		for (const TemplateParameterNode& template_param : template_params) {
			pushCurrentTemplateParamName(template_param.nameHandle());
		}
		sfinae_type_map_.clear();

		SaveHandle saved_pos = save_token_position();
		auto restore_lexer = ScopeGuard([&]() {
			restore_lexer_position_only(saved_pos);
			discard_saved_token(saved_pos);
		});
		restore_lexer_position_only(target_func.trailing_return_type_position());
		advance();  // consume '->'

		FlashCpp::FunctionParsingScopeGuard func_guard(
			*this,
			false,
			false,
			nullptr,
			StringHandle{},
			TypeIndex{},
			target_func.parameter_nodes(),
			&target_func);

		FlashCpp::TemplateParameterScope template_scope;
		registerTypeParamsInScope(
			substitution_environment,
			template_scope);
		const int entered_namespace_count = enterSourceNamespaceScopes(func_decl.namespace_handle());
		auto exit_source_namespace = ScopeGuard([&]() {
			exitSourceNamespaceScopes(entered_namespace_count);
		});

		try {
			auto return_type_result = parse_type_specifier();
			if (return_type_result.node().has_value() &&
				return_type_result.node()->is<TypeSpecifierNode>()) {
				auto& rt = return_type_result.node()->as<TypeSpecifierNode>();
				// This is a type-id reparse, so it must consume the same
				// ptr-operator chain as parse_trailing_return_type_with_params.
				consumeSubstitutedTypeIdDeclarators(rt, orig_decl.type_specifier_node());
			}

			if (return_type_result.is_error() ||
				!return_type_result.node().has_value() ||
				!return_type_result.node()->is<TypeSpecifierNode>()) {
				failTemplateInstantiation(
					return_type_result.is_error()
						? return_type_result.error_message()
						: StringBuilder()
							  .append("template function '")
							  .append(template_name)
							  .append("' return type parsing returned no node")
							  .commit(),
					&key,
					overload_id);
				return false;
			}

			ASTNode resolved_return_type = *return_type_result.node();
			const TypeSpecifierNode& parsed_return_type =
				resolved_return_type.as<TypeSpecifierNode>();
			TypeSpecifierNode substituted_return_type = buildSubstitutedTypeSpecifier(
				*this,
				parsed_return_type,
				resolved_return_type,
				parsed_return_type.token(),
				template_params,
				template_args,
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
			resolved_return_type =
				emplace_node<TypeSpecifierNode>(substituted_return_type);
			resolveDependentMemberAlias(resolved_return_type, template_params, template_args);
			TypeSpecifierNode& resolved_type = resolved_return_type.as<TypeSpecifierNode>();
			resolveAliasTemplateInstantiation(resolved_type);
			apply_resolved_alias_metadata_local(resolved_type);
			applyMemberClassIdentityForSubstitution(resolved_type, orig_decl.type_specifier_node());
			// Dependent-alias returns that failed to materialize can leave a valid Auto
			// TypeIndex. Reject those SoftProbes; leave intentional undeduced `auto`
			// returns alone (they are rewritten after body substitution).
			if (!isPlaceholderAutoType(parsed_return_type.category()) &&
				isPlaceholderAutoType(resolved_type.category())) {
				failTemplateInstantiation(
					StringBuilder()
						.append("template function '")
						.append(template_name)
						.append("' return type stayed as an unresolved placeholder after materialization")
						.commit(),
					&key,
					overload_id);
				return false;
			}
			if ((resolved_type.category() == TypeCategory::UserDefined ||
				 resolved_type.category() == TypeCategory::TypeAlias ||
				 resolved_type.category() == TypeCategory::Template) &&
				resolved_type.type_index().is_valid()) {
				if (const TypeInfo* resolved_type_info = tryGetTypeInfo(resolved_type.type_index())) {
					if (resolved_type_info->is_incomplete_instantiation_ &&
						resolved_type_info->isDependentMemberType()) {
						failTemplateInstantiation(
							StringBuilder()
								.append("template function '")
								.append(template_name)
								.append("' trailing return type stayed dependent after materialization")
								.commit(),
							&key,
							overload_id);
						return false;
					}
				}
			}

			target_func.decl_node().set_type_node(resolved_type);
			return true;
		} catch (const CompileError& err) {
			failTemplateInstantiation(err.what(), &key, overload_id);
			return false;
		}
	};

	ASTNode return_type;
	Token func_name_token = orig_decl.identifier_token();
	if (use_explicit_materialization) {
		Token mangled_token(Token::Type::Identifier, mangled_name,
							orig_decl.identifier_token().line(), orig_decl.identifier_token().column(),
							orig_decl.identifier_token().file_index());
		func_name_token = mangled_token;
		const TypeSpecifierNode& orig_return_type = orig_decl.type_specifier_node();
		if (reparsed_trailing_return_type != nullptr && reparsed_trailing_return_type->has_value()) {
			TypeSpecifierNode reparsed_return_type = **reparsed_trailing_return_type;
			// The reparse reads the trailing return type-id from source, but an
			// alias or dependent spelling can still resolve to the bare pointee.
			// The declared pattern owns the member-pointer identity.
			applyMemberClassIdentityForSubstitution(reparsed_return_type, orig_return_type);
			apply_resolved_alias_metadata_local(reparsed_return_type);
			const int resolved_size_bits = getTypeSpecSizeBits(reparsed_return_type);
			if (resolved_size_bits > 0) {
				reparsed_return_type.set_size_in_bits(resolved_size_bits);
			}
			return_type = emplace_node<TypeSpecifierNode>(reparsed_return_type);
		} else if (should_reparse_trailing_return_type) {
			return_type = emplace_node<TypeSpecifierNode>(orig_return_type);
		} else if (func_decl.has_template_declaration_position()) {
			SaveHandle current_pos = save_token_position();
			restore_lexer_position_only(func_decl.template_declaration_position());
			FlashCpp::ScopedState guard_param_names(currentTemplateParamState());
			FlashCpp::ScopedState guard_subs(template_param_substitutions_);
			TemplateEnvironment substitution_environment = buildTemplateEnvironment(
				template_params,
				template_args,
				nullptr);
			template_param_substitutions_.clear();
			populateTemplateParamSubstitutions(template_param_substitutions_, substitution_environment);
			for (const TemplateParameterNode& template_param : template_params) {
				pushCurrentTemplateParamName(template_param.nameHandle());
			}
			FlashCpp::TemplateParameterScope template_scope;
			registerTypeParamsInScope(substitution_environment, template_scope);
			const int entered_namespace_count = enterSourceNamespaceScopes(func_decl.namespace_handle());
			auto exit_source_namespace = ScopeGuard([&]() {
				exitSourceNamespaceScopes(entered_namespace_count);
			});
			auto return_type_result = parse_type_specifier();
			if (return_type_result.node().has_value() && return_type_result.node()->is<TypeSpecifierNode>()) {
				auto& rt = return_type_result.node()->as<TypeSpecifierNode>();
				consumeSubstitutedTypeIdDeclarators(rt, orig_return_type);
				if (orig_return_type.has_function_signature()) {
					// An ordered callable return is rebuilt from the reparsed
					// concrete base plus the original spine and substituted
					// signature; the pattern's type_index is the dependent base and
					// must not overwrite the substituted one.
					if (!orig_return_type.has_ordered_declarator()) {
						rt.set_type_index(orig_return_type.type_index());
						rt.set_size_in_bits(orig_return_type.sizeBits());
					}
					applyMemberClassIdentityForSubstitution(rt, orig_return_type);
					materializeSubstitutedFunctionTypeMetadata(
						*this,
						rt,
						orig_return_type,
						template_params,
						template_args);
				}
			}
			restore_lexer_position_only(current_pos);
			if (return_type_result.is_error()) {
				return failTemplateInstantiation(return_type_result.error_message(), &key, overload_id);
			}
			if (!return_type_result.node().has_value()) {
				return failTemplateInstantiation(
					StringBuilder()
						.append("template function '")
						.append(template_name)
						.append("' return type parsing returned no node")
						.commit(),
					&key,
					overload_id);
			}
			return_type = *return_type_result.node();
		} else {
			TypeSpecifierNode substituted_return_type = buildSubstitutedTypeSpecifier(
				*this,
				orig_return_type,
				orig_decl.type_node(),
				orig_decl.identifier_token(),
				template_params,
				template_args,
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
			return_type = emplace_node<TypeSpecifierNode>(substituted_return_type);
		}
	} else {
		const TypeSpecifierNode& orig_return_type = orig_decl.type_specifier_node();
		bool should_reparse =
			func_decl.has_template_declaration_position() &&
			!should_reparse_trailing_return_type;
		if (!should_reparse && !should_reparse_trailing_return_type) {
			if (gTemplateRegistry.lookup_alias_template(orig_return_type.token().handle()).has_value()) {
				should_reparse = true;
			} else if (const TypeInfo* orig_return_type_info =
						   tryGetTypeInfo(orig_return_type.type_index());
					   orig_return_type_info != nullptr &&
					   (orig_return_type_info->isDependentMemberType() ||
						orig_return_type_info->isTemplateInstantiation())) {
				should_reparse = true;
			}
		}
		if (should_reparse_trailing_return_type) {
			return_type = emplace_node<TypeSpecifierNode>(orig_return_type);
		} else if (should_reparse) {
			if (templateCycleStackContains(g_trailing_return_in_progress, mangled_name_handle)) {
				FLASH_LOG(Templates, Warning, "Cycle detected in trailing return type for '", template_name, "' (mangled: '", mangled_name, "'), returning auto to break cycle");
				return std::nullopt;
			}
			TemplateCycleStackGuard trailing_return_guard(g_trailing_return_in_progress, mangled_name_handle);
			SaveHandle current_pos = save_token_position();
			restore_lexer_position_only(func_decl.template_declaration_position());
			FlashCpp::ScopedState guard_param_names(currentTemplateParamState());
			FlashCpp::ScopedState guard_subs(template_param_substitutions_);
			TemplateEnvironment substitution_environment = buildTemplateEnvironment(
				template_params,
				template_args,
				nullptr);
			template_param_substitutions_.clear();
			populateTemplateParamSubstitutions(template_param_substitutions_, substitution_environment);
			for (const TemplateParameterNode& template_param : template_params) {
				pushCurrentTemplateParamName(template_param.nameHandle());
			}
			FlashCpp::TemplateParameterScope template_scope;
			registerTypeParamsInScope(substitution_environment, template_scope);
			const int entered_namespace_count = enterSourceNamespaceScopes(func_decl.namespace_handle());
			auto exit_return_type_namespace = ScopeGuard([&]() {
				exitSourceNamespaceScopes(entered_namespace_count);
			});
			auto return_type_result = parse_type_specifier();
			if (return_type_result.node().has_value() && return_type_result.node()->is<TypeSpecifierNode>()) {
				auto& rt = return_type_result.node()->as<TypeSpecifierNode>();
				consumeSubstitutedTypeIdDeclarators(rt, orig_return_type);
				applyMemberClassIdentityForSubstitution(rt, orig_return_type);
			}
			restore_lexer_position_only(current_pos);
			if (return_type_result.is_error()) {
				return failTemplateInstantiation(return_type_result.error_message(), &key, overload_id);
			}
			if (!return_type_result.node().has_value()) {
				return failTemplateInstantiation(
					StringBuilder()
						.append("template function '")
						.append(template_name)
						.append("' return type parsing returned no node")
						.commit(),
					&key,
					overload_id);
			}
			return_type = *return_type_result.node();
			restore_lexer_position_only(func_decl.template_declaration_position());
			FlashCpp::TemplateParameterScope template_scope2;
			registerTypeParamsInScope(substitution_environment, template_scope2);
			const int entered_name_parse_namespace_count = enterSourceNamespaceScopes(func_decl.namespace_handle());
			auto exit_name_parse_namespace = ScopeGuard([&]() {
				exitSourceNamespaceScopes(entered_name_parse_namespace_count);
			});
			auto type_and_name_result = parse_type_and_name(CVQualifier::None);
			restore_lexer_position_only(current_pos);
			if (!type_and_name_result.is_error() &&
				type_and_name_result.node().has_value() &&
				type_and_name_result.node()->is<DeclarationNode>()) {
				func_name_token = type_and_name_result.node()->as<DeclarationNode>().identifier_token();
			}
		} else {
			TypeIndex return_type_index = substitute_template_parameter(
				orig_return_type, template_params, template_args);
			TypeSpecifierNode new_return_type(
				return_type_index.category(),
				TypeQualifier::None,
				get_type_size_bits(return_type_index.category()),
				Token(),
				orig_return_type.cv_qualifier());
			new_return_type.set_type_index(return_type_index);
			new_return_type.set_reference_qualifier(orig_return_type.reference_qualifier());
			materializeSubstitutedFunctionTypeMetadata(
				*this,
				new_return_type,
				orig_return_type,
				template_params,
				template_args);
			applyTemplateArgIndirection(new_return_type, orig_return_type, template_params, template_args,
										/*propagate_reference_qualifier=*/false);
			for (const auto& ptr_level : orig_return_type.pointer_levels()) {
				new_return_type.add_pointer_level(ptr_level.cv_qualifier);
			}
			apply_resolved_alias_metadata_local(new_return_type);
			return_type = emplace_node<TypeSpecifierNode>(new_return_type);
		}
	}

	resolveDependentMemberAlias(return_type, template_params, template_args);
	if (return_type.is<TypeSpecifierNode>()) {
		auto& rt = return_type.as<TypeSpecifierNode>();
		resolveAliasTemplateInstantiation(rt);
		apply_resolved_alias_metadata_local(rt);
		const TypeSpecifierNode& orig_return_type = orig_decl.type_specifier_node();
		if (!isPlaceholderAutoType(orig_return_type.category()) &&
			isPlaceholderAutoType(rt.category())) {
			gTemplateRegistry.markFailedInstantiation(key, overload_id);
			return std::nullopt;
		}
		if ((rt.category() == TypeCategory::UserDefined ||
			 rt.category() == TypeCategory::TypeAlias ||
			 rt.category() == TypeCategory::Template) &&
			rt.type_index().is_valid()) {
			if (const TypeInfo* rt_info = tryGetTypeInfo(rt.type_index())) {
				if (rt_info->is_incomplete_instantiation_ && rt_info->isDependentMemberType()) {
					gTemplateRegistry.markFailedInstantiation(key, overload_id);
					return std::nullopt;
				}
			}
		}
	}

	auto new_decl = emplace_node<DeclarationNode>(return_type, func_name_token);
	auto [new_func_node, new_func_ref] = emplace_node_ref<FunctionDeclarationNode>(new_decl.as<DeclarationNode>());
	copy_function_properties(new_func_ref, func_decl);

	auto saved_outer_pack_param_info = std::move(pack_param_info_);
	pack_param_info_.clear();
	ScopeGuard restore_outer_pack_param_info([&]() {
		pack_param_info_ = std::move(saved_outer_pack_param_info);
	});

	if (!materializeTemplateFunctionParameters(
			new_func_ref,
			instantiation_context,
			binding_data,
			instantiation_flags)) {
		return std::nullopt;
	}
	setOuterTemplateBindingsFromParams(
		new_func_ref,
		template_params,
		template_args);
	if (!resolveMaterializedTrailingReturnType(new_func_ref)) {
		return std::nullopt;
	}

	auto saved_template_pack_sizes = std::move(template_param_pack_sizes_);
	ScopeGuard restore_template_pack_sizes([&]() {
		template_param_pack_sizes_ = std::move(saved_template_pack_sizes);
	});
	template_param_pack_sizes_.clear();
	if (use_explicit_materialization) {
		if (template_param_arg_starts == nullptr || template_param_arg_counts == nullptr) {
			return std::nullopt;
		}
		for (size_t pi = 0; pi < template_params.size(); ++pi) {
			const TemplateParameterNode* tparam_ptr = tryGetTemplateParameterNode(template_params[pi]);
			if (tparam_ptr == nullptr) {
				continue;
			}
			const auto& tparam = *tparam_ptr;
			if (tparam.is_variadic() && (*template_param_arg_starts)[pi] != SIZE_MAX) {
				template_param_pack_sizes_.emplace_back(tparam.nameHandle(), (*template_param_arg_counts)[pi]);
			}
		}
	} else if (deduction_info != nullptr && deduction_info->has_value()) {
		const size_t func_pack_call_arg_count =
			((*deduction_info)->function_pack_call_arg_end != SIZE_MAX &&
			 (*deduction_info)->function_pack_call_arg_start != SIZE_MAX &&
			 (*deduction_info)->function_pack_call_arg_end >= (*deduction_info)->function_pack_call_arg_start)
				? ((*deduction_info)->function_pack_call_arg_end - (*deduction_info)->function_pack_call_arg_start)
				: 0;
		for (const auto& tpnode : template_params) {
			const TemplateParameterNode* tparam_ptr = tryGetTemplateParameterNode(tpnode);
			if (tparam_ptr == nullptr || !tparam_ptr->is_variadic()) {
				continue;
			}
			size_t pack_count = 0;
			auto deduced_pack_it =
				(*deduction_info)->param_name_to_pack_args.find(tparam_ptr->nameHandle());
			if (deduced_pack_it != (*deduction_info)->param_name_to_pack_args.end()) {
				pack_count = deduced_pack_it->second.size();
			} else if ((*deduction_info)->function_pack_dependent_param_names.count(
						   tparam_ptr->nameHandle())) {
				pack_count = func_pack_call_arg_count;
			}
			template_param_pack_sizes_.emplace_back(tparam_ptr->nameHandle(), pack_count);
		}
	}

	bool body_reparse_failed = false;
	if (skip_body_materialization) {
		// Shape-only overload selection needs a concrete function signature for
		// conversion ranking, but it must not parse or substitute the body of
		// candidates that may not be selected.
	} else if (func_decl.has_template_body_position()) {
		if (use_explicit_materialization) {
			if (templateCycleStackContains(g_body_parse_in_progress, mangled_name_handle)) {
				FLASH_LOG(Templates, Warning, "Cycle detected in function template body parsing for '", template_name, "' (mangled: '", mangled_name, "'), skipping body");
				return std::nullopt;
			}
			TemplateCycleStackGuard body_guard(g_body_parse_in_progress, mangled_name_handle);
			bool saved_has_parameter_packs = has_parameter_packs_;
			ScopeGuard restore_has_parameter_packs([&]() {
				has_parameter_packs_ = saved_has_parameter_packs;
			});
			if (!pack_param_info_.empty()) {
				has_parameter_packs_ = true;
			}
			reparse_template_function_body(
				new_func_ref,
				func_decl,
				template_params,
				template_args,
				instantiation_context.template_func.template_decl_id());
		} else {
			if (templateCycleStackContains(g_body_reparse_in_progress, mangled_name_handle)) {
				return ASTNode(&new_func_ref);
			}
			TemplateCycleStackGuard body_reparse_guard(g_body_reparse_in_progress, mangled_name_handle);
			bool saved_has_parameter_packs = has_parameter_packs_;
			ScopeGuard restore_has_parameter_packs([&]() {
				has_parameter_packs_ = saved_has_parameter_packs;
			});
			if (!pack_param_info_.empty()) {
				has_parameter_packs_ = true;
			}
			if (template_instantiation_mode_ == TemplateInstantiationMode::HardUseCandidateProbe) {
				ScopedParserInstantiationContext body_instantiation_mode(*this, TemplateInstantiationMode::HardUse, StringHandle{});
				reparse_template_function_body(
					new_func_ref,
					func_decl,
					template_params,
					template_args,
					instantiation_context.template_func.template_decl_id());
			} else {
				reparse_template_function_body(
					new_func_ref,
					func_decl,
					template_params,
					template_args,
					instantiation_context.template_func.template_decl_id());
			}
			if (!new_func_ref.is_materialized()) {
				StringBuilder reason_builder;
				StringHandle body_reparse_failure_reason = StringTable::getOrInternStringHandle(
					reason_builder
						.append("failed to reparse template function body for ")
						.append(mangled_name)
						.commit());
				new_func_ref.mark_failed_substitution(body_reparse_failure_reason);
				failTemplateInstantiation(
					StringTable::getStringView(body_reparse_failure_reason),
					&key,
					overload_id);
				body_reparse_failed = true;
			}
		}
	} else {
		auto orig_body = func_decl.get_definition();
		if (orig_body.has_value()) {
			if (use_explicit_materialization) {
				new_func_ref.set_definition(
					substituteTemplateParameters(*orig_body, template_params, template_args));
			} else {
				throw InternalError("Template function definition has no saved body position");
			}
		}
	}

	if (body_reparse_failed) {
		if (cacheable_instantiation && commit_instantiation && register_instantiation) {
			gTemplateRegistry.registerInstantiation(key, new_func_node);
		}
		return std::nullopt;
	}

	return finalizeInstantiatedFunction(
		new_func_node,
		new_func_ref,
		instantiation_context,
		mangled_name,
		instantiation_flags);
}

TemplateNameLookupRequest Parser::buildTemplateNameLookupRequest(
	StringHandle template_name,
	TemplateNameLookupKind lookup_kind,
	bool is_dependent) const {
	TemplateNameLookupRequest request;
	request.name = template_name;
	request.lookup_kind = lookup_kind;
	request.is_dependent = is_dependent;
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

TemplateNameLookupRequest Parser::buildFunctionTemplateLookupRequest(
	StringHandle template_name,
	TemplateNameLookupKind lookup_kind,
	bool is_dependent) const {
	return buildTemplateNameLookupRequest(
		template_name,
		lookup_kind,
		is_dependent);
}

std::vector<ASTNode> Parser::materializeFunctionTemplateCandidateDeclarations(
	std::span<const TemplateNameLookupCandidate> candidates) const {
	std::vector<ASTNode> declarations;
	declarations.reserve(candidates.size());
	for (const TemplateNameLookupCandidate& candidate : candidates) {
		declarations.push_back(candidate.declaration);
	}
	return declarations;
}

std::vector<TemplateNameLookupCandidate> Parser::lookupFunctionTemplateCandidatesForInstantiation(
	std::string_view template_name,
	int recursion_depth) {
	std::vector<TemplateNameLookupCandidate> candidates;
	std::unordered_set<const void*> seen_declarations;
	const StringHandle template_name_handle =
		StringTable::getOrInternStringHandle(template_name);
	const bool name_is_qualified = template_name.find("::") != std::string_view::npos;
	const bool has_definition_lookup_context =
		current_template_definition_lookup_context_ != nullptr &&
		current_template_definition_lookup_context_->is_valid();
	bool qualified_owner_is_namespace = false;
	if (name_is_qualified) {
		const size_t scope_sep = template_name.rfind("::");
		std::string_view scope_prefix = template_name.substr(0, scope_sep);
		qualified_owner_is_namespace = gSymbolTable.resolve_namespace_handle(scope_prefix).isValid();
	}

	auto append_candidates = [&](const TemplateNameLookupResult& lookup_result) {
		for (const TemplateNameLookupCandidate& candidate : lookup_result.candidates) {
			if (candidate.identity.kind != TemplateDeclarationKind::FunctionTemplate) {
				continue;
			}
			const void* declaration_address = candidate.declaration.raw_pointer();
			if (declaration_address == nullptr) {
				continue;
			}
			if (!seen_declarations.insert(declaration_address).second) {
				continue;
			}
			candidates.push_back(candidate);
		}
	};

	TemplateNameLookupRequest primary_request = buildFunctionTemplateLookupRequest(
		template_name_handle,
		name_is_qualified ? TemplateNameLookupKind::Qualified : TemplateNameLookupKind::Ordinary,
		false);
	append_candidates(gTemplateRegistry.lookupTemplateName(primary_request));

	if (candidates.empty() && !name_is_qualified) {
		NamespaceHandle current_handle = gSymbolTable.get_current_namespace_handle();
		while (!current_handle.isGlobal() && candidates.empty()) {
			StringHandle qualified_handle = gNamespaceRegistry.buildQualifiedIdentifier(
				current_handle,
				template_name_handle);
			TemplateNameLookupRequest qualified_request = buildFunctionTemplateLookupRequest(
				qualified_handle,
				TemplateNameLookupKind::Qualified,
				false);
			append_candidates(gTemplateRegistry.lookupTemplateName(qualified_request));
			if (candidates.empty()) {
				FLASH_LOG_FORMAT(
					Templates,
					Debug,
					"[depth={}]: Template '{}' not found, trying qualified name '{}'",
					recursion_depth,
					template_name,
					StringTable::getStringView(qualified_handle));
			}
			current_handle = gNamespaceRegistry.getParent(current_handle);
		}
	}

	if (candidates.empty() && !struct_parsing_context_stack_.empty()) {
		const auto& current_struct_context = struct_parsing_context_stack_.back();
		StringHandle current_struct_name =
			StringTable::getOrInternStringHandle(current_struct_context.struct_name);
		FLASH_LOG_FORMAT(
			Templates,
			Debug,
			"[depth={}]: Template '{}' not found, checking inherited templates from struct '{}'",
			recursion_depth,
			template_name,
			current_struct_context.struct_name);
		const std::vector<ASTNode>* inherited_templates =
			lookup_inherited_template(current_struct_name, template_name);
		if (inherited_templates != nullptr) {
			size_t overload_ordinal = 0;
			for (const ASTNode& inherited_node : *inherited_templates) {
				if (!inherited_node.is<TemplateFunctionDeclarationNode>()) {
					continue;
				}
				const void* declaration_address = inherited_node.raw_pointer();
				if (declaration_address == nullptr ||
					!seen_declarations.insert(declaration_address).second) {
					continue;
				}
				TemplateNameLookupCandidate candidate;
				candidate.declaration = inherited_node;
				candidate.identity.kind = TemplateDeclarationKind::FunctionTemplate;
				candidate.identity.lookup_name = template_name_handle;
				candidate.identity.declared_name =
					inherited_node
						.as<TemplateFunctionDeclarationNode>()
						.function_decl_node()
						.decl_node()
						.identifier_token()
						.handle();
				candidate.identity.declaration_address = declaration_address;
				candidate.identity.overload_ordinal = overload_ordinal++;
				candidates.push_back(candidate);
			}
		}
	}

	if (!candidates.empty() &&
		(!name_is_qualified ||
		 (qualified_owner_is_namespace && has_definition_lookup_context))) {
		std::vector<ASTNode> declarations =
			materializeFunctionTemplateCandidateDeclarations(candidates);
		filterPhase1OrdinaryFunctionOverloads(declarations);
		if (declarations.size() != candidates.size()) {
			std::unordered_set<const void*> kept_declarations;
			kept_declarations.reserve(declarations.size());
			for (const ASTNode& declaration : declarations) {
				kept_declarations.insert(declaration.raw_pointer());
			}
			candidates.erase(
				std::remove_if(
					candidates.begin(),
					candidates.end(),
					[&](const TemplateNameLookupCandidate& candidate) {
						return kept_declarations.count(
								   candidate.declaration.raw_pointer()) == 0;
					}),
				candidates.end());
		}
	}

	return candidates;
}

std::optional<ASTNode> Parser::try_instantiate_template_explicit(std::string_view template_name, std::span<const TemplateTypeArg> explicit_types, size_t call_arg_count) {
	TemplateInstantiationAttemptScope attempt_scope(template_name, explicit_types.size());
	if (!attempt_scope.allowed()) {
		FLASH_LOG(Templates, Error, attempt_scope.deny_message());
		return std::nullopt;
	}
	int recursion_depth = static_cast<int>(attempt_scope.nesting_depth());
	for (const TemplateTypeArg& arg : explicit_types) {
		if (arg.is_dependent || arg.dependent_name.isValid()) {
			return std::nullopt;
		}
	}
	// FIRST: Check if we have an explicit specialization for these template arguments
	// This handles cases like: template<> int sum<int, int>(int, int) being called as sum<int, int>(3, 7)
	auto specialization_opt = gTemplateRegistry.lookupSpecialization(template_name, explicit_types, *this);
	if (specialization_opt.has_value()) {
		FLASH_LOG(Templates, Debug, "Found explicit specialization for ", template_name);
		return *specialization_opt;
	}

	std::vector<ASTNode> all_templates =
		materializeFunctionTemplateCandidateDeclarations(
			lookupFunctionTemplateCandidatesForInstantiation(template_name, recursion_depth));
	if (all_templates.empty()) {
		return std::nullopt;	 // No template with this name
	}
	const bool outer_sfinae_context =
		template_instantiation_mode_ == TemplateInstantiationMode::SoftProbe;
	std::vector<size_t> overload_iteration_order;
	overload_iteration_order.resize(all_templates.size());
	std::iota(overload_iteration_order.begin(), overload_iteration_order.end(), size_t{0});
	if (!outer_sfinae_context) {
		constexpr int kNonFunctionTemplateScore = -1;
		std::vector<int> scores;
		scores.reserve(all_templates.size());
		for (const auto& node : all_templates) {
			scores.push_back(node.is<TemplateFunctionDeclarationNode>()
				? computeTemplateFunctionSpecificity(node.as<TemplateFunctionDeclarationNode>())
				: kNonFunctionTemplateScore);
		}
		std::stable_sort(
			overload_iteration_order.begin(),
			overload_iteration_order.end(),
			[&](size_t lhs_idx, size_t rhs_idx) {
				if (scores[lhs_idx] != scores[rhs_idx]) {
					return scores[lhs_idx] > scores[rhs_idx];
				}
				const ASTNode& lhs_node = all_templates[lhs_idx];
				const ASTNode& rhs_node = all_templates[rhs_idx];
				if (!lhs_node.is<TemplateFunctionDeclarationNode>() ||
					!rhs_node.is<TemplateFunctionDeclarationNode>()) {
					return false;
				}
				const CanonicalTemplatePartialOrdering ordering =
					semanticAnalysis().compareFunctionTemplatePartialOrdering(
						lhs_node.as<TemplateFunctionDeclarationNode>(),
						rhs_node.as<TemplateFunctionDeclarationNode>());
				return ordering == CanonicalTemplatePartialOrdering::FirstMoreSpecialized;
			});
	}

	struct ExplicitOverloadCandidate {
		size_t overload_idx = 0;
		const TemplateFunctionDeclarationNode* template_func = nullptr;
		TemplateArgumentVector template_args;
		std::vector<size_t> template_param_arg_starts;
		std::vector<size_t> template_param_arg_counts;
		std::optional<CallArgDeductionInfo> deduction_info;
		std::optional<TypeSpecifierNode> reparsed_trailing_return_type;
		FlashCpp::TemplateInstantiationKey key;
		uintptr_t overload_id = 0;
	};
	std::vector<ExplicitOverloadCandidate> viable_candidates;
	viable_candidates.reserve(all_templates.size());
	const bool use_shape_preselection =
		!outer_sfinae_context &&
		current_explicit_call_arg_types_ != nullptr &&
		all_templates.size() > 1;
	const bool use_overload_discriminated_key = all_templates.size() > 1;

	// Loop over all overloads for SFINAE support
	for (size_t sorted_idx = 0; sorted_idx < overload_iteration_order.size(); ++sorted_idx) {
		size_t overload_idx = overload_iteration_order[sorted_idx];
		const ASTNode& template_node = all_templates[overload_idx];
		if (!template_node.is<TemplateFunctionDeclarationNode>()) {
			continue;  // Not a function template, try next overload
		}

		const TemplateFunctionDeclarationNode& template_func = template_node.as<TemplateFunctionDeclarationNode>();
		const auto& template_params = template_func.template_parameters();
		const FunctionDeclarationNode& func_decl = template_func.function_decl_node();
		FLASH_LOG_FORMAT(Templates, Trace, "[explicit] func_decl name='{}' ns={}",
			func_decl.decl_node().identifier_token().value(),
			func_decl.namespace_handle().isValid()
				? gNamespaceRegistry.getQualifiedName(func_decl.namespace_handle())
				: "(invalid)");
		if (call_arg_count != SIZE_MAX &&
			!functionTemplateAcceptsCallArgumentCount(func_decl, call_arg_count)) {
			continue;
		}

		// Check if template has a variadic parameter pack
		bool has_variadic_pack = false;
		for (const auto& param : template_params) {
			if (param.is_variadic()) {
				has_variadic_pack = true;
				break;
			}
		}

		// Verify we have the right number of template arguments.
		size_t required_template_args = countRequiredTemplateArgsAfter(
			template_params, 0);
		size_t max_template_args = template_params.size();
		const bool can_deduce_remaining_explicit_args = current_explicit_call_arg_types_ != nullptr;
		if (!has_variadic_pack) {
			if ((!can_deduce_remaining_explicit_args && explicit_types.size() < required_template_args) ||
				explicit_types.size() > max_template_args) {
				continue;
			}
		} else if (!can_deduce_remaining_explicit_args && explicit_types.size() < required_template_args) {
			continue;
		}

		// Build template argument list
		TemplateArgumentVector template_args;
		std::vector<size_t> template_param_arg_starts(template_params.size(), SIZE_MAX);
		std::vector<size_t> template_param_arg_counts(template_params.size(), 0);
		size_t explicit_idx = 0;	 // Track position in explicit_types
		std::unordered_map<StringHandle, TemplateTypeArg, StringHash, StringEqual> param_name_to_arg;
		std::optional<CallArgDeductionInfo> deduction_info;
		const auto makeExplicitTemplateTemplateArg = [](const TemplateTypeArg& arg) -> TemplateTypeArg {
			StringHandle tpl_name_handle;
			if (arg.is_template_template_arg && arg.template_name_handle.isValid()) {
				tpl_name_handle = arg.template_name_handle;
			} else if (arg.category() == TypeCategory::Struct) {
				if (const TypeInfo* type_info = tryGetTypeInfo(arg.type_index)) {
					tpl_name_handle = type_info->name();
				}
			} else if (arg.is_dependent) {
				tpl_name_handle = arg.dependent_name;
			}
			TemplateTypeArg template_arg = TemplateTypeArg::makeTemplate(tpl_name_handle);
			if (arg.is_template_template_arg && arg.template_decl_id) {
				template_arg.template_decl_id = arg.template_decl_id;
				template_arg.template_owner_specialization = arg.template_owner_specialization;
			} else {
				stampPublishedTemplateArgumentIdentity(template_arg, tpl_name_handle);
			}
			return template_arg;
		};
		// Build a name-to-arg deduction map whenever call arg types are available,
		// regardless of whether the template has variadic parameters.
		// buildDeductionMapFromCallArgs now safely skips parameter-pack function slots,
		// so non-pack template params (T, U in template<T, U, ...Rest>) are pre-deduced
		// from the corresponding call argument positions.
		if (current_explicit_call_arg_types_ != nullptr) {
			// C++20 [temp.arg.explicit]/3: explicitly specified template arguments
			// are substituted before any remaining deduction is performed.  Seed the
			// deduction map with those bindings so call-argument pre-deduction does
			// not incorrectly reject an already-bound parameter pattern such as U*
			// when the call argument is a null pointer constant.
			std::unordered_map<StringHandle, TemplateTypeArg, StringHash, StringEqual> explicitly_bound_args;
			size_t explicit_seed_idx = 0;
			for (size_t param_idx = 0;
				 param_idx < template_params.size() && explicit_seed_idx < explicit_types.size();
				 ++param_idx) {
				const TemplateParameterNode& param = template_params[param_idx];
				if (param.is_variadic()) {
					size_t remaining_args = explicit_types.size() - explicit_seed_idx;
					explicit_seed_idx += remaining_args;
					continue;
				}
				explicitly_bound_args.emplace(param.nameHandle(), param.kind() == TemplateParameterKind::Template
					? makeExplicitTemplateTemplateArg(explicit_types[explicit_seed_idx])
					: explicit_types[explicit_seed_idx]);
				++explicit_seed_idx;
			}
			deduction_info = buildDeductionMapFromCallArgs(
				template_params,
				func_decl,
				*current_explicit_call_arg_types_,
				recursion_depth,
				&explicitly_bound_args);
			if (!deduction_info.has_value()) {
				continue;
			}
			param_name_to_arg = std::move(deduction_info->param_name_to_arg);
		}
		bool overload_mismatch = false;
		const auto recordTemplateParamArgRange = [&](size_t param_index, size_t arg_start_index) {
			template_param_arg_starts[param_index] = arg_start_index;
			template_param_arg_counts[param_index] = template_args.size() - arg_start_index;
		};
		for (size_t i = 0; i < template_params.size(); ++i) {
			const TemplateParameterNode& param = template_params[i];
			size_t arg_start_index = template_args.size();
			size_t pack_size = 0;
			if (param.is_variadic()) {
				size_t remaining_args = explicit_idx < explicit_types.size()
										   ? explicit_types.size() - explicit_idx
										   : 0;
				pack_size = remaining_args;
				if (current_explicit_call_arg_types_ == nullptr) {
					size_t required_after = countRequiredTemplateArgsAfter(
						template_params, i + 1);
					pack_size = remaining_args > required_after
									 ? remaining_args - required_after
									 : 0;
				}
				for (size_t j = 0; j < pack_size; ++j) {
					template_args.push_back(param.kind() == TemplateParameterKind::Template
						? makeExplicitTemplateTemplateArg(explicit_types[explicit_idx + j])
						: explicit_types[explicit_idx + j]);
				}
				explicit_idx += pack_size;
				if (param.kind() == TemplateParameterKind::Template) {
					recordTemplateParamArgRange(i, arg_start_index);
					continue;
				}
			} else if (param.kind() == TemplateParameterKind::Template) {
				if (explicit_idx < explicit_types.size()) {
					template_args.push_back(makeExplicitTemplateTemplateArg(explicit_types[explicit_idx]));
					++explicit_idx;
				} else if (!tryAppendDefaultTemplateArg(param, template_params, template_args, func_decl.namespace_handle())) {
					overload_mismatch = true;
					break;
				}
				recordTemplateParamArgRange(i, arg_start_index);
				continue;
			}
			if (param.is_variadic()) {
				// Only non-template packs reach the deduced pack suffix below.
				const TemplateArgumentVector* deduced_pack = nullptr;
				if (deduction_info.has_value()) {
					auto deduced_pack_it =
						deduction_info->param_name_to_pack_args.find(param.nameHandle());
					if (deduced_pack_it != deduction_info->param_name_to_pack_args.end()) {
						deduced_pack = &deduced_pack_it->second;
					}
				}
				if (deduced_pack != nullptr) {
					bool explicit_prefix_matches = pack_size <= deduced_pack->size();
					for (size_t j = 0; explicit_prefix_matches && j < pack_size; ++j) {
						explicit_prefix_matches =
							template_args[arg_start_index + j] == (*deduced_pack)[j];
					}
					if (!explicit_prefix_matches) {
						overload_mismatch = true;
						break;
					}
					for (size_t j = pack_size; j < deduced_pack->size(); ++j) {
						template_args.push_back((*deduced_pack)[j]);
					}
				}
				// Pack-aware explicit deduction (Phase 6): explicit args can seed the
				// front of the template-parameter pack and the remainder is deduced from
				// the mapped function-parameter-pack call-arg slice.
				// This handles e.g. count_rest<int>(1, 2, 3) → T=int explicit,
				// Rest deduced as {int,int} from call args 1 and 2, and mixed
				// explicit+deduced pack cases such as pack<int>(1, 2.0).
				// NOTE: current_explicit_call_arg_types_ may be null here — the
				// deduction-map build block (lines ~980-990) is conditional and does
				// not guarantee non-null for this later point in the same function.
				// IMPORTANT: only apply this block for template-parameter packs that
				// participate in the function-parameter pack expansion.  A template may
				// have multiple packs (e.g. template<int... Ns, typename... Ts>), where
				// only Ts expands in the function signature.  The guard uses
				// function_pack_dependent_param_names, which covers both the primary
				// pack (Ts) and co-packs (Us in "Pair<Ts,Us>...").
				if (current_explicit_call_arg_types_ != nullptr &&
					deduction_info.has_value() &&
					deduced_pack == nullptr &&
					deduction_info->function_pack_call_arg_start != SIZE_MAX &&
					deduction_info->function_pack_dependent_param_names.count(param.nameHandle())) {
					const size_t pack_call_arg_count =
						deduction_info->function_pack_call_arg_end > deduction_info->function_pack_call_arg_start
							? deduction_info->function_pack_call_arg_end - deduction_info->function_pack_call_arg_start
							: 0;
					// Overload-mismatch check only for the primary pack (the one whose
					// name matches function_pack_template_param_name).  Co-packs always
					// end up with the same count as the primary pack.
					if (deduction_info->function_pack_template_param_name == param.nameHandle() &&
						pack_size > pack_call_arg_count) {
						overload_mismatch = true;
						break;
					}
					for (size_t j = deduction_info->function_pack_call_arg_start + pack_size;
						 j < deduction_info->function_pack_call_arg_end &&
						 j < current_explicit_call_arg_types_->size();
						 ++j) {
						const TypeSpecifierNode& call_arg = (*current_explicit_call_arg_types_)[j];
						bool pushed = false;
						if (auto extracted_arg = extractNestedTemplateArgForDependentName(
								deduction_info->function_pack_element_type_index,
								call_arg.type_index(),
								param.nameHandle())) {
							template_args.push_back(*extracted_arg);
							pushed = true;
						}
						if (!pushed) {
							template_args.push_back(TemplateTypeArg::makeTypeSpecifier(call_arg));
						}
					}
				}
				recordTemplateParamArgRange(i, arg_start_index);
			} else {
				if (explicit_idx < explicit_types.size()) {
					template_args.push_back(explicit_types[explicit_idx]);
					++explicit_idx;
				} else {
					// No explicit arg left — try name-based deduction (pre-deduced map)
					// first, then positional fallback for trailing params after a pack,
					// then default, then overload mismatch.
					StringHandle param_handle = param.nameHandle();
					auto map_it = param_name_to_arg.find(param_handle);
					if (map_it != param_name_to_arg.end()) {
						template_args.push_back(param.kind() == TemplateParameterKind::Template
							? makeExplicitTemplateTemplateArg(map_it->second)
							: map_it->second);
						recordTemplateParamArgRange(i, arg_start_index);
						continue;
					}
					if (tryAppendDefaultTemplateArg(param, template_params, template_args, func_decl.namespace_handle())) {
						recordTemplateParamArgRange(i, arg_start_index);
						continue;
					}

					// No explicit arg, no call arg to deduce from, and no usable default.
					FLASH_LOG_FORMAT(Templates, Trace, "Template overload mismatch: need argument at position {} but only {} types provided",
									 explicit_idx, explicit_types.size());
					overload_mismatch = true;
					break;
				}
				recordTemplateParamArgRange(i, arg_start_index);
			}
		}
		if (overload_mismatch)
			continue;  // SFINAE: try next overload

		if (anyTemplateArgIsStructurallyDependent(template_args)) {
			continue;
		}

		// CHECK REQUIRES CLAUSE CONSTRAINT BEFORE INSTANTIATION
		if (template_func.has_requires_clause()) {
			const RequiresClauseNode& requires_clause =
				template_func.requires_clause()->as<RequiresClauseNode>();

			// Get template parameter names for evaluation
			TemplateParamNameViewVector eval_param_names;
			for (const auto& tparam_node : template_params) {
				eval_param_names.push_back(tparam_node.name());
			}

			// Create a copy of explicit_types with template template arg flags properly set
			TemplateArgumentVector constraint_eval_args = template_args;

			FLASH_LOG(Templates, Trace, "  Evaluating constraint with ", constraint_eval_args.size(), " template args and ", eval_param_names.size(), " param names");

			// Evaluate the constraint with the template arguments
			auto constraint_result = evaluateConstraint(requires_clause.constraint_expr(), constraint_eval_args, eval_param_names, *this, template_params);

			FLASH_LOG(Templates, Trace, "  Constraint evaluation result: satisfied=", constraint_result.satisfied());

			if (!constraint_result.satisfied()) {
				// Constraint not satisfied - report detailed error
				std::string args_str;
				for (size_t j = 0; j < constraint_eval_args.size(); ++j) {
					if (j > 0)
						args_str += ", ";
					args_str += constraint_eval_args[j].toString();
				}

				logTemplateRequiresClauseFailure(
					!isTemplateInstantiationFailureProbeMode(),
					template_name,
					constraint_result,
					args_str);

				// Don't create instantiation - constraint failed, try next overload
				continue;
			}
		}

		// CHECK CONCEPT CONSTRAINTS ON TEMPLATE PARAMETERS (C++20 abbreviated templates)
		// For parameters like `template<IsInt _T0>` (from `IsInt auto x`), evaluate the concept
		{
			bool concept_failed = false;
			forEachNonPackTemplateParamArgBinding(
				template_params,
				template_args,
				[&](const TemplateParameterNode& param, const TemplateTypeArg& bound_arg, size_t) {
					if (!param.has_concept_constraint() || overload_mismatch || concept_failed)
						return;
					std::string_view concept_name = param.concept_constraint();
					auto concept_opt = gConceptRegistry.lookupConcept(concept_name);
					if (!concept_opt.has_value())
						return;
					const auto& concept_node = concept_opt->as<ConceptDeclarationNode>();
					TemplateTypeArg concept_arg = bound_arg;
					concept_arg.ref_qualifier = ReferenceQualifier::None;
					TemplateArgumentVector concept_args;
					concept_args.push_back(concept_arg);
					auto constraint_result = evaluateConstraint(concept_node, concept_args, *this);
					if (!constraint_result.satisfied()) {
						FLASH_LOG(Parser, Error, "concept constraint '", concept_name, "' not satisfied for parameter '", param.name(), "' of '", template_name, "'");
						FLASH_LOG(Parser, Error, "  ", constraint_result.error_message);
						overload_mismatch = true;
						concept_failed = true;
					}
				});
			if (overload_mismatch || concept_failed)
				continue;
		}
		if (overload_mismatch)
			continue;  // SFINAE: concept constraint failed, try next overload

		// SFINAE for trailing return type: if the function has a declaration position for re-parsing,
		// always re-parse the return type with substituted template parameters.
		// During template parsing, trailing return types like decltype(u->foo(), void(), true)
		// may resolve to concrete types (e.g., bool) even when they contain dependent expressions.
		// The re-parse with concrete template arguments will fail if substitution is invalid.
		std::optional<TypeSpecifierNode> reparsed_trailing_return_type;
		if (func_decl.has_trailing_return_type_position()) {
			FlashCpp::ScopedState guard_ptb(parsing_template_depth_);
			FlashCpp::ScopedState guard_param_names(currentTemplateParamState());
			FlashCpp::ScopedState guard_subs(template_param_substitutions_);
			FlashCpp::ScopedState guard_sfinae_map(sfinae_type_map_);
			auto saved_pack_param_info = std::move(pack_param_info_);
			pack_param_info_.clear();
			auto restore_pack_param_info = ScopeGuard([&]() {
				pack_param_info_ = std::move(saved_pack_param_info);
			});
			if (deduction_info.has_value() &&
				deduction_info->function_pack_call_arg_start != SIZE_MAX &&
				deduction_info->function_pack_call_arg_end != SIZE_MAX) {
				const size_t function_pack_size =
					deduction_info->function_pack_call_arg_end -
					deduction_info->function_pack_call_arg_start;
				for (const ASTNode& param_node : func_decl.parameter_nodes()) {
					if (!param_node.is<DeclarationNode>()) {
						continue;
					}
					const DeclarationNode& param_decl =
						param_node.as<DeclarationNode>();
					if (param_decl.is_parameter_pack()) {
						pack_param_info_.push_back({
							param_decl.identifier_token().value(),
							deduction_info->function_pack_call_arg_start,
							function_pack_size});
					}
				}
			}
			ScopedParserInstantiationContext guard_instantiation_mode(*this, TemplateInstantiationMode::SoftProbe, StringHandle{});
			parsing_template_depth_ = 0;	 // suppress template body context during SFINAE
			clearCurrentTemplateParameters();  // No dependent names during SFINAE
			TemplateEnvironment substitution_environment = buildTemplateEnvironment(
				template_params,
				template_args,
				nullptr);
			template_param_substitutions_.clear();
			populateTemplateParamSubstitutions(
				template_param_substitutions_,
				substitution_environment);
			for (const TemplateParameterNode& template_param : template_params) {
				pushCurrentTemplateParamName(template_param.nameHandle());
			}
			sfinae_type_map_.clear();

			SaveHandle sfinae_pos = save_token_position();
			restore_lexer_position_only(func_decl.trailing_return_type_position());
			advance();  // consume '->'

			FlashCpp::TemplateParameterScope sfinae_scope;
			registerTypeParamsInScope(
				substitution_environment,
				sfinae_scope,
				&sfinae_type_map_);

			NamespaceHandle source_namespace = func_decl.namespace_handle();
			TemplateVector<NamespaceHandle, 8> entered_namespaces;
			NamespaceHandle current_namespace = source_namespace;
			while (current_namespace.isValid() && !current_namespace.isGlobal()) {
				entered_namespaces.push_back(current_namespace);
				current_namespace = gNamespaceRegistry.getParent(current_namespace);
			}
			for (int namespace_index = static_cast<int>(entered_namespaces.size()) - 1;
				 namespace_index >= 0;
				 --namespace_index) {
				gSymbolTable.enter_namespace(entered_namespaces[namespace_index]);
			}
			auto exit_sfinae_namespace = ScopeGuard([&]() {
				for (size_t namespace_index = 0; namespace_index < entered_namespaces.size(); ++namespace_index) {
					gSymbolTable.exit_scope();
				}
			});

			// Register function parameters so they're visible in decltype expressions.
			// Materialize substituted parameter types first so expressions like
			// decltype(u->foo(), true) see `u` as `HasFoo*` (or concrete equivalent),
			// not as an unresolved template-parameter placeholder.
			FlashCpp::SymbolTableScope sfinae_param_scope(ScopeType::Function);
			OverloadResolutionCandidateVector sfinae_params;
			sfinae_params.reserve(func_decl.parameter_nodes().size());
			for (const ASTNode& param_node : func_decl.parameter_nodes()) {
				if (!param_node.is<DeclarationNode>()) {
					sfinae_params.push_back(param_node);
					continue;
				}

				const DeclarationNode& original_param = param_node.as<DeclarationNode>();
				TypeSpecifierNode substituted_type = original_param.type_specifier_node();
				TypeIndex substituted_index = substitute_template_parameter(
					original_param.type_specifier_node(),
					template_params,
					template_args);
				if (substituted_index.is_valid() &&
					substituted_index.category() != TypeCategory::Invalid) {
					substituted_type.set_type_index(substituted_index);
				}

				ASTNode substituted_type_node = emplace_node<TypeSpecifierNode>(substituted_type);
				ASTNode substituted_param = emplace_node<DeclarationNode>(
					substituted_type_node,
					original_param.identifier_token());
				sfinae_params.push_back(substituted_param);
			}
			register_parameters_in_scope(sfinae_params);

			auto return_type_result = parse_type_specifier();
			if (return_type_result.node().has_value() && return_type_result.node()->is<TypeSpecifierNode>()) {
				auto& rt = return_type_result.node()->as<TypeSpecifierNode>();
				// The reparse is a type-id; consume the ptr-operator chain that
				// parse_trailing_return_type_with_params would have consumed so a
				// member-pointer trailing return keeps its owner and pointer level.
				consumeSubstitutedTypeIdDeclarators(rt, func_decl.decl_node().type_specifier_node());
				applyMemberClassIdentityForSubstitution(rt, func_decl.decl_node().type_specifier_node());
			}
			// Explicitly exit the param scope before restoring the lexer position.
			gSymbolTable.exit_scope();
			sfinae_param_scope.dismiss();  // prevent double exit in destructor
			restore_lexer_position_only(sfinae_pos);
			// guard_ptb, guard_param_names and guard_sfinae_map restore their fields automatically

			if (return_type_result.is_error() ||
				!return_type_result.node().has_value() ||
				!return_type_result.node()->is<TypeSpecifierNode>()) {
				FLASH_LOG_FORMAT(Templates, Trace, "SFINAE: trailing return type re-parse failed for '{}', trying next overload", template_name);
				continue;  // SFINAE: this overload's return type failed, try next
			}
			reparsed_trailing_return_type = return_type_result.node()->as<TypeSpecifierNode>();

			// A complex pack expansion in a call operand is reduced to its
			// pattern type before overload resolution, so a missing member in a
			// later pack element never reaches the trailing-return reparse.
			// Inspect the decltype operand AST once more, then restore the lexer.
			const SaveHandle operand_validation_pos = save_token_position();
			restore_lexer_position_only(func_decl.trailing_return_type_position());
			advance();  // consume '->'
			bool immediate_pack_failure = false;
			const bool has_pack_binding = std::ranges::any_of(
				template_param_substitutions_,
				[](const TemplateParamSubstitution& substitution) { return substitution.is_pack; });
			if (has_pack_binding && peek() == "decltype"_tok) {
				advance();
				if (consume("("_tok)) {
					try {
						ParseResult operand = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Decltype);
						if (operand.node().has_value()) {
							AstTraversal::visitAST(*operand.node(), [&](const ASTNode& node) {
								if (immediate_pack_failure || !node.is<TypeSpecifierNode>()) {
									return;
								}
								const TypeIndex dependent_index = node.as<TypeSpecifierNode>().type_index();
								if (!dependent_index.is_valid()) {
									return;
								}
								const TypeInfo* dependent_info = tryGetTypeInfo(dependent_index);
								if (dependent_info == nullptr || !dependent_info->isDependentMemberType() ||
									!dependent_info->hasDependentQualifiedName()) {
									return;
								}
								const StringHandle owner_name = dependent_info->dependentQualifiedName()->owner_name;
								for (const TemplateParamSubstitution& substitution : template_param_substitutions_) {
									if (!substitution.is_pack || substitution.param_name != owner_name) {
										continue;
									}
									const Token param_token(Token::Type::Identifier, StringTable::getStringView(owner_name), 0, 0, 0);
									for (const TemplateTypeArg& bound_arg : substitution.pack_args) {
										if (bound_arg.is_value || bound_arg.is_template_template_arg || bound_arg.is_dependent) {
											continue;
										}
										TemplateParameterVector probe_params;
										TemplateArgumentVector probe_args;
										probe_params.emplace_back(owner_name, param_token);
										probe_args.push_back(bound_arg);
										const bool resolved = resolveDependentMemberTypeSemantic(
											*dependent_info, probe_params, probe_args, StringHandle{}) != nullptr;
										if (!resolved) {
											immediate_pack_failure = true;
											break;
										}
									}
									break;
								}
							});
						}
					} catch (const CompileError&) {
						// The authoritative trailing-return reparse already classified the failure.
					}
				}
			}
			restore_lexer_position_only(operand_validation_pos);
			discard_saved_token(operand_validation_pos);
			if (immediate_pack_failure) {
				FLASH_LOG_FORMAT(Templates, Trace, "SFINAE: immediate call pack member substitution failed for '{}'", template_name);
				continue;
			}
		}

		StringHandle key_name_handle = StringTable::getOrInternStringHandle(template_name);
		if (use_overload_discriminated_key) {
			StringBuilder discriminated_name_builder;
			key_name_handle = StringTable::getOrInternStringHandle(
				discriminated_name_builder
					.append(template_name)
					.append("$ol")
					.append(static_cast<uint64_t>(overload_idx))
					.commit());
		}
		auto key = FlashCpp::makeInstantiationKey(key_name_handle, template_args);
		if (!use_shape_preselection) {
			auto existing_inst = gTemplateRegistry.getInstantiation(key);
			if (existing_inst.has_value()) {
				return *existing_inst;
			}
		}

		viable_candidates.push_back(ExplicitOverloadCandidate{
			overload_idx,
			&template_func,
			std::move(template_args),
			std::move(template_param_arg_starts),
			std::move(template_param_arg_counts),
			std::move(deduction_info),
			std::move(reparsed_trailing_return_type),
			std::move(key),
			reinterpret_cast<uintptr_t>(&func_decl)});
	} // end of overload loop

	auto instantiate_explicit_candidate =
		[&](const ExplicitOverloadCandidate& candidate) -> std::optional<ASTNode> {
		if (candidate.template_func == nullptr) {
			return std::nullopt;
		}
		auto existing_inst = gTemplateRegistry.getInstantiation(candidate.key);
		if (existing_inst.has_value()) {
			return *existing_inst;
		}
		const TemplateFunctionDeclarationNode& template_func = *candidate.template_func;
		const FunctionDeclarationNode& func_decl = template_func.function_decl_node();
		const auto& template_params = template_func.template_parameters();
		std::optional<CallArgDeductionInfo> helper_deduction_info = candidate.deduction_info;
		std::optional<TypeSpecifierNode> reparsed_trailing_return_type = candidate.reparsed_trailing_return_type;
		std::span<const size_t> template_param_arg_starts_view(candidate.template_param_arg_starts);
		std::span<const size_t> template_param_arg_counts_view(candidate.template_param_arg_counts);
		FunctionTemplateInstantiationContext instantiation_context{
			template_name,
			template_func,
			func_decl,
			template_params,
			candidate.template_args,
			candidate.key,
			candidate.overload_id,
			recursion_depth};
		FunctionTemplateBindingData binding_data{
			nullptr,
			&template_param_arg_starts_view,
			&template_param_arg_counts_view,
			&helper_deduction_info,
			&reparsed_trailing_return_type};
		FunctionTemplateInstantiationFlags instantiation_flags =
			FunctionTemplateInstantiationFlags::ExplicitMaterialization;
		instantiation_flags = mergeInstantiationFlags(
			instantiation_flags,
			FunctionTemplateInstantiationFlags::CommitInstantiation);
		instantiation_flags = mergeInstantiationFlags(
			instantiation_flags,
			FunctionTemplateInstantiationFlags::RegisterInstantiation);
		instantiation_flags = mergeInstantiationFlags(
			instantiation_flags,
			FunctionTemplateInstantiationFlags::RunInlineHeuristic);
		return instantiateBoundFunctionTemplate(
			instantiation_context,
			binding_data,
			instantiation_flags);
	};

	auto instantiateIfCallArgsConvert =
		[&](const ExplicitOverloadCandidate& candidate) -> std::optional<ASTNode> {
		std::optional<ASTNode> instantiated = instantiate_explicit_candidate(candidate);
		if (!instantiated.has_value()) {
			return std::nullopt;
		}
		if (current_explicit_call_arg_types_ == nullptr) {
			return instantiated;
		}
		const FunctionDeclarationNode* func_decl = get_function_decl_node(*instantiated);
		if (func_decl == nullptr) {
			return std::nullopt;
		}
		if (callArgumentsHaveIncompatiblePointerToArrayPointee(
				*func_decl,
				*current_explicit_call_arg_types_)) {
			return std::nullopt;
		}
		return instantiated;
	};

	std::optional<size_t> preferred_candidate_index;
	if (preferred_definition_bound_template_declaration_ != nullptr) {
		for (size_t i = 0; i < viable_candidates.size(); ++i) {
			if (viable_candidates[i].template_func == nullptr) {
				continue;
			}
			if (static_cast<const void*>(viable_candidates[i].template_func) ==
				preferred_definition_bound_template_declaration_) {
				preferred_candidate_index = i;
				break;
			}
		}
		if (!preferred_candidate_index.has_value()) {
			return std::nullopt;
		}
	} else if (use_shape_preselection) {
		std::vector<ASTNode> shape_overloads;
		std::vector<size_t> shape_candidate_indices;
		shape_overloads.reserve(viable_candidates.size());
		shape_candidate_indices.reserve(viable_candidates.size());
		for (size_t i = 0; i < viable_candidates.size(); ++i) {
			const ExplicitOverloadCandidate& candidate = viable_candidates[i];
			if (candidate.template_func == nullptr) {
				continue;
			}
			const TemplateFunctionDeclarationNode& template_func = *candidate.template_func;
			const FunctionDeclarationNode& func_decl = template_func.function_decl_node();
			const auto& template_params = template_func.template_parameters();
			std::optional<CallArgDeductionInfo> helper_deduction_info = candidate.deduction_info;
			std::optional<TypeSpecifierNode> reparsed_trailing_return_type = candidate.reparsed_trailing_return_type;
			std::span<const size_t> template_param_arg_starts_view(candidate.template_param_arg_starts);
			std::span<const size_t> template_param_arg_counts_view(candidate.template_param_arg_counts);
			StringBuilder shape_name_builder;
			StringHandle shape_name_handle = StringTable::getOrInternStringHandle(
				shape_name_builder
					.append(template_name)
					.append("$explicit_shape_ol")
					.append(static_cast<uint64_t>(candidate.overload_idx))
					.commit());
			FlashCpp::TemplateInstantiationKey shape_key = FlashCpp::makeInstantiationKey(
				shape_name_handle,
				candidate.template_args);
			FunctionTemplateInstantiationContext instantiation_context{
				template_name,
				template_func,
				func_decl,
				template_params,
				candidate.template_args,
				shape_key,
				candidate.overload_id,
				recursion_depth};
			FunctionTemplateBindingData binding_data{
				nullptr,
				&template_param_arg_starts_view,
				&template_param_arg_counts_view,
				&helper_deduction_info,
				&reparsed_trailing_return_type};
			FunctionTemplateInstantiationFlags shape_flags =
				FunctionTemplateInstantiationFlags::SkipBodyMaterialization;
			shape_flags = mergeInstantiationFlags(
				shape_flags,
				FunctionTemplateInstantiationFlags::ExplicitMaterialization);
			ScopedParserInstantiationContext shape_guard(
				*this,
				TemplateInstantiationMode::HardUseCandidateProbe,
				StringHandle{});
			std::optional<ASTNode> shape_node = instantiateBoundFunctionTemplate(
				instantiation_context,
				binding_data,
				shape_flags);
			if (!shape_node.has_value() ||
				!shape_node->is<FunctionDeclarationNode>() ||
				shape_node->as<FunctionDeclarationNode>().failed_substitution()) {
				continue;
			}
			shape_overloads.push_back(*shape_node);
			shape_candidate_indices.push_back(i);
		}
		if (shape_overloads.size() == 1) {
			preferred_candidate_index = shape_candidate_indices[0];
		} else if (shape_overloads.size() > 1) {
			auto resolution = resolve_overload_with_argument_nodes(
				shape_overloads,
				*current_explicit_call_arg_types_,
				std::span<const ASTNode>{});
			if (resolution.has_match &&
				!resolution.is_ambiguous &&
				resolution.selected_overload != nullptr) {
				for (size_t i = 0; i < shape_overloads.size(); ++i) {
					if (resolution.selected_overload == &shape_overloads[i]) {
						preferred_candidate_index = shape_candidate_indices[i];
						break;
					}
				}
			}
		}
	}

	if (preferred_candidate_index.has_value() &&
		*preferred_candidate_index < viable_candidates.size()) {
		std::optional<ASTNode> preferred_instantiation =
			instantiateIfCallArgsConvert(viable_candidates[*preferred_candidate_index]);
		if (preferred_instantiation.has_value()) {
			return *preferred_instantiation;
		}
	}

	for (size_t i = 0; i < viable_candidates.size(); ++i) {
		if (preferred_candidate_index.has_value() && i == *preferred_candidate_index) {
			continue;
		}
		std::optional<ASTNode> instantiated =
			instantiateIfCallArgsConvert(viable_candidates[i]);
		if (instantiated.has_value()) {
			return *instantiated;
		}
	}

	return std::nullopt;	 // No overload matched
}

std::optional<ASTNode> Parser::try_instantiate_template_explicit(
	std::string_view template_name,
	std::span<const TemplateTypeArg> explicit_types,
	std::span<const TypeSpecifierNode> arg_types) {
	FlashCpp::ScopedState guard_explicit_call_arg_types(current_explicit_call_arg_types_);
	current_explicit_call_arg_types_ = &arg_types;
	return try_instantiate_template_explicit(template_name, explicit_types, arg_types.size());
}

// Try to instantiate a function template with the given argument types
// Returns the instantiated function declaration node if successful
std::optional<ASTNode> Parser::try_instantiate_template(std::string_view template_name, std::span<const TypeSpecifierNode> arg_types) {
	PROFILE_TEMPLATE_INSTANTIATION(template_name, "_func");

	TemplateInstantiationAttemptScope attempt_scope(template_name, arg_types.size());
	if (!attempt_scope.allowed()) {
		FLASH_LOG(Templates, Error, attempt_scope.deny_message());
		return std::nullopt;
	}
	int recursion_depth = static_cast<int>(attempt_scope.nesting_depth());

	std::vector<ASTNode> all_templates =
		materializeFunctionTemplateCandidateDeclarations(
			lookupFunctionTemplateCandidatesForInstantiation(template_name, recursion_depth));
	if (all_templates.empty()) {
		// This is expected for regular (non-template) functions - the caller will fall back
		// to creating a forward declaration. Only log at Debug level to avoid noise.
		FLASH_LOG(Templates, Trace, "[depth=", recursion_depth, "]: Template '", template_name, "' not found in registry");
		return std::nullopt;
	}

	FLASH_LOG_FORMAT(Templates, Trace, "[depth={}]: Found {} template overload(s) for '{}'",
					 recursion_depth, all_templates.size(), template_name);

	// Try each template overload in order.
	// For SFINAE: collect all viable matches and return the most specific one.
	// For non-SFINAE: return the first successful non-deferred match.
	bool outer_sfinae_context = template_instantiation_mode_ == TemplateInstantiationMode::SoftProbe;

	struct SfinaeCandidateEntry {
		ASTNode result;
		int specificity;
		bool is_deleted;
		size_t overload_idx;
	};
	std::vector<SfinaeCandidateEntry> sfinae_candidates;

	std::vector<size_t> overload_iteration_order;
	overload_iteration_order.resize(all_templates.size());
	std::iota(overload_iteration_order.begin(), overload_iteration_order.end(), size_t{0});
	if (!outer_sfinae_context) {
		constexpr int kNonFunctionTemplateScore = -1;

		std::vector<int> scores;
		scores.reserve(all_templates.size());
		for (const auto& node : all_templates) {
			scores.push_back(node.is<TemplateFunctionDeclarationNode>()
				? computeTemplateFunctionSpecificity(node.as<TemplateFunctionDeclarationNode>())
				: kNonFunctionTemplateScore);
		}
		std::stable_sort(
			overload_iteration_order.begin(),
			overload_iteration_order.end(),
			[&](size_t lhs_idx, size_t rhs_idx) {
				if (scores[lhs_idx] != scores[rhs_idx]) {
					return scores[lhs_idx] > scores[rhs_idx];
				}
				const ASTNode& lhs_node = all_templates[lhs_idx];
				const ASTNode& rhs_node = all_templates[rhs_idx];
				if (!lhs_node.is<TemplateFunctionDeclarationNode>() ||
					!rhs_node.is<TemplateFunctionDeclarationNode>()) {
					return false;
				}
				const CanonicalTemplatePartialOrdering ordering =
					semanticAnalysis().compareFunctionTemplatePartialOrdering(
						lhs_node.as<TemplateFunctionDeclarationNode>(),
						rhs_node.as<TemplateFunctionDeclarationNode>());
				return ordering == CanonicalTemplatePartialOrdering::FirstMoreSpecialized;
			});
	}

	if (!outer_sfinae_context && all_templates.size() > 1) {
		struct ShapeCandidate {
			size_t overload_idx;
			TemplateArgumentVector template_args;
			FlashCpp::TemplateInstantiationKey key;
			uintptr_t overload_id;
			std::optional<CallArgDeductionInfo> deduction_info;
		};
		std::vector<ShapeCandidate> shape_candidates;
		std::vector<ASTNode> shape_overloads;
		shape_candidates.reserve(all_templates.size());
		shape_overloads.reserve(all_templates.size());
		for (size_t sorted_idx = 0; sorted_idx < overload_iteration_order.size(); ++sorted_idx) {
			size_t overload_idx = overload_iteration_order[sorted_idx];
			const ASTNode& template_node = all_templates[overload_idx];
			if (!template_node.is<TemplateFunctionDeclarationNode>()) {
				continue;
			}

			const TemplateFunctionDeclarationNode& template_func =
				template_node.as<TemplateFunctionDeclarationNode>();
			const auto& template_params = template_func.template_parameters();
			const FunctionDeclarationNode& func_decl = template_func.function_decl_node();

			auto deduction_candidate = deduceTemplateCandidateViability(
				template_params,
				func_decl,
				arg_types,
				recursion_depth);
			if (!deduction_candidate.has_value()) {
				continue;
			}

			TemplateArgumentVector template_args = deduction_candidate->template_args;
			if (anyTemplateArgIsStructurallyDependent(template_args)) {
				continue;
			}

			const uintptr_t overload_id = reinterpret_cast<uintptr_t>(&func_decl);
			auto key = FlashCpp::makeInstantiationKey(
				makeOverloadDiscriminatedFunctionTemplateKeyName(
					template_name,
					func_decl),
				template_args);
			if (gTemplateRegistry.isFailedInstantiation(key, overload_id)) {
				continue;
			}

			std::optional<CallArgDeductionInfo> helper_deduction_info =
				std::move(deduction_candidate->deduction_info);
			FunctionTemplateInstantiationContext instantiation_context{
				template_name,
				template_func,
				func_decl,
				template_params,
				template_args,
				key,
				overload_id,
				recursion_depth};
			FunctionTemplateBindingData binding_data{
				&arg_types,
				nullptr,
				nullptr,
				&helper_deduction_info,
				nullptr};
			FunctionTemplateInstantiationFlags instantiation_flags =
				FunctionTemplateInstantiationFlags::SkipBodyMaterialization;

			ScopedParserInstantiationContext shape_guard(
				*this,
				TemplateInstantiationMode::HardUseCandidateProbe,
				StringHandle{});
			std::optional<ASTNode> signature_node = instantiateBoundFunctionTemplate(
				instantiation_context,
				binding_data,
				instantiation_flags);
			if (!signature_node.has_value() ||
				!signature_node->is<FunctionDeclarationNode>() ||
				signature_node->as<FunctionDeclarationNode>().failed_substitution()) {
				continue;
			}
			shape_candidates.push_back(ShapeCandidate{
				overload_idx,
				std::move(template_args),
				std::move(key),
				overload_id,
				std::move(helper_deduction_info)});
			shape_overloads.push_back(*signature_node);
		}

		if (shape_overloads.size() > 1) {
			auto resolution = resolve_overload_with_argument_nodes(
				shape_overloads,
				arg_types,
				std::span<const ASTNode>{});
			if (resolution.has_match &&
				!resolution.is_ambiguous &&
				resolution.selected_overload != nullptr) {
				for (size_t i = 0; i < shape_overloads.size(); ++i) {
					if (resolution.selected_overload == &shape_overloads[i]) {
						// Reuse the precomputed template_args from the shape probe to skip
						// redundant argument deduction for the winning candidate.
						ShapeCandidate& winner = shape_candidates[i];
						const ASTNode& winner_template_node = all_templates[winner.overload_idx];
						const TemplateFunctionDeclarationNode& winner_template_func =
							winner_template_node.as<TemplateFunctionDeclarationNode>();
						const FunctionDeclarationNode& winner_func_decl =
							winner_template_func.function_decl_node();
						const auto& winner_template_params =
							winner_template_func.template_parameters();

						// Check explicit specializations before body instantiation.
						auto specialization_opt = gTemplateRegistry.lookupSpecialization(
							template_name, winner.template_args, *this);
						if (specialization_opt.has_value()) {
							FLASH_LOG_FORMAT(Templates, Trace,
								"[depth={}]: Shape-winner: found explicit specialization for '{}'",
								recursion_depth, template_name);
							return *specialization_opt;
						}

						// Evaluate requires clause and concept constraints.
						if (winner_template_func.has_requires_clause()) {
							const RequiresClauseNode& rc =
								winner_template_func.requires_clause()->as<RequiresClauseNode>();
							TemplateParamNameViewVector param_names;
							for (const auto& tp : winner_template_params)
								param_names.push_back(tp.name());
							auto cr = evaluateConstraint(rc.constraint_expr(), winner.template_args, param_names, *this, winner_template_params);
							if (!cr.satisfied()) {
								failTemplateInstantiation(
									StringBuilder()
										.append("constraint not satisfied for template function '")
										.append(template_name)
										.append("'")
										.commit(),
									&winner.key,
									winner.overload_id);
								break;
							}
						}
						{
							bool concept_failed = false;
							forEachNonPackTemplateParamArgBinding(
								winner_template_params,
								winner.template_args,
								[&](const TemplateParameterNode& param, const TemplateTypeArg& bound_arg, size_t) {
									if (!param.has_concept_constraint() || concept_failed)
										return;
									auto concept_opt = gConceptRegistry.lookupConcept(param.concept_constraint());
									if (!concept_opt.has_value())
										return;
									const auto& concept_node = concept_opt->as<ConceptDeclarationNode>();
									TemplateTypeArg concept_arg = bound_arg;
									concept_arg.ref_qualifier = ReferenceQualifier::None;
									TemplateArgumentVector concept_args;
									concept_args.push_back(concept_arg);
									auto cr = evaluateConstraint(concept_node, concept_args, *this);
									if (!cr.satisfied()) {
										concept_failed = true;
									}
								});
							if (concept_failed) {
								failTemplateInstantiation(
									StringBuilder()
										.append("concept constraint not satisfied for template function '")
										.append(template_name)
										.append("'")
										.commit(),
									&winner.key,
									winner.overload_id);
								break;
							}
						}

						const bool cacheable = hasUsableTemplateFunctionDefinition(winner_func_decl);
						const bool commit = shouldCommitTemplateInstantiationArtifacts();
						FunctionTemplateInstantiationContext winner_ctx{
							template_name,
							winner_template_func,
							winner_func_decl,
							winner_template_params,
							winner.template_args,
							winner.key,
							winner.overload_id,
							recursion_depth};
						FunctionTemplateBindingData winner_binding{
							&arg_types,
							nullptr,
							nullptr,
							&winner.deduction_info,
							nullptr};
						FunctionTemplateInstantiationFlags winner_flags =
							FunctionTemplateInstantiationFlags::None;
						if (cacheable) {
							winner_flags = mergeInstantiationFlags(
								winner_flags,
								FunctionTemplateInstantiationFlags::CacheableInstantiation);
						}
						if (commit) {
							winner_flags = mergeInstantiationFlags(
								winner_flags,
								FunctionTemplateInstantiationFlags::CommitInstantiation);
						}
						winner_flags = mergeInstantiationFlags(
							winner_flags,
							FunctionTemplateInstantiationFlags::RegisterInstantiation);
						winner_flags = mergeInstantiationFlags(
							winner_flags,
							FunctionTemplateInstantiationFlags::MemoizeBodyReparseFailure);
						winner_flags = mergeInstantiationFlags(
							winner_flags,
							FunctionTemplateInstantiationFlags::RunInlineHeuristic);
						ScopedParserInstantiationContext guard_instantiation_mode(
							*this,
							selectTemplateCandidateProbeMode(),
							StringHandle{});
						std::optional<ASTNode> result = instantiateBoundFunctionTemplate(
							winner_ctx,
							winner_binding,
							winner_flags);
						if (result.has_value()) {
							FLASH_LOG_FORMAT(
								Templates,
								Debug,
								"[depth={}]: Shape-selected template overload {} for '{}'",
								recursion_depth,
								winner.overload_idx,
								template_name);
							return result;
						}
						break;
					}
				}
			}
		}
	}

	std::optional<ASTNode> deferred_forward_declaration_result;
	std::optional<std::pair<ASTNode, size_t>> first_non_sfinae_success;
	std::vector<std::pair<ASTNode, size_t>> tied_non_sfinae_successes;
	std::optional<int> non_sfinae_success_score;
	for (size_t sorted_idx = 0; sorted_idx < overload_iteration_order.size(); ++sorted_idx) {
		size_t overload_idx = overload_iteration_order[sorted_idx];
		const ASTNode& template_node = all_templates[overload_idx];

		if (!template_node.is<TemplateFunctionDeclarationNode>()) {
			FLASH_LOG_FORMAT(Templates, Trace, "[depth={}]: Skipping overload {} - not a function template",
							 recursion_depth, overload_idx);
			continue;
		}

		FLASH_LOG_FORMAT(Templates, Trace, "[depth={}]: Trying template overload {} for '{}'",
						 recursion_depth, overload_idx, template_name);

		// Enter the mode appropriate for this instantiation attempt.
		ScopedParserInstantiationContext guard_instantiation_mode(*this, selectTemplateCandidateProbeMode(), StringHandle{});

		// Try to instantiate this specific template
		std::optional<ASTNode> result = try_instantiate_single_template(template_node, template_name, arg_types, recursion_depth,
			FunctionTemplateInstantiation::Definition);

		if (result.has_value()) {
			const TemplateFunctionDeclarationNode& template_func =
				template_node.as<TemplateFunctionDeclarationNode>();
			const FunctionDeclarationNode& func_decl = template_func.function_decl_node();

			if (outer_sfinae_context) {
				// In SFINAE: collect all viable candidates for best-match selection.
				int spec = computeTemplateFunctionSpecificity(template_func);
				bool is_del = func_decl.is_deleted();
				FLASH_LOG_FORMAT(Templates, Trace,
					"[depth={}]: SFINAE candidate overload {} for '{}' specificity={} deleted={}",
					recursion_depth, overload_idx, template_name, spec, is_del);
				sfinae_candidates.push_back({*result, spec, is_del, overload_idx});
			} else {
				if (!hasUsableTemplateFunctionDefinition(func_decl) &&
					hasLaterUsableTemplateDefinitionWithMatchingShape(all_templates, overload_idx)) {
					FLASH_LOG_FORMAT(
						Templates,
						Debug,
						"[depth={}]: Deferring bodyless overload {} for '{}' until later matching definitions are checked",
						recursion_depth,
						overload_idx,
						template_name);
					if (!deferred_forward_declaration_result.has_value()) {
						deferred_forward_declaration_result = result;
					}
					continue;
				}
				FLASH_LOG_FORMAT(Templates, Debug, "[depth={}]: Successfully instantiated overload {} for '{}'",
								 recursion_depth, overload_idx, template_name);
				const int score = computeTemplateFunctionSpecificity(template_func);
				if (!non_sfinae_success_score.has_value()) {
					non_sfinae_success_score = score;
				} else if (score < *non_sfinae_success_score) {
					break;
				}
				if (!first_non_sfinae_success.has_value()) {
					first_non_sfinae_success.emplace(*result, overload_idx);
				} else {
					if (tied_non_sfinae_successes.empty()) {
						tied_non_sfinae_successes.push_back(*first_non_sfinae_success);
					}
					tied_non_sfinae_successes.emplace_back(*result, overload_idx);
				}
			}
		} else {
			// Instantiation failed - try next overload (SFINAE)
			FLASH_LOG_FORMAT(Templates, Trace, "[depth={}]: Overload {} failed substitution, trying next",
							 recursion_depth, overload_idx);
		}
	}

	if (first_non_sfinae_success.has_value()) {
		if (tied_non_sfinae_successes.empty()) {
			return first_non_sfinae_success->first;
		}
		CandidateMaximalityFlags is_maximal(tied_non_sfinae_successes.size());
		for (size_t first = 0; first < tied_non_sfinae_successes.size(); ++first) {
			for (size_t second = first + 1; second < tied_non_sfinae_successes.size(); ++second) {
				const ASTNode& first_node = all_templates[tied_non_sfinae_successes[first].second];
				const ASTNode& second_node = all_templates[tied_non_sfinae_successes[second].second];
				if (!first_node.is<TemplateFunctionDeclarationNode>() ||
					!second_node.is<TemplateFunctionDeclarationNode>()) {
					continue;
				}
				const CanonicalTemplatePartialOrdering ordering =
					semanticAnalysis().compareFunctionTemplatePartialOrdering(
						first_node.as<TemplateFunctionDeclarationNode>(),
						second_node.as<TemplateFunctionDeclarationNode>());
				if (ordering == CanonicalTemplatePartialOrdering::FirstMoreSpecialized) {
					is_maximal.clear(second);
				} else if (ordering == CanonicalTemplatePartialOrdering::SecondMoreSpecialized) {
					is_maximal.clear(first);
				}
			}
		}
		if (is_maximal.count() != 1) {
			FLASH_LOG_FORMAT(Templates, Debug, "[depth={}]: Ambiguous ordinary template candidate set for '{}'", recursion_depth, template_name);
			return std::nullopt;
		}
		for (size_t index = 0; index < tied_non_sfinae_successes.size(); ++index) {
			if (is_maximal.isMaximal(index)) {
				return tied_non_sfinae_successes[index].first;
			}
		}
	}

	// SFINAE best-match selection: pick the most specific successful candidate.
	if (!sfinae_candidates.empty()) {
		int best_specificity = sfinae_candidates[0].specificity;
		for (const auto& candidate : sfinae_candidates) {
			if (candidate.specificity > best_specificity) {
				best_specificity = candidate.specificity;
			}
		}
		// Collect the best non-deleted candidate (if any) at the best specificity level.
		// If every best-specificity candidate is `= delete`, treat it as a SFINAE failure:
		// per C++17 [temp.deduct.call], selecting a deleted function in the immediate
		// context of a decltype/SFINAE probe is itself a substitution failure. The
		// reparse path has already rejected overloads whose return-type substitution
		// failed (e.g. `enable_if<false>::type`), so any `= delete` candidate that
		// reaches this collection step is a genuine explicit SFINAE sentinel.
		const SfinaeCandidateEntry* single_best_non_deleted = nullptr;
		std::vector<const SfinaeCandidateEntry*> tied_best_non_deleted;
		for (const auto& candidate : sfinae_candidates) {
			if (candidate.specificity != best_specificity || candidate.is_deleted) {
				continue;
			}
			if (single_best_non_deleted == nullptr) {
				single_best_non_deleted = &candidate;
			} else {
				if (tied_best_non_deleted.empty()) {
					tied_best_non_deleted.push_back(single_best_non_deleted);
				}
				tied_best_non_deleted.push_back(&candidate);
			}
		}
		if (single_best_non_deleted == nullptr) {
			FLASH_LOG_FORMAT(Templates, Trace,
				"[depth={}]: SFINAE failure for '{}': all best-specificity candidates are = delete (specificity={})",
				recursion_depth, template_name, best_specificity);
			return std::nullopt;
		}
		const SfinaeCandidateEntry* selected = single_best_non_deleted;
		if (!tied_best_non_deleted.empty()) {
			// C++20 [temp.deduct.partial]: a non-unique maximal candidate is ambiguous. Do not resolve it by lookup or insertion order.
			CandidateMaximalityFlags is_maximal(tied_best_non_deleted.size());
			for (size_t first = 0; first < tied_best_non_deleted.size(); ++first) {
				for (size_t second = first + 1; second < tied_best_non_deleted.size(); ++second) {
					const ASTNode& first_node = all_templates[tied_best_non_deleted[first]->overload_idx];
					const ASTNode& second_node = all_templates[tied_best_non_deleted[second]->overload_idx];
					if (!first_node.is<TemplateFunctionDeclarationNode>() ||
						!second_node.is<TemplateFunctionDeclarationNode>()) {
						continue;
					}
					const CanonicalTemplatePartialOrdering ordering =
						semanticAnalysis().compareFunctionTemplatePartialOrdering(
							first_node.as<TemplateFunctionDeclarationNode>(),
							second_node.as<TemplateFunctionDeclarationNode>());
					if (ordering == CanonicalTemplatePartialOrdering::FirstMoreSpecialized) {
						is_maximal.clear(second);
					} else if (ordering == CanonicalTemplatePartialOrdering::SecondMoreSpecialized) {
						is_maximal.clear(first);
					}
				}
			}
			if (is_maximal.count() != 1) {
				FLASH_LOG_FORMAT(Templates, Trace, "[depth={}]: SFINAE ambiguity for '{}': no unique maximal candidate at specificity={}",
					recursion_depth, template_name, best_specificity);
				return std::nullopt;
			}
			for (size_t index = 0; index < tied_best_non_deleted.size(); ++index) {
				if (is_maximal.isMaximal(index)) {
					selected = tied_best_non_deleted[index];
					break;
				}
			}
		}
		FLASH_LOG_FORMAT(Templates, Trace,
			"[depth={}]: SFINAE best match for '{}' is overload {} specificity={} deleted=false",
			recursion_depth, template_name, selected->overload_idx, best_specificity);
		return selected->result;
	}

	if (deferred_forward_declaration_result.has_value()) {
		FLASH_LOG_FORMAT(
			Templates,
			Debug,
			"[depth={}]: Falling back to deferred bodyless overload for '{}'",
			recursion_depth,
			template_name);
		return deferred_forward_declaration_result;
	}

	// All overloads failed. In SFINAE/constraint probes, that is an ordinary
	// not-viable result, not a hard program diagnostic.
	if (isTemplateInstantiationFailureProbeMode()) {
		FLASH_LOG_FORMAT(Templates, Trace, "[depth={}]: All {} template overload(s) failed for '{}'",
						 recursion_depth, all_templates.size(), template_name);
	} else {
		FLASH_LOG_FORMAT(Templates, Error, "[depth={}]: All {} template overload(s) failed for '{}'",
						 recursion_depth, all_templates.size(), template_name);
	}
	return std::nullopt;
}

std::optional<TemplateArgumentVector> Parser::deduceTemplateArgsFromCall(
	const TemplateParameterVector& template_params,
	std::span<const TypeSpecifierNode> arg_types,
	const CallArgDeductionInfo& deduction_info,
	size_t function_pack_arg_start,
	int recursion_depth,
	NamespaceHandle source_namespace) {

	TemplateArgumentVector template_args;
	std::vector<TypeCategory> deduced_type_args;
	size_t next_deduced_type_arg = 0;
	std::vector<TemplateTypeArg> deduced_value_args;
	size_t next_deduced_value_arg = 0;
	const auto& param_name_to_arg = deduction_info.param_name_to_arg;
	const auto& pre_deduced_arg_indices = deduction_info.pre_deduced_arg_indices;
	size_t arg_index = 0;

	const auto skipPreDeducedArgs = [&]() {
		while (arg_index < arg_types.size() && pre_deduced_arg_indices.count(arg_index)) {
			++arg_index;
		}
	};
	const auto tryAppendPreDeducedArg = [&](StringHandle param_handle) {
		auto map_it = param_name_to_arg.find(param_handle);
		if (map_it == param_name_to_arg.end()) {
			return false;
		}
		template_args.push_back(map_it->second);
		return true;
	};

	for (const TemplateParameterNode& param : template_params) {
		if (param.kind() == TemplateParameterKind::Template) {
			skipPreDeducedArgs();
			if (arg_index >= arg_types.size()) {
				FLASH_LOG(Templates, Error, "[depth=", recursion_depth, "]: Not enough arguments to deduce template template parameter");
				return std::nullopt;
			}

			const TypeSpecifierNode& arg_type = arg_types[arg_index];
			if (arg_type.category() != TypeCategory::Struct) {
				FLASH_LOG(Templates, Error, "[depth=", recursion_depth, "]: Template template parameter requires struct argument, got type ", static_cast<int>(arg_type.type()));
				return std::nullopt;
			}

			TypeIndex type_index = arg_type.type_index();
			const TypeInfo* type_info = tryGetTypeInfo(type_index);
			if (type_info == nullptr) {
				FLASH_LOG(Templates, Error, "[depth=", recursion_depth, "]: Invalid type index ", static_cast<int>(type_index.index()));
				return std::nullopt;
			}
			if (!type_info->isTemplateInstantiation()) {
				std::string_view type_name = StringTable::getStringView(type_info->name());
				FLASH_LOG(Templates, Error, "[depth=", recursion_depth, "]: Type '", type_name, "' is not a template instantiation");
				return std::nullopt;
			}

			StringHandle inner_template_name = type_info->baseTemplateName();
			auto template_check = gTemplateRegistry.lookupTemplate(inner_template_name);
			if (!template_check.has_value()) {
				FLASH_LOG(Templates, Error, "[depth=", recursion_depth, "]: Template '", inner_template_name, "' not found");
				return std::nullopt;
			}

			TemplateTypeArg deduced_template_arg = TemplateTypeArg::makeTemplate(inner_template_name);
			deduced_template_arg.template_decl_id = type_info->publishedClassTemplatePrimary();
			deduced_template_arg.template_owner_specialization =
				tryGetDeducedTemplateArgumentOwner(*type_info, deduced_template_arg.template_decl_id);
			FLASH_LOG_FORMAT(Templates, Trace, "deduced TT '{}' primary={} owner={}",
				StringTable::getStringView(inner_template_name), deduced_template_arg.template_decl_id.value,
				deduced_template_arg.template_owner_specialization.value);
			template_args.push_back(deduced_template_arg);
			const auto& stored_args = type_info->templateArgs();
			for (const auto& stored_arg : stored_args) {
				if (stored_arg.is_value) {
					deduced_value_args.push_back(toTemplateTypeArg(stored_arg));
				} else {
					deduced_type_args.push_back(stored_arg.typeEnum());
				}
			}
			++arg_index;
			continue;
		}

		if (param.is_variadic()) {
			const auto deduced_pack_it = deduction_info.param_name_to_pack_args.find(param.nameHandle());
			if (deduced_pack_it != deduction_info.param_name_to_pack_args.end()) {
				for (const TemplateTypeArg& deduced_arg : deduced_pack_it->second) {
					TemplateTypeArg pack_arg = deduced_arg;
					pack_arg.is_pack = true;
					template_args.push_back(std::move(pack_arg));
				}
				continue;
			}
			if (param.kind() == TemplateParameterKind::NonType) {
				// With no deduced binding, the trailing non-type pack is empty.
				continue;
			}
		}
		if (param.kind() == TemplateParameterKind::Type) {
			if (param.is_variadic()) {
				// Prefer pack elements already bound by pairwise template-id
				// matching (e.g. Others from const Node<U, Others...>& vs
				// Node<int, float>). Only fall back to a function-parameter-pack
				// call-arg slice for true packs like Wrap<Ts>... xs.
				if (tryAppendPreDeducedArg(param.nameHandle())) {
					template_args.back().is_pack = true;
					continue;
				}
				// Gate call-arg consumption on the function-parameter pack.
				// If this param is NOT in the set of dependent pack names for the
				// function-parameter pack element type, it cannot be deduced from call args.
				// Produce an empty pack and continue.
				// The set contains the primary pack name for simple "Ts... args" cases and
				// ALL dependent pack names for multi-dependent types like "Pair<Ts, Us>...".
				if (!deduction_info.function_pack_dependent_param_names.count(param.nameHandle())) {
					continue;
				}
				if (function_pack_arg_start != SIZE_MAX) {
					arg_index = function_pack_arg_start;
				}
				while (arg_index < arg_types.size()) {
					if (pre_deduced_arg_indices.count(arg_index)) {
						++arg_index;
						continue;
					}
					const TypeSpecifierNode& ca_type = arg_types[arg_index];
					bool pushed = false;
					if (auto extracted_arg = extractNestedTemplateArgForDependentName(
							deduction_info.function_pack_element_type_index,
							ca_type.type_index(),
							param.nameHandle())) {
						TemplateTypeArg pack_arg = *extracted_arg;
						pack_arg.is_pack = true;
						template_args.push_back(std::move(pack_arg));
						pushed = true;
					}
					if (!pushed) {
						TemplateTypeArg pack_arg = TemplateTypeArg::makeTypeSpecifier(ca_type);
						const auto* pattern = deduction_info.function_pack_element_pattern
							? &*deduction_info.function_pack_element_pattern : nullptr;
						if (pattern != nullptr) {
							// Reuse the direct-parameter rules: by-value packs strip the
							// argument's cv/ref wrapper, `const T&` binds T to the referred
							// type, and forwarding references collapse lvalue arguments.
							if (pattern->reference_qualifier() == ReferenceQualifier::None) {
								pack_arg.ref_qualifier = ReferenceQualifier::None;
								pack_arg.cv_qualifier = CVQualifier::None;
							} else if (pattern->reference_qualifier() == ReferenceQualifier::LValueReference) {
								pack_arg.ref_qualifier = ReferenceQualifier::None;
								const auto argument_cv = static_cast<uint8_t>(pack_arg.cv_qualifier);
								const auto parameter_cv = static_cast<uint8_t>(pattern->cv_qualifier());
								pack_arg.cv_qualifier = static_cast<CVQualifier>(argument_cv & ~parameter_cv);
							} else if (isForwardingReferenceParameter(*pattern, template_params)) {
								pack_arg.ref_qualifier = ca_type.is_lvalue_reference()
									? ReferenceQualifier::LValueReference : ReferenceQualifier::None;
								pack_arg.cv_qualifier = ca_type.cv_qualifier();
							} else {
								pack_arg.ref_qualifier = ReferenceQualifier::None;
								const auto argument_cv = static_cast<uint8_t>(pack_arg.cv_qualifier);
								const auto parameter_cv = static_cast<uint8_t>(pattern->cv_qualifier());
								pack_arg.cv_qualifier = static_cast<CVQualifier>(argument_cv & ~parameter_cv);
							}
						}
						pack_arg.is_pack = true;
						template_args.push_back(std::move(pack_arg));
					}
					++arg_index;
				}
				continue;
			}

			StringHandle param_handle = param.nameHandle();
			if (tryAppendPreDeducedArg(param_handle)) {
				continue;
			}
			if (next_deduced_type_arg < deduced_type_args.size()) {
				TypeCategory deduced_type = deduced_type_args[next_deduced_type_arg++];
				template_args.push_back(TemplateTypeArg::makeType(nativeTypeIndex(deduced_type)));
				continue;
			}

			skipPreDeducedArgs();
			if (arg_index < arg_types.size() &&
				deduction_info.positional_deducible_param_names.count(param_handle)) {
				template_args.push_back(TemplateTypeArg::makeTypeSpecifier(arg_types[arg_index]));
				++arg_index;
				continue;
			}
			if (tryAppendDefaultTemplateArg(param, template_params, template_args, source_namespace)) {
				continue;
			}
			return std::nullopt;
		}

		StringHandle param_handle = param.nameHandle();
		if (tryAppendPreDeducedArg(param_handle)) {
			continue;
		}
		if (next_deduced_value_arg < deduced_value_args.size()) {
			template_args.push_back(deduced_value_args[next_deduced_value_arg++]);
			continue;
		}
		if (tryAppendDefaultTemplateArg(param, template_params, template_args, source_namespace)) {
			continue;
		}

		// SFINAE: a non-type template parameter could not be deduced from the
		// call arguments and has no usable default.  Callers treat std::nullopt
		// as "this overload does not match", so this path is part of normal
		// overload resolution and must not be logged as an error.
		std::string_view param_name_sv = StringTable::getStringView(param_handle);
		FLASH_LOG_FORMAT(Templates, Trace,
			"[depth={}]: SFINAE: non-type template parameter '{}' could not be deduced",
			recursion_depth, param_name_sv);
		return std::nullopt;
	}

	return template_args;
}

std::optional<Parser::TemplateDeductionCandidate> Parser::deduceTemplateCandidateViability(
	const TemplateParameterVector& template_params,
	std::span<const ASTNode> func_params,
	std::span<const TypeSpecifierNode> arg_types,
	NamespaceHandle source_namespace,
	int recursion_depth) {
	size_t min_required_args = 0;
	size_t non_pack_params = 0;
	bool has_function_parameter_pack = false;
	for (const ASTNode& param_node : func_params) {
		if (!param_node.is<DeclarationNode>()) {
			continue;
		}
		const DeclarationNode& param_decl = param_node.as<DeclarationNode>();
		if (isTemplateFunctionParameterPack(param_decl)) {
			has_function_parameter_pack = true;
			continue;
		}
		++non_pack_params;
		if (!param_decl.has_default_value()) {
			++min_required_args;
		}
	}
	if (arg_types.size() < min_required_args ||
		(!has_function_parameter_pack && arg_types.size() > non_pack_params)) {
		FLASH_LOG_FORMAT(Templates, Trace,
			"[depth={}]: SFINAE: argument count {} is not viable for template candidate "
			"(required={}, fixed_params={}, has_pack={})",
			recursion_depth,
			arg_types.size(),
			min_required_args,
			non_pack_params,
			has_function_parameter_pack);
		return std::nullopt;
	}

	size_t function_pack_arg_start = SIZE_MAX;
	if (has_function_parameter_pack) {
		size_t params_before_pack = 0;
		for (const ASTNode& param_node : func_params) {
			if (param_node.is<DeclarationNode>() &&
				isTemplateFunctionParameterPack(param_node.as<DeclarationNode>())) {
				break;
			}
			if (param_node.is<DeclarationNode>()) {
				++params_before_pack;
			}
		}
		function_pack_arg_start = std::min(arg_types.size(), params_before_pack);
	}

	auto deduce_viable_args = [&]() -> std::optional<TemplateDeductionCandidate> {
		auto deduction_info = buildDeductionMapFromCallArgs(
			template_params,
			func_params,
			arg_types,
			recursion_depth,
			nullptr);
		if (!deduction_info.has_value()) {
			return std::nullopt;
		}

		auto template_args = deduceTemplateArgsFromCall(template_params, arg_types, *deduction_info, function_pack_arg_start, recursion_depth, source_namespace);
		if (!template_args.has_value()) {
			return std::nullopt;
		}

		// This shape-only context is deliberately not used to materialize anything.
		// It makes the candidate viability/deduction boundary explicit and gives
		// later substitution checks a single TemplateInstantiationContext seed.
		TemplateInstantiationContext deduction_context = buildTemplateInstantiationContext(
			template_params,
			std::span<const TemplateTypeArg>(template_args->data(), template_args->size()),
			nullptr,
			TemplateSubstitutionFailurePolicy::ShapeOnly);
		(void)deduction_context;

		TemplateDeductionCandidate candidate;
		candidate.template_args = std::move(*template_args);
		candidate.deduction_info = std::move(*deduction_info);
		candidate.function_pack_arg_start = function_pack_arg_start;
		return candidate;
	};
	FrontendContext* context = frontendContext();
	const bool deduction_can_publish_state = std::any_of(template_params.begin(), template_params.end(),
		[](const TemplateParameterNode& param) {
			return param.has_default() || param.kind() != TemplateParameterKind::Type || param.is_variadic();
		});
	if (context == nullptr || !deduction_can_publish_state) {
		return deduce_viable_args();
	}
	// Deduction can reparse default template arguments and evaluate dependent
	// expressions. A failed deduction rolls back those candidate-local roots,
	// declarations, types, canonical records, and diagnostics; a successful
	// deduction commits the state referenced by its returned template arguments.
	// Required hard-use default-argument publications are replayed outside a
	// rolled-back transaction so only required effects survive candidate failure.
	ScopedParserCheckpointDeferral checkpoint_deferral(*this);
	FrontendScratchTransaction transaction = context->beginScratchTransaction();
	ScopedParserCheckpointSuppression checkpoint_suppression(*this);
	std::optional<TemplateDeductionCandidate> candidate = deduce_viable_args();
	checkpoint_suppression.suppress();
	if (candidate.has_value()) {
		transaction.commit();
	} else {
		transaction.rollback();
	}
	return candidate;
}

std::optional<Parser::TemplateDeductionCandidate> Parser::deduceTemplateCandidateViability(
	const TemplateParameterVector& template_params,
	const FunctionDeclarationNode& func_decl,
	std::span<const TypeSpecifierNode> arg_types,
	int recursion_depth) {
	if (!functionTemplateAcceptsCallArgumentCount(func_decl, arg_types.size())) {
		size_t required_params = countMinRequiredArgs(func_decl);
		if (arg_types.size() < required_params) {
			FLASH_LOG_FORMAT(Templates, Trace,
				"[depth={}]: SFINAE: argument count {} < required parameter count {}",
				recursion_depth, arg_types.size(), required_params);
		} else {
			FLASH_LOG_FORMAT(Templates, Trace,
				"[depth={}]: SFINAE: argument count {} > parameter count {}",
				recursion_depth, arg_types.size(), func_decl.parameter_nodes().size());
		}
		return std::nullopt;
	}
	return deduceTemplateCandidateViability(
		template_params,
		func_decl.parameter_nodes(),
		arg_types,
		func_decl.namespace_handle(),
		recursion_depth);
}

std::optional<Parser::TemplateDeductionCandidate> Parser::deduceTemplateCandidateViability(
	const TemplateParameterVector& template_params,
	const ConstructorDeclarationNode& ctor_decl,
	std::span<const TypeSpecifierNode> arg_types,
	int recursion_depth) {
	return deduceTemplateCandidateViability(
		template_params,
		ctor_decl.parameter_nodes(),
		arg_types,
		NamespaceHandle{},
		recursion_depth);
}

// Helper function: Try to instantiate a specific template node
// This contains the core instantiation logic extracted from try_instantiate_template
// Returns nullopt if instantiation fails (for SFINAE)
std::optional<ASTNode> Parser::try_instantiate_single_template(const ASTNode& template_node, std::string_view template_name,
	std::span<const TypeSpecifierNode> arg_types, int& recursion_depth, FunctionTemplateInstantiation instantiation) {
	const TemplateFunctionDeclarationNode& template_func = template_node.as<TemplateFunctionDeclarationNode>();
	const auto& template_params = template_func.template_parameters();
	const FunctionDeclarationNode& func_decl = template_func.function_decl_node();

	// Step 1: Deduce template arguments from function call arguments.
	// Type parameters (TemplateParameterKind::Type) and non-type parameters
	// (TemplateParameterKind::NonType) are both handled by buildDeductionMapFromCallArgs
	// and deduceTemplateArgsFromCall below.  The NOTE below is historical context
	// only; the helpers already cover non-type deduction via the is_value path.
	// More complex deduction (partial ordering, template-template params) is still
	// limited; see Phase 6 audit in docs/2026-04-21-phase5-slice-g-analysis.md.

	auto deduction_candidate = deduceTemplateCandidateViability(
		template_params,
		func_decl,
		arg_types,
		recursion_depth);
	if (!deduction_candidate.has_value()) {
		return std::nullopt;
	}
	TemplateArgumentVector template_args = std::move(deduction_candidate->template_args);
	std::optional<CallArgDeductionInfo> deduction_info = std::move(deduction_candidate->deduction_info);
	// template_args is already std::vector<TemplateTypeArg> — no conversion needed.
	if (anyTemplateArgIsStructurallyDependent(template_args)) {
		return std::nullopt;
	}

	// Step 2: Check if we already have this instantiation
	// Per-overload discriminator for the SFINAE failure memo.  Using the
	// address of the overload's FunctionDeclarationNode separates overloads
	// of the same template name whose deduced arg lists and arities are
	// identical but whose SFINAE predicates are not (e.g. two `process(T)`
	// overloads, one enabled for `is_int<T>` and the other for `is_double<T>`).
	const uintptr_t overload_id = reinterpret_cast<uintptr_t>(&func_decl);
	auto key = FlashCpp::makeInstantiationKey(
		makeOverloadDiscriminatedFunctionTemplateKeyName(
			template_name,
			func_decl),
		template_args);

	// SFINAE fast-path: if a previous probe against *this same overload*
	// already recorded a substitution failure for the same deduced args,
	// skip the entire reparse.  This is the N²-reparse elimination.
	if (gTemplateRegistry.isFailedInstantiation(key, overload_id)) {
		FLASH_LOG_FORMAT(Templates, Trace,
			"[depth={}]: SFINAE fast-path: '{}' previously failed substitution for this overload",
			recursion_depth, template_name);
		return std::nullopt;
	}

	const bool cacheable_instantiation = hasUsableTemplateFunctionDefinition(func_decl);

	if (cacheable_instantiation) {
		auto existing_inst = gTemplateRegistry.getInstantiation(key);
		if (existing_inst.has_value()) {
			// Defensive: if a future caller ever registers a FailedSubstitution
			// node under this key, treat it as a SFINAE miss rather than a hit.
			if (existing_inst->is<FunctionDeclarationNode>() &&
				existing_inst->as<FunctionDeclarationNode>().failed_substitution()) {
				FLASH_LOG_FORMAT(Templates, Trace,
					"[depth={}]: cached instantiation for '{}' is FailedSubstitution — skipping",
					recursion_depth, template_name);
				return std::nullopt;
			}
			PROFILE_TEMPLATE_CACHE_HIT(template_name, "_func");
			return *existing_inst;  // Return existing instantiation
		}
		PROFILE_TEMPLATE_CACHE_MISS(template_name, "_func");
	} else {
		FLASH_LOG_FORMAT(
			Templates,
			Debug,
			"[depth={}]: Not caching declaration-only instantiation for '{}'",
			recursion_depth,
			template_name);
	}

	// Check for explicit specialization before instantiating the primary template.
	auto specialization_opt = gTemplateRegistry.lookupSpecialization(template_name, template_args, *this);
	if (specialization_opt.has_value()) {
		FLASH_LOG(Templates, Debug, "[depth=", recursion_depth, "]: Found explicit specialization for deduced args of '", template_name, "'");
		return *specialization_opt;
	}

	// CHECK REQUIRES CLAUSE CONSTRAINT BEFORE INSTANTIATION
	FLASH_LOG(Templates, Trace, "Checking requires clause for template function '", template_name, "', has_requires_clause=", template_func.has_requires_clause());
	if (template_func.has_requires_clause()) {
		const RequiresClauseNode& requires_clause =
			template_func.requires_clause()->as<RequiresClauseNode>();

		// Get template parameter names for evaluation
		TemplateParamNameViewVector eval_param_names;
		for (const auto& tparam_node : template_params) {
			eval_param_names.push_back(tparam_node.name());
		}

		FLASH_LOG(Templates, Trace, "  Evaluating constraint with ", template_args.size(), " template args and ", eval_param_names.size(), " param names");

		// Evaluate the constraint with the template arguments
		auto constraint_result = evaluateConstraint(requires_clause.constraint_expr(), template_args, eval_param_names, *this, template_params);

		FLASH_LOG(Templates, Trace, "  Constraint evaluation result: satisfied=", constraint_result.satisfied());

		if (!constraint_result.satisfied()) {
			// Constraint not satisfied - report detailed error
			// Build template arguments string
			std::string args_str;
			for (size_t i = 0; i < template_args.size(); ++i) {
				if (i > 0)
					args_str += ", ";
				args_str += template_args[i].toString();
			}

			logTemplateRequiresClauseFailure(
				!isTemplateInstantiationFailureProbeMode(),
				template_name,
				constraint_result,
				args_str);

			// Don't create instantiation - constraint failed.
			// Memoize under a per-overload key so repeat SFINAE probes for the
			// same (template_name, args, overload) tuple short-circuit at the
			// entry fast-path instead of re-evaluating the requires-clause.
			// The failure is deterministic in those keys: the requires-clause
			// is a pure predicate over the deduced template arguments.
			return failTemplateInstantiation(
				StringBuilder()
					.append("constraint not satisfied for template function '")
					.append(template_name)
					.append("'")
					.commit(),
				&key,
				overload_id);
		}
	}

	// CHECK CONCEPT CONSTRAINTS ON TEMPLATE PARAMETERS (C++20 abbreviated templates)
	{
		bool concept_failed = false;
		forEachNonPackTemplateParamArgBinding(
			template_params,
			template_args,
			[&](const TemplateParameterNode& param, const TemplateTypeArg& bound_arg, size_t) {
				if (!param.has_concept_constraint() || concept_failed)
					return;
				std::string_view concept_name = param.concept_constraint();
				auto concept_opt = gConceptRegistry.lookupConcept(concept_name);
				if (!concept_opt.has_value())
					return;
				const auto& concept_node = concept_opt->as<ConceptDeclarationNode>();
				TemplateTypeArg concept_arg = bound_arg;
				concept_arg.ref_qualifier = ReferenceQualifier::None;
				TemplateArgumentVector concept_args;
				concept_args.push_back(concept_arg);
				auto constraint_result = evaluateConstraint(concept_node, concept_args, *this);
				if (!constraint_result.satisfied()) {
					if (isTemplateInstantiationFailureProbeMode()) {
						FLASH_LOG(Templates, Trace, "concept constraint '", concept_name, "' not satisfied for parameter '", param.name(), "' of '", template_name, "'");
						FLASH_LOG(Templates, Trace, "  ", constraint_result.error_message);
					} else {
						FLASH_LOG(Parser, Error, "concept constraint '", concept_name, "' not satisfied for parameter '", param.name(), "' of '", template_name, "'");
						FLASH_LOG(Parser, Error, "  ", constraint_result.error_message);
					}
					concept_failed = true;
				}
			});
		if (concept_failed) {
			// Memoize under the per-overload key: the concept predicate is
			// pure in the deduced template arguments, so a repeat probe for
			// this same (template_name, args, overload) tuple will fail
			// identically.  Short-circuiting at the entry fast-path avoids
			// redoing concept evaluation on every SFINAE retry.
			return failTemplateInstantiation(
				StringBuilder()
					.append("concept constraint not satisfied for template function '")
					.append(template_name)
					.append("'")
					.commit(),
				&key,
				overload_id);
		}
	}

	const bool commit_instantiation = shouldCommitTemplateInstantiationArtifacts();
	std::optional<CallArgDeductionInfo> helper_deduction_info = deduction_info;
	FunctionTemplateInstantiationContext instantiation_context{
		template_name,
		template_func,
		func_decl,
		template_params,
		template_args,
		key,
		overload_id,
		recursion_depth};
	FunctionTemplateBindingData binding_data{
		&arg_types,
		nullptr,
		nullptr,
		&helper_deduction_info,
		nullptr};
	if (instantiation == FunctionTemplateInstantiation::SignatureOnly) {
		return instantiateBoundFunctionTemplate(instantiation_context, binding_data, FunctionTemplateInstantiationFlags::SkipBodyMaterialization);
	}
	FunctionTemplateInstantiationFlags instantiation_flags = FunctionTemplateInstantiationFlags::None;
	if (cacheable_instantiation) {
		instantiation_flags = mergeInstantiationFlags(
			instantiation_flags,
			FunctionTemplateInstantiationFlags::CacheableInstantiation);
	}
	if (commit_instantiation) {
		instantiation_flags = mergeInstantiationFlags(
			instantiation_flags,
			FunctionTemplateInstantiationFlags::CommitInstantiation);
	}
	instantiation_flags = mergeInstantiationFlags(
		instantiation_flags,
		FunctionTemplateInstantiationFlags::RegisterInstantiation);
	instantiation_flags = mergeInstantiationFlags(
		instantiation_flags,
		FunctionTemplateInstantiationFlags::MemoizeBodyReparseFailure);
	instantiation_flags = mergeInstantiationFlags(
		instantiation_flags,
		FunctionTemplateInstantiationFlags::RunInlineHeuristic);
	return instantiateBoundFunctionTemplate(
		instantiation_context,
		binding_data,
		instantiation_flags);
}

// Get the mangled name for an instantiated class template using hash-based naming
// Example: Container<int> -> Container$a1b2c3d4 (hash-based, unambiguous)
