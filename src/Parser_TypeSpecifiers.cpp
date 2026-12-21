#include "Parser.h"
#include "CanonicalTypeAdapter.h"
#include "ConstExprEvaluator.h"
#include "ExpressionSubstitutor.h"
#include "FrontendContext.h"
#include "NameMangling.h"
#include "OverloadResolution.h"
#include "Parser_FunctionTypeHelpers.h"
#include "ParserTemplateClassShared.h"
#include "TemplateFunctionSignatureShape.h"
#include "TypeTraitEvaluator.h"

namespace {

struct AliasTemplateArity {
	size_t required = 0;
	size_t fixed = 0;
	bool has_pack = false;

	bool accepts(size_t count) const {
		return count >= required && (has_pack || count <= fixed);
	}
};

AliasTemplateArity aliasTemplateArity(const TemplateParameterVector& parameters) {
	AliasTemplateArity arity;
	for (const TemplateParameterNode& parameter : parameters) {
		if (parameter.is_variadic()) {
			arity.has_pack = true;
		} else {
			++arity.fixed;
			if (!parameter.has_default()) {
				++arity.required;
			}
		}
	}
	return arity;
}

// An array alias records the element size in its own specifier; the aggregate
// size is recovered by multiplying the resolved dimensions. Use that element
// size when materializing a use-site specifier so subscripting takes one
// element stride instead of the whole array's size.
int resolvedAliasElementSizeBits(const TypeInfo& type_info, const ResolvedAliasTypeInfo& resolved_alias) {
	if (!resolved_alias.has_ordered_declarator && !resolved_alias.pointee_array_declarator && !resolved_alias.isArray()) {
		return 0;
	}
	const TypeSpecifierNode* alias_spec = type_info.aliasTypeSpecifier();
	if (alias_spec == nullptr || alias_spec->size_in_bits() <= 0) {
		return 0;
	}
	return alias_spec->size_in_bits();
}

// [dcl.typedef]: a flat alias resolution still records every pointer level's
// cv in declarator_components. Rebuilding the chain from pointer_depth alone
// would turn "const int* const*" into "const int**", so copy each cv in the
// flat innermost-first order. Callers materialize references and arrays separately.
void addAliasPointerLevels(const ResolvedAliasTypeInfo& resolved_alias, TypeSpecifierNode& type_spec) {
	const std::vector<DeclaratorComponent>& components = resolved_alias.declarator_components;
	const auto projectsPointerLevel = [](const DeclaratorComponent& component) {
		return component.kind == DeclaratorComponentKind::Pointer || component.kind == DeclaratorComponentKind::MemberObjectPointer;
	};
	const size_t pointer_count = static_cast<size_t>(std::ranges::count_if(components, projectsPointerLevel));
	if (pointer_count != resolved_alias.pointer_depth) {
		type_spec.add_pointer_levels(static_cast<int>(resolved_alias.pointer_depth));
		return;
	}
	for (size_t index = components.size(); index-- > 0;) {
		if (projectsPointerLevel(components[index])) {
			type_spec.add_pointer_level(components[index].cv_qualifier);
		}
	}
}

// Materialize an alias chain onto a use-site specifier from its declarator shape
// instead of rebuilding the pointer spine from pointer_depth. The ordered alias
// components carry the cv written on each alias level's pointer object, which a
// bare depth count cannot recover.
TypeSpecifierNode makeTypeSpecifierFromResolvedAlias(const ResolvedAliasTypeInfo& resolved_alias, TypeIndex fallback_type_index, int type_size,
	const Token& type_name_token) {
	TypeSpecifierNode type_spec(resolved_alias.type_index.is_valid() ? resolved_alias.type_index : fallback_type_index, type_size, type_name_token,
		resolved_alias.cv_qualifier, ReferenceQualifier::None);
	if (resolved_alias.has_ordered_declarator) {
		type_spec.set_ordered_declarator(resolved_alias.ordered_declarator);
	} else {
		addAliasPointerLevels(resolved_alias, type_spec);
		if (resolved_alias.pointee_array_declarator) {
			type_spec.set_pointee_array_dimensions(resolved_alias.array_dimensions);
			type_spec.set_pointee_array_declarator(true);
		} else if (resolved_alias.isArray()) {
			type_spec.set_array_dimensions(resolved_alias.array_dimensions);
		}
		if (resolved_alias.has_unsized_outer_array_dimension) {
			type_spec.set_unsized_outer_array_dimension(true);
		}
	}
	if (resolved_alias.reference_qualifier != ReferenceQualifier::None) {
		type_spec.set_reference_qualifier(resolved_alias.reference_qualifier);
	}
	if (resolved_alias.function_signature.has_value()) {
		type_spec.set_function_signature(*resolved_alias.function_signature);
	}
	if (resolved_alias.has_member_class_owner()) {
		applyResolvedAliasMemberOwner(type_spec, resolved_alias);
	}
	applyResolvedAliasTemplateParameter(type_spec, resolved_alias);
	return type_spec;
}

// Substitution may already have expanded a nested alias target, so the alias
// target's outer declarator components are a prefix of the substituted spine.
// Refresh that prefix with the bounds-resolved target components instead of
// replacing the whole spine, which would drop the nested alias's pointer/cv
// levels.
void refreshSubstitutedAliasTargetDeclarator(TypeSpecifierNode& substituted_target, const TypeSpecifierNode& resolved_alias_target) {
	const std::span<const DeclaratorComponent> target_components = resolved_alias_target.declarator_components();
	std::vector<DeclaratorComponent> substituted_components(substituted_target.declarator_components().begin(), substituted_target.declarator_components().end());
	bool target_prefix_matches = substituted_components.size() >= target_components.size();
	for (size_t component_index = 0; target_prefix_matches && component_index < target_components.size(); ++component_index) {
		target_prefix_matches = substituted_components[component_index].kind == target_components[component_index].kind;
	}
	if (target_prefix_matches) {
		for (size_t component_index = 0; component_index < target_components.size(); ++component_index) {
			substituted_components[component_index] = target_components[component_index];
		}
	} else {
		substituted_components.assign(target_components.begin(), target_components.end());
	}
	substituted_target.set_ordered_declarator(std::move(substituted_components));
}

[[noreturn]] void throwPointerToReferenceType(DiagnosticEngine& diagnostics, Lexer& lexer, const Token& token) {
	throw makeStructuredCompileError(diagnostics, DiagnosticId::PointerToReferenceType, DiagnosticSeverity::Error,
		lexer.getSourceLocation(token), "Cannot form a pointer to reference type", {});
}

// Whether a canonical type is a builtin/record/enum value wrapped only by cv,
// pointer, or reference nodes. Arrays, specializations, callable types, and
// dependent defaults keep their own substitution path.
bool canonicalTypeIsBindableAliasDefault(const CanonicalTypeTable& table, TypeId type) {
	bool saw_pointer = false;
	bool saw_reference = false;
	for (;;) {
		const CanonicalTypeNode node = table.node(type);
		switch (node.kind) {
		case CanonicalTypeKind::Qualified:
		case CanonicalTypeKind::Pointer:
			if (!node.child) {
				return false;
			}
			saw_pointer |= node.kind == CanonicalTypeKind::Pointer;
			type = node.child;
			continue;
		case CanonicalTypeKind::LValueReference:
		case CanonicalTypeKind::RValueReference:
			if (!node.child || saw_pointer || saw_reference) {
				return false;
			}
			saw_reference = true;
			type = node.child;
			continue;
		case CanonicalTypeKind::Builtin:
		case CanonicalTypeKind::Record:
		case CanonicalTypeKind::Enum:
			return true;
		default:
			return false;
		}
	}
}

// Bind direct type defaults before a direct alias target is materialized.
// Each default is bound to its published type identity first so nominal
// defaults import as Record/Enum rather than a spelling placeholder. Dependent
// and callable defaults keep their own substitution path.
void appendAliasTypeDefaults(
	CanonicalTypeTable& table,
	const TemplateAliasNode& alias,
	TemplateArgumentVector& arguments) {
	const TemplateParameterVector& parameters = alias.template_parameters();
	if (arguments.size() >= parameters.size()) {
		return;
	}
	const size_t first_default = arguments.size();
	for (size_t index = arguments.size(); index < parameters.size(); ++index) {
		const TemplateParameterNode& parameter = parameters[index];
		if (parameter.is_variadic() || parameter.kind() != TemplateParameterKind::Type ||
			!parameter.has_default() || !parameter.default_value().is<TypeSpecifierNode>()) {
			return;
		}
		TypeSpecifierNode bound_default =
			parameter.default_value().as<TypeSpecifierNode>();
		tryBindPublishedTypeEntity(bound_default);
		const std::optional<TypeId> imported = tryImportSupportedCanonical(table, bound_default);
		if (!imported.has_value() ||
			!canonicalTypeIsBindableAliasDefault(table, *imported)) {
			return;
		}
	}
	for (size_t index = first_default; index < parameters.size(); ++index) {
		TypeSpecifierNode bound_default =
			parameters[index].default_value().as<TypeSpecifierNode>();
		tryBindPublishedTypeEntity(bound_default);
		arguments.emplace_back(std::move(bound_default));
	}
}

struct DependentMemberSegmentInfo {
	bool has_template_keyword = false;
	std::optional<TemplateArgInfoVector> template_args;
	// Type-only TypeSpecifierNode args when captured; absent means non-type
	// syntax or no capture, so Spec-rooted member template-id stamping fail-closes.
	std::optional<std::vector<TypeSpecifierNode>> type_arg_syntax;
};

bool dependentQualifiedOwnerNeedsTypename(
	TypeInfo::DependentQualifiedNameRecord::OwnerKind owner_kind) {
	return owner_kind !=
		TypeInfo::DependentQualifiedNameRecord::OwnerKind::CurrentInstantiation;
}

std::string_view dependentQualifiedOwnerKindName(
	TypeInfo::DependentQualifiedNameRecord::OwnerKind owner_kind) {
	switch (owner_kind) {
	case TypeInfo::DependentQualifiedNameRecord::OwnerKind::TemplateParameter:
		return "template parameter owner";
	case TypeInfo::DependentQualifiedNameRecord::OwnerKind::DependentInstantiation:
		return "dependent instantiation owner";
	case TypeInfo::DependentQualifiedNameRecord::OwnerKind::CurrentInstantiation:
		return "current instantiation owner";
	case TypeInfo::DependentQualifiedNameRecord::OwnerKind::UnknownSpecialization:
		return "unknown specialization owner";
	}
	return "dependent owner";
}

TemplateParamNameViewVector splitDependentMemberPathComponents(
	std::string_view member_path) {
	TemplateParamNameViewVector components;
	size_t start = 0;
	while (start < member_path.size()) {
		size_t sep = member_path.find("::", start);
		std::string_view component = sep == std::string_view::npos
			? member_path.substr(start)
			: member_path.substr(start, sep - start);
		if (!component.empty()) {
			components.push_back(component);
		}
		if (sep == std::string_view::npos) {
			break;
		}
		start = sep + 2;
	}
	return components;
}

// Split a dependent member path (e.g. "Inner::type") into components, strip any
// trailing template-argument list from each, and append them to the record's
// member chain. Centralizes logic shared by the dependent-record builders and
// keeps the path splitting bounds-safe.
void appendDependentMemberPathComponents(
	TypeInfo::DependentQualifiedNameRecord& record,
	std::string_view member_path) {
	for (std::string_view component : splitDependentMemberPathComponents(member_path)) {
		if (component.empty()) {
			continue;
		}
		if (size_t template_marker = component.find('<');
			template_marker != std::string_view::npos) {
			component = component.substr(0, template_marker);
		}
		TypeInfo::DependentQualifiedNameRecord::Member member;
		member.name = StringTable::getOrInternStringHandle(component);
		record.member_chain.push_back(std::move(member));
	}
}

bool appendTypeOnlyArgSpecifiers(
	std::span<const ASTNode> argument_nodes,
	std::vector<TypeSpecifierNode>& specifiers);

std::optional<std::vector<TypeSpecifierNode>> collectTypeOnlyArgSpecifiers(
	std::span<const ASTNode> argument_nodes) {
	std::vector<TypeSpecifierNode> specifiers;
	if (!appendTypeOnlyArgSpecifiers(argument_nodes, specifiers)) {
		return std::nullopt;
	}
	return specifiers;
}

bool appendTypeOnlyArgSpecifiers(
	std::span<const ASTNode> argument_nodes,
	std::vector<TypeSpecifierNode>& specifiers) {
	for (const ASTNode& argument_node : argument_nodes) {
		if (!argument_node.is<TypeSpecifierNode>()) {
			return false;
		}
	}
	specifiers.reserve(specifiers.size() + argument_nodes.size());
	for (const ASTNode& argument_node : argument_nodes) {
		specifiers.push_back(argument_node.as<TypeSpecifierNode>());
	}
	return true;
}

struct ClassTemplateArgSpecs {
	TemplateDeclId primary;
	// Joint syntax list (TypeSpecifierNode vs ExpressionNode ASTNode vs published
	// primary class TemplateDeclId, active template-template parameter, or typed value TypeId).
	// Stamp storage on TypeSpecifierNode stays parallel until type args are TypeIds;
	// then collapse it to CanonicalTemplateArgument.
	std::vector<std::variant<TypeSpecifierNode, ASTNode, TemplateDeclId, SpecDependentTemplateArg, TypeId>> args;
	// Canonical enclosing specializations, parallel to the TemplateDeclId entries in args.
	std::vector<TypeId> template_arg_owners;
};

bool isStampableDependentNttpArgument(const TemplateTypeArg& arg) {
	return arg.is_value &&
		(arg.is_dependent || arg.dependent_name.isValid() || arg.dependent_expr.has_value());
}

void applyCollectedClassTemplateArgSpecs(
	TypeSpecifierNode& type_spec,
	ClassTemplateArgSpecs collected) {
	bool has_non_type_or_template = false;
	for (const auto& arg : collected.args) {
		if (!std::holds_alternative<TypeSpecifierNode>(arg)) {
			has_non_type_or_template = true;
			break;
		}
	}
	if (!has_non_type_or_template) {
		std::vector<TypeSpecifierNode> type_args;
		type_args.reserve(collected.args.size());
		for (auto& arg : collected.args) {
			type_args.push_back(std::get<TypeSpecifierNode>(std::move(arg)));
		}
		type_spec.set_template_specialization(collected.primary, std::move(type_args));
		return;
	}
	std::vector<SpecTemplateArgKind> arg_kinds;
	std::vector<TypeSpecifierNode> type_args;
	std::vector<SpecNonTypeArgument> nttp_ids;
	std::vector<TemplateDeclId> template_ids;
	std::vector<SpecDependentTemplateArg> dependent_template_ids;
	std::vector<std::pair<size_t, TypeId>> owned_template_arguments;
	size_t collected_owner_index = 0;
	arg_kinds.reserve(collected.args.size());
	type_args.reserve(collected.args.size());
	nttp_ids.reserve(collected.args.size());
	template_ids.reserve(collected.args.size());
	dependent_template_ids.reserve(collected.args.size());
	DependentExpressionTable& exprs =
		requireFrontendContext().dependentExpressions();
	for (auto& arg : collected.args) {
		if (TypeSpecifierNode* type_arg = std::get_if<TypeSpecifierNode>(&arg)) {
			arg_kinds.push_back(SpecTemplateArgKind::Type);
			type_args.push_back(std::move(*type_arg));
			continue;
		}
		if (TemplateDeclId* template_arg = std::get_if<TemplateDeclId>(&arg)) {
			arg_kinds.push_back(SpecTemplateArgKind::Template);
			if (collected_owner_index < collected.template_arg_owners.size() &&
				collected.template_arg_owners[collected_owner_index]) {
				owned_template_arguments.emplace_back(arg_kinds.size(),
					collected.template_arg_owners[collected_owner_index]);
			}
			++collected_owner_index;
			template_ids.push_back(*template_arg);
			continue;
		}
		if (SpecDependentTemplateArg* template_arg =
				std::get_if<SpecDependentTemplateArg>(&arg)) {
			arg_kinds.push_back(SpecTemplateArgKind::DependentTemplate);
			dependent_template_ids.push_back(*template_arg);
			continue;
		}
		if (const TypeId* value_id = std::get_if<TypeId>(&arg)) {
			arg_kinds.push_back(SpecTemplateArgKind::Value);
			nttp_ids.emplace_back(*value_id);
			continue;
		}
		arg_kinds.push_back(SpecTemplateArgKind::NonType);
		nttp_ids.push_back(exprs.intern(std::get<ASTNode>(std::move(arg))));
	}
	type_spec.set_template_specialization_mixed(
		collected.primary,
		std::move(arg_kinds),
		std::move(type_args),
		std::move(nttp_ids),
		std::move(template_ids),
		std::move(dependent_template_ids));
	for (const auto [argument_index, owner] : owned_template_arguments) {
		type_spec.set_template_specialization_arg_owner(argument_index, owner);
	}
}

// Shared gates for class-template specialization stamping: published primary
// TemplateDeclId, fixed Type/NonType/Template arity or one final concrete type
// pack, and TypeSpecifierNode, explicit literal/dependent NTTP ExpressionNode,
// or a published primary-class TemplateDeclId argument. Dependent NTTPs retain
// their existing FrontendContext-owned ExprId identity. Deferred cases return
// nullopt; broken parameter/argument shape throws. The caller resolves the
// primary pattern node (identity-first for qualified member class-template
// spellings, registry fallback) via Parser::findClassTemplatePatternBySpelling.
std::optional<ClassTemplateArgSpecs> collectClassTemplateArgSpecs(
	const TemplateClassDeclarationNode* primary_pattern,
	std::span<const TemplateTypeArg> filled_args,
	std::span<const ASTNode> argument_syntax_nodes,
	Token token,
	TemplateDeclId active_template_decl,
	std::span<const StringHandle> active_template_param_names,
	std::span<const TemplateParameterKind> active_template_param_kinds,
	std::span<const PublishedTemplateParameterBinding> active_template_param_bindings) {
	if (primary_pattern == nullptr || !primary_pattern->has_template_decl_id()) {
		return std::nullopt;
	}
	const TemplateClassDeclarationNode& primary = *primary_pattern;
	const TemplateParameterVector& template_params = primary.template_parameters();
	std::optional<size_t> type_pack_index;
	for (size_t index = 0; index < template_params.size(); ++index) {
		const TemplateParameterNode& param = template_params[index];
		if (param.kind() != TemplateParameterKind::Type &&
			param.kind() != TemplateParameterKind::NonType &&
			param.kind() != TemplateParameterKind::Template) {
			return std::nullopt;
		}
		if (!param.is_variadic()) {
			continue;
		}
		if (param.kind() != TemplateParameterKind::Type ||
			index + 1 != template_params.size() || type_pack_index.has_value()) {
			return std::nullopt;
		}
		type_pack_index = index;
	}
	if (!type_pack_index.has_value() && filled_args.size() != template_params.size()) {
		return std::nullopt;
	}
	if (type_pack_index.has_value() &&
		(filled_args.size() < *type_pack_index ||
			filled_args.size() != argument_syntax_nodes.size())) {
		// Do not synthesize defaults or recover pack elements from flat TypeIndex
		// data. A concrete pack stamp requires one explicit type syntax node per
		// collected argument.
		return std::nullopt;
	}
	ClassTemplateArgSpecs collected;
	collected.primary = primary.template_decl_id();
	collected.args.reserve(filled_args.size());
	if (active_template_param_bindings.size() != active_template_param_names.size()) {
		throw InternalError("stamp template specialization: active parameter binding shape mismatch");
	}
	const auto stampPublishedTypeArgument = [&](TypeSpecifierNode type_arg, const TemplateTypeArg& arg) {
		tryBindPublishedTypeEntity(type_arg);
		const StringHandle syntax_name = type_arg.token().handle();
		const StringHandle parameter_name = syntax_name.isValid()
			? syntax_name
			: arg.dependent_name;
		if (!parameter_name.isValid()) {
			return type_arg;
		}
		for (size_t index = active_template_param_names.size(); index-- > 0;) {
			if (active_template_param_names[index] != parameter_name ||
				index >= active_template_param_kinds.size() ||
				active_template_param_kinds[index] != TemplateParameterKind::Type) {
				continue;
			}
			const PublishedTemplateParameterBinding binding =
				active_template_param_bindings[index];
			if (binding.template_decl) {
				type_arg.set_template_parameter_decl(binding.template_decl, binding.parameter_index);
			}
			break;
		}
		return type_arg;
	};
	for (size_t index = 0; index < filled_args.size(); ++index) {
		const TemplateParameterNode& param =
			template_params[type_pack_index.has_value() && index >= *type_pack_index
				? *type_pack_index
				: index];
		const TemplateTypeArg& arg = filled_args[index];
		if (arg.is_pack) {
			return std::nullopt;
		}
		if (param.kind() == TemplateParameterKind::Type) {
			if (!arg.isTypeArgument()) {
				throw InternalError("stamp template specialization: non-type arg for fixed type parameter");
			}
			if (index < argument_syntax_nodes.size()) {
				if (!argument_syntax_nodes[index].is<TypeSpecifierNode>()) {
					throw InternalError("stamp template specialization: type-arg syntax is not a TypeSpecifierNode");
				}
				collected.args.push_back(stampPublishedTypeArgument(
					argument_syntax_nodes[index].as<TypeSpecifierNode>(), arg));
			} else {
				collected.args.push_back(stampPublishedTypeArgument(
					makeTypeSpecifierFromTemplateTypeArg(arg, token), arg));
			}
			continue;
		}
		if (param.kind() == TemplateParameterKind::Template) {
			if (!arg.is_template_template_arg || !arg.template_name_handle.isValid()) {
				throw InternalError("stamp template specialization: non-template arg for fixed template parameter");
			}
			bool collected_dependent_template_arg = false;
			if (active_template_decl) {
				if (active_template_param_names.size() != active_template_param_kinds.size()) {
					throw InternalError("stamp template specialization: active template parameter shape mismatch");
				}
				for (size_t parameter_index = 0;
					 parameter_index < active_template_param_names.size();
					 ++parameter_index) {
					if (active_template_param_names[parameter_index] != arg.template_name_handle) {
						continue;
					}
					if (active_template_param_kinds[parameter_index] != TemplateParameterKind::Template) {
						return std::nullopt;
					}
					if (arg.dependent_name.isValid() &&
						arg.dependent_name != arg.template_name_handle) {
						return std::nullopt;
					}
					collected.args.push_back(SpecDependentTemplateArg{
						active_template_decl,
						static_cast<uint32_t>(parameter_index)});
					collected_dependent_template_arg = true;
					break;
				}
			}
			if (collected_dependent_template_arg) {
				continue;
			}
			if (arg.is_dependent) {
				return std::nullopt;
			}
			const std::optional<TemplateDeclId> template_argument_decl = tryResolveConcreteTemplateTemplateArgument(arg);
			if (!template_argument_decl.has_value()) {
				return std::nullopt;
			}
			collected.args.push_back(*template_argument_decl);
			collected.template_arg_owners.push_back(arg.template_owner_specialization);
			continue;
		}
		if (arg.is_value && !arg.is_dependent) {
			auto& table = requireFrontendContext().canonicalTypes();
			const auto* identity = arg.typedValueIdentity();
			const auto value_id = identity && identity->kind == FlashCpp::NonTypeValueIdentityKind::StructuralClass
				? tryImportCanonicalStructuralValue(table, identity->structural_value) : tryImportClassScalarValue(table, {template_params, filled_args, index});
			if (value_id.has_value()) {
				collected.args.push_back(*value_id);
				continue;
			}
		}
		// Dependent and unsupported source expressions keep opaque IDs.
		// Unsupported concrete value kinds remain deferred.
		if (index >= argument_syntax_nodes.size()) {
			return std::nullopt;
		}
		const ASTNode& syntax = argument_syntax_nodes[index];
		if (!syntax.is<ExpressionNode>()) {
			return std::nullopt;
		}
		const ExpressionNode& expr = syntax.as<ExpressionNode>();
		if (!arg.is_value ||
			(!isStampableNttpLiteralExpression(expr) &&
			 !isStampableDependentNttpArgument(arg))) {
			return std::nullopt;
		}
		collected.args.push_back(syntax);
	}
	return collected;
}

TypeInfo::DependentQualifiedNameRecord makeDependentQualifiedNameRecord(
	StringHandle owner_name,
	TypeIndex owner_type,
	TypeInfo::DependentQualifiedNameRecord::OwnerKind owner_kind,
	TemplateArgInfoVector owner_template_arguments,
	std::string_view member_path,
	std::span<const DependentMemberSegmentInfo> segment_infos) {
	TypeInfo::DependentQualifiedNameRecord record;
	record.owner_kind = owner_kind;
	record.owner_name = owner_name;
	record.owner_type = owner_type;
	record.names_current_instantiation =
		owner_kind == TypeInfo::DependentQualifiedNameRecord::OwnerKind::CurrentInstantiation;
	record.owner_template_arguments = TypeInfo::DependentQualifiedNameRecord::makeTemplateArgStorage(std::move(owner_template_arguments));

	size_t member_index = 0;
	for (std::string_view component : splitDependentMemberPathComponents(member_path)) {
		if (!component.empty()) {
			if (size_t template_marker = component.find('<');
				template_marker != std::string_view::npos) {
				component = component.substr(0, template_marker);
			}
			TypeInfo::DependentQualifiedNameRecord::Member member;
			member.name = StringTable::getOrInternStringHandle(component);
			if (member_index < segment_infos.size()) {
				const DependentMemberSegmentInfo& seg = segment_infos[member_index];
				if (seg.template_args.has_value()) {
					member.template_arguments = TypeInfo::DependentQualifiedNameRecord::makeTemplateArgStorage(*seg.template_args);
					member.has_template_arguments = true;
				}
				member.has_template_keyword = seg.has_template_keyword;
			}
			record.member_chain.push_back(std::move(member));
			++member_index;
		}
	}

	return record;
}

const StructDeclarationNode* patternDeclaration(
	const StructDeclarationNode* declaration) {
	if (declaration == nullptr) {
		return nullptr;
	}
	return declaration->injected_class_pattern_declaration() != nullptr
		? declaration->injected_class_pattern_declaration()
		: declaration;
}

const StructDeclarationNode* declarationForTypeInfo(const TypeInfo* type_info) {
	if (type_info == nullptr || type_info->getStructInfo() == nullptr) {
		return nullptr;
	}
	return type_info->getStructInfo()->declaration_node;
}

const StructDeclarationNode* classTemplateDeclarationForExactName(
	StringHandle template_name) {
	TemplateNameLookupRequest request;
	request.name = template_name;
	request.lookup_kind =
		template_name.view().find("::") != std::string_view::npos
			? TemplateNameLookupKind::Qualified
			: TemplateNameLookupKind::Ordinary;
	request.timing = TemplateNameLookupTiming::PointOfDefinition;
	TemplateNameLookupResult lookup =
		gTemplateRegistry.lookupTemplateName(request);
	std::optional<ASTNode> declaration =
		lookup.firstDeclarationOfKind(
			TemplateDeclarationKind::ClassTemplate);
	if (!declaration.has_value() ||
		!declaration->is<TemplateClassDeclarationNode>()) {
		return nullptr;
	}
	return &declaration->as<TemplateClassDeclarationNode>().class_decl_node();
}

}

// Helper function to get TypeCategory and size for built-in type keywords
// Used by both parse_type_specifier and functional-style cast parsing
std::optional<std::pair<TypeCategory, unsigned char>> Parser::get_builtin_type_info(std::string_view type_name) {
	// Most types have fixed sizes, but 'long' size depends on target data model
	static const std::unordered_map<std::string_view, std::pair<TypeCategory, unsigned char>> builtin_types = {
		{"void", {TypeCategory::Void, 0}},
		{"bool", {TypeCategory::Bool, 8}},
		{"char", {TypeCategory::Char, 8}},
		// Note: "wchar_t" is handled specially below due to target-dependent size (16 on Windows, 32 on Linux)
		{"char8_t", {TypeCategory::Char8, 8}}, // C++20 UTF-8 character type
		{"char16_t", {TypeCategory::Char16, 16}}, // C++11 UTF-16 character type
		{"char32_t", {TypeCategory::Char32, 32}}, // C++11 UTF-32 character type
		{"short", {TypeCategory::Short, 16}},
		{"int", {TypeCategory::Int, 32}},
		// Note: "long" is handled specially below due to target-dependent size
		{"float", {TypeCategory::Float, 32}},
		{"double", {TypeCategory::Double, 64}},
		{"__int8", {TypeCategory::Char, 8}},
		{"__int16", {TypeCategory::Short, 16}},
		{"__int32", {TypeCategory::Int, 32}},
		{"__int64", {TypeCategory::LongLong, 64}},
		{"signed", {TypeCategory::Int, 32}}, // signed without type defaults to int
		{"unsigned", {TypeCategory::UnsignedInt, 32}}, // unsigned without type defaults to unsigned int
	};

	// Handle "long" specially since its size depends on target data model
	// Windows (LLP64): long = 32 bits, Linux/Unix (LP64): long = 64 bits
	if (type_name == "long") {
		return std::make_pair(TypeCategory::Long, static_cast<unsigned char>(get_type_size_bits(TypeCategory::Long)));
	}

	// Handle "wchar_t" specially since its size depends on target
	// Windows (LLP64): wchar_t = 16 bits unsigned, Linux (LP64): wchar_t = 32 bits signed
	if (type_name == "wchar_t") {
		return std::make_pair(TypeCategory::WChar, static_cast<unsigned char>(get_wchar_size_bits()));
	}

	auto it = builtin_types.find(type_name);
	if (it != builtin_types.end()) {
		return it->second;
	}
	return std::nullopt;
}

// Helper function to parse built-in functional-style construction syntax:
// Type(expression), Type(), Type{expression}, or Type{}.
// This consolidates the logic for built-in type construction from both keyword
// and identifier contexts.
ParseResult Parser::parse_functional_cast(std::string_view type_name, const Token& type_token) {
	// Expect '(' or '{' after type name
	if (current_token_.kind().is_eof() ||
		(current_token_.value() != "(" && current_token_.value() != "{")) {
		return ParseResult::error("Expected '(' or '{' for builtin type construction", type_token);
	}

	Token init_token = current_token_;
	bool is_brace_init = (current_token_.value() == "{");
	std::string_view closing_delimiter = is_brace_init ? "}"sv : ")"sv;
	const auto opening_delimiter = save_token_position();

	advance(); // consume '(' or '{'

	// Get type information first (needed for both empty and non-empty cases)
	TypeQualifier qualifier = TypeQualifier::None;
	SizeInBits type_size{32};
	TypeIndex cast_type_index = nativeTypeIndex(TypeCategory::Int);
	CVQualifier cast_cv = CVQualifier::None;
	ReferenceQualifier cast_ref = ReferenceQualifier::None;
	std::optional<FunctionSignature> cast_function_signature;
	std::vector<size_t> cast_array_dimensions;
	int cast_pointer_depth = 0;
	ResolvedAliasTypeInfo cast_alias_info;

	auto builtin_type_info = get_builtin_type_info(type_name);
	if (builtin_type_info.has_value()) {
		type_size = SizeInBits{static_cast<int>(builtin_type_info->second)};
		cast_type_index = nativeTypeIndex(builtin_type_info->first);
		// Handle special case for unsigned qualifier
		if (type_name == "unsigned") {
			qualifier = TypeQualifier::Unsigned;
		}
	} else {
		// User-defined type - look it up
		StringHandle type_handle = StringTable::getOrInternStringHandle(type_name);
		const TypeInfo* type_info = lookupTypeInCurrentContext(type_handle);
		if (!type_info) {
			auto type_it = getTypesByNameMap().find(type_handle);
			if (type_it != getTypesByNameMap().end()) {
				type_info = type_it->second;
			}
		}
		if (type_info) {
			cast_alias_info = resolveAliasTypeInfo(type_info->registeredTypeIndex().withCategory(type_info->typeEnum()));
			cast_type_index = cast_alias_info.type_index.is_valid()
								  ? cast_alias_info.type_index.withCategory(cast_alias_info.typeEnum())
								  : type_info->registeredTypeIndex().withCategory(cast_alias_info.typeEnum());
			cast_cv = cast_alias_info.cv_qualifier;
			cast_ref = cast_alias_info.reference_qualifier;
			cast_function_signature = cast_alias_info.function_signature;
			cast_array_dimensions = cast_alias_info.array_dimensions;
			cast_pointer_depth = static_cast<int>(cast_alias_info.pointer_depth);
			if (const StructTypeInfo* struct_info = tryGetStructTypeInfo(cast_type_index)) {
				type_size = struct_info->sizeInBits();
			} else if (cast_alias_info.terminal_type_info) {
				type_size = cast_alias_info.terminal_type_info->sizeInBits();
			} else {
				type_size = type_info->sizeInBits();
			}
		}
	}

	const auto make_type_node = [&]() -> ASTNode {
		TypeSpecifierNode type_spec(cast_type_index, qualifier, type_size, type_token, cast_cv);
		if (cast_pointer_depth > 0) {
			type_spec.add_pointer_levels(cast_pointer_depth);
		}
		if (cast_ref != ReferenceQualifier::None) {
			type_spec.set_reference_qualifier(cast_ref);
		}
		if (cast_function_signature.has_value()) {
			type_spec.set_function_signature(*cast_function_signature);
		}
		if (!cast_array_dimensions.empty()) {
			type_spec.set_array_dimensions(cast_array_dimensions);
		}
		// A functional cast names the type through its alias, so project the
		// alias-chain member-pointer owner onto the use-site specifier. Canonical
		// member-pointer identity is keyed by this publication, not by spelling.
		if (cast_alias_info.has_member_class_owner()) {
			applyResolvedAliasMemberOwner(type_spec, cast_alias_info);
		}
		if (const int composed_size_bits = getTypeSpecSizeBits(type_spec);
			composed_size_bits > 0) {
			type_spec.set_size_in_bits(composed_size_bits);
		}
		return emplace_node<TypeSpecifierNode>(type_spec);
	};

	auto make_constructor_call = [&](ChunkedVector<ASTNode>&& args, const Token& called_from_token) -> ParseResult {
		auto type_node = make_type_node();
		auto result = emplace_node<ExpressionNode>(
			ConstructorCallNode(type_node, std::move(args), called_from_token));
		return ParseResult::success(result);
	};

	// C++20 [expr.type.conv]: a braced functional conversion of an array type
	// list-initializes that array. The scalar path below accepts one expression
	// and rejects every remaining initializer.
	if (is_brace_init && !cast_array_dimensions.empty()) {
		restore_token_position(opening_delimiter);
		ASTNode type_node = make_type_node();
		const TypeSpecifierNode& array_type = type_node.as<TypeSpecifierNode>();
		ParseResult init_result = parse_brace_initializer(array_type);
		if (init_result.is_error()) {
			return init_result;
		}
		if (!init_result.node().has_value() || !init_result.node()->is<InitializerListNode>()) {
			return ParseResult::error("Expected array initializer list", init_token);
		}
		ASTNode construction = emplace_node<ExpressionNode>(ConstructorCallNode(array_type, *init_result.node(), init_token));
		return ParseResult::success(construction);
	}

	// Check for empty constructor syntax: Type() / Type{} value-initializes to zero.
	if (current_token_.value() == closing_delimiter) {
		advance(); // consume ')' or '}'

		ChunkedVector<ASTNode> args;
		return make_constructor_call(std::move(args), is_brace_init ? init_token : type_token);
	}

	// Parse the expression inside the parentheses
	ParseResult expr_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Normal);
	if (expr_result.is_error()) {
		return expr_result;
	}

	// Check for pack expansion (...) after the expression
	// This handles patterns like: int(__args...) in decltype contexts
	std::optional<ASTNode> final_expr = expr_result.node();
	if (peek() == "..."_tok) {
		Token ellipsis_token = peek_info();
		advance(); // consume '...'

		// Wrap the expression in a PackExpansionExprNode
		if (final_expr.has_value()) {
			final_expr = emplace_node<ExpressionNode>(
				PackExpansionExprNode(*final_expr, ellipsis_token));
		}
	}

	if (is_brace_init) {
		if (!consume("}"_tok)) {
			return ParseResult::error("Expected '}' after builtin brace construction", current_token_);
		}
	} else {
		if (!consume(")"_tok)) {
			return ParseResult::error("Expected ')' after functional cast expression", current_token_);
		}
	}

	if (is_brace_init) {
		ChunkedVector<ASTNode> args;
		args.push_back(*final_expr);
		return make_constructor_call(std::move(args), init_token);
	}

	auto type_node = make_type_node();

	// Create a static cast node (functional cast behaves like static_cast)
	auto result = emplace_node<ExpressionNode>(StaticCastNode(type_node, *final_expr, type_token, StaticCastNode::Form::FunctionalCast));

	return ParseResult::success(result);
}

// Helper function to parse cv-qualifiers (const and/or volatile) from the token stream
// Consolidates the repeated pattern of parsing const/volatile keywords throughout Parser.cpp
// Returns combined CVQualifier flags: None, Const, Volatile, or ConstVolatile
CVQualifier Parser::parse_cv_qualifiers() {
	CVQualifier cv = CVQualifier::None;

	while (true) {
		if (peek() == "const"_tok) {
			cv = static_cast<CVQualifier>(
				static_cast<uint8_t>(cv) | static_cast<uint8_t>(CVQualifier::Const));
			advance();
		} else if (peek() == "volatile"_tok) {
			cv = static_cast<CVQualifier>(
				static_cast<uint8_t>(cv) | static_cast<uint8_t>(CVQualifier::Volatile));
			advance();
		} else {
			break;
		}
	}

	return cv;
}

// Helper function to parse reference qualifiers (& or &&) from the token stream
// Consolidates the repeated pattern of parsing reference operators throughout Parser.cpp
// Returns ReferenceQualifier: None, LValueReference, or RValueReference
ReferenceQualifier Parser::parse_reference_qualifier() {
	if (peek() == "&&"_tok) {
		advance();
		return ReferenceQualifier::RValueReference;
	} else if (peek() == "&"_tok) {
		advance();
		return ReferenceQualifier::LValueReference;
	}
	return ReferenceQualifier::None;
}

bool Parser::canLeaveClassTemplateTypeIncomplete() {
	size_t lookahead = 0;
	TokenKind next = peek(lookahead);
	while (next == "const"_tok || next == "volatile"_tok) {
		next = peek(++lookahead);
	}
	return next != "::"_tok && (parsing_alias_type_id_ || next == "*"_tok || next == "&"_tok || next == "&&"_tok);
}

bool Parser::isDeclarationOnlyClassTemplateUse() {
	if (parsing_extern_declaration_ || parsing_parameter_declaration_type_id_) {
		return true;
	}
	size_t lookahead = 0;
	TokenKind next = peek(lookahead);
	while (next == "const"_tok || next == "volatile"_tok) {
		next = peek(++lookahead);
	}
	if (!next.is_identifier() || peek(lookahead + 1) != "("_tok) {
		return false;
	}
	// A function declaration names its return type without completing it.
	// Only a definition or another use that follows the declarator requires
	// the class body, so look past an identifier declarator for ';' or '='.
	size_t cursor = lookahead + 1;
	size_t paren_depth = 0;
	for (size_t steps = 0; steps < MAX_PARSING_DEPTH; ++steps) {
		const TokenKind token = peek(cursor);
		if (token.is_eof()) {
			return false;
		}
		if (token == "("_tok) {
			++paren_depth;
		} else if (token == ")"_tok) {
			if (--paren_depth == 0) {
				const TokenKind after_declarator = peek(cursor + 1);
				return after_declarator == ";"_tok || after_declarator == "="_tok;
			}
		}
		++cursor;
	}
	return false;
}

void Parser::diagnoseAmbiguousCallablePartialIfCompleteTypeRequired(const ResolvedAliasTypeInfo& alias) {
	const TypeInfo* type = alias.terminal_type_info;
	if (type == nullptr || !type->isTemplateInstantiation() || !type->needsClassTemplateLayoutCompletion() || alias.runtimePointerDepth() != 0 ||
		alias.reference_qualifier != ReferenceQualifier::None || canLeaveClassTemplateTypeIncomplete()) {
		return;
	}
	const auto& arguments = type->templateArgs();
	if (arguments.size() != 1 || !arguments.front().function_signature().has_value()) {
		return;
	}
	const std::string_view name = buildQualifiedNameFromHandle(type->sourceNamespace(), StringTable::getStringView(type->baseTemplateName()));
	const TemplateTypeArg argument = toTemplateTypeArg(arguments.front());
	if (gTemplateRegistry.hasAmbiguousCallablePartialSpecialization(name, std::span(&argument, 1), *this)) {
		throwAmbiguousClassTemplatePartialSpecialization(*this, name);
	}
}

ParseResult Parser::parse_type_specifier() {
#if WITH_PARSER_RUNTIME_STATS
	FLASHCPP_PARSER_RUNTIME_PHASE(TypeSpecifier);
#endif
	// Add parsing depth check to prevent infinite loops
	if (++parsing_depth_ > MAX_PARSING_DEPTH) {
		--parsing_depth_;
		FLASH_LOG(Parser, Error, "Maximum parsing depth (", MAX_PARSING_DEPTH, ") exceeded in parse_type_specifier()");
		FLASH_LOG(Parser, Error, "Current token: ", current_token_.value());
		return ParseResult::error("Maximum parsing depth exceeded - possible infinite loop", current_token_);
	}

	// RAII guard to decrement depth on all exit paths
	struct DepthGuard {
		size_t& depth;
		~DepthGuard() { --depth; }
	} depth_guard{parsing_depth_};
	FlashCpp::ScopedStateCopy published_template_lookup_guard(published_template_lookup_override_);

	FLASH_LOG(Parser, Debug, "parse_type_specifier: Starting, current token: ", std::string(peek_info().value()));

	// Check for decltype or __typeof__/__typeof FIRST, before any other checks
	// __typeof__ and __typeof are GCC extensions that work like decltype
	// Note: decltype is a keyword (_tok), but __typeof__/__typeof are identifiers (string compare)
	if (peek() == "decltype"_tok ||
		(!peek().is_eof() && (peek_info().value() == "__typeof__" || peek_info().value() == "__typeof"))) {
		return parse_decltype_specifier();
	}

	// Skip C++11 attributes that might appear before the type
	// e.g., [[nodiscard]] int foo();
	skip_cpp_attributes();

	// Skip leading declaration specifiers that appear before the type.
	// e.g., constexpr int foo(), inline int bar(), static int baz(), mutable char c;
	// parse_type_specifier() only returns the type node — it does NOT store these specifiers.
	// Callers are responsible for parsing and storing them before calling parse_type_specifier():
	// - parse_variable_declaration() stores StorageClass (static, extern, mutable) via DeclarationSpecifiers
	// - parse_declaration_or_function_definition() stores constexpr/inline/extern via StorageSpecifiers
	// - Struct member parsing stores MemberLeadingSpecifiers (constexpr, virtual, explicit, inline)
	//   and handles static/friend after parse_member_leading_specifiers()
	// This loop is a safety net for contexts (e.g., template specialization, out-of-line definitions,
	// std library headers) where specifiers may appear but are not semantically relevant.
	while (!peek().is_eof()) {
		auto k = peek();
		if (k == "constexpr"_tok || k == "consteval"_tok || k == "constinit"_tok ||
			k == "inline"_tok || k == "static"_tok || k == "extern"_tok ||
			k == "virtual"_tok || k == "explicit"_tok || k == "friend"_tok ||
			k == "mutable"_tok) {
			FLASH_LOG(Parser, Debug, "parse_type_specifier: skipping declaration specifier '", peek_info().value(), "' — caller should have consumed this");
			advance(); // skip the specifier (caller already stored it if needed)
			// C++20 explicit(condition) - skip the condition expression
			if (k == "explicit"_tok && peek() == "("_tok) {
				skip_balanced_parens();
			}
			skip_cpp_attributes(); // there might be attributes after the specifier
		} else if (k == "noexcept"_tok) {
			skip_noexcept_specifier();
		} else {
			break;
		}
	}

	// Check for decltype or __typeof__/__typeof after function specifiers (e.g., static decltype(...))
	// This check MUST come after skipping function specifiers to handle patterns like:
	// "static decltype(_S_test_2<_Tp, _Up>(0))" which appear in standard library headers
	// __typeof__ and __typeof are GCC extensions that work like decltype
	if (peek() == "decltype"_tok ||
		(!peek().is_eof() && (peek_info().value() == "__typeof__" || peek_info().value() == "__typeof"))) {
		return parse_decltype_specifier();
	}

	auto applyLeadingCvToParsedType = [](ParseResult result, CVQualifier leading_cv) -> ParseResult {
		if (!result.is_error() && result.node().has_value() && leading_cv != CVQualifier::None) {
			result.node()->as<TypeSpecifierNode>().add_cv_qualifier(leading_cv);
		}
		return result;
	};

	auto parseUnderlyingTypeSpecifier = [&]() -> ParseResult {
		Token underlying_token = peek_info();
		advance(); // consume '__underlying_type'

		// Expect '('
		if (peek() != "("_tok) {
			return ParseResult::error("Expected '(' after __underlying_type", underlying_token);
		}
		advance(); // consume '('

		// Parse the type argument
		ParseResult type_result = parse_type_specifier();
		if (type_result.is_error()) {
			return type_result;
		}

		// Expect ')'
		if (peek() != ")"_tok) {
			return ParseResult::error("Expected ')' after type in __underlying_type", current_token_);
		}
		advance(); // consume ')'

		// Get the argument type
		const TypeSpecifierNode& arg_type = type_result.node()->as<TypeSpecifierNode>();

		auto makeDependentUnderlyingType = [&](const TypeSpecifierNode& operand_type_spec) {
			std::string_view arg_name = operand_type_spec.token().value();
			if (arg_name.empty()) {
				if (const TypeInfo* arg_type_info = tryGetTypeInfo(operand_type_spec.type_index())) {
					arg_name = StringTable::getStringView(arg_type_info->name());
				}
			}
			StringHandle encoded_handle = makeEncodedUnderlyingTypeIntrinsicName(arg_name);
			Token encoded_token(
				Token::Type::Identifier,
				StringTable::getStringView(encoded_handle),
				underlying_token.line(),
				underlying_token.column(),
				underlying_token.file_index());
			return emplace_node<TypeSpecifierNode>(
				TypeCategory::UserDefined, TypeQualifier::None, 0, encoded_token, CVQualifier::None);
		};

		// If the argument is a template parameter or dependent type, create a dependent type placeholder
		if ((arg_type.category() == TypeCategory::UserDefined || arg_type.category() == TypeCategory::TypeAlias || arg_type.category() == TypeCategory::Template) && !arg_type.type_index().is_valid()) {
			// Dependent type - return a placeholder that will be resolved during template instantiation
			FLASH_LOG(Templates, Trace, "parse_type_specifier: __underlying_type of dependent type, returning dependent placeholder");
			return ParseResult::success(makeDependentUnderlyingType(arg_type));
		}

		// Check if the argument is marked as a template parameter in current context
		if (isTemplateParameterTrackingActive()) {
			// Check if arg_type refers to a template parameter
			std::string_view arg_type_name = arg_type.token().value();
			for (const auto& param_name : currentTemplateParamNames()) {
				if (arg_type_name == param_name) {
					FLASH_LOG(Templates, Trace, "parse_type_specifier: __underlying_type of template parameter '", arg_type_name, "', returning dependent placeholder");
					return ParseResult::success(makeDependentUnderlyingType(arg_type));
				}
			}
		}

		// For concrete enum types, resolve to the underlying type
		if (arg_type.category() == TypeCategory::Enum) {
			// Look up the enum type to get its underlying type
			const TypeInfo& enum_type_info = getTypeInfo(arg_type.type_index());
			if (enum_type_info.enum_info_) {
				const EnumTypeInfo* enum_info = enum_type_info.getEnumInfo();
				TypeCategory underlying = enum_info->underlying_type;
				int underlying_size = enum_info->sizeInBits().value;
				FLASH_LOG(Parser, Debug, "parse_type_specifier: __underlying_type resolved to ", static_cast<int>(underlying));
				return ParseResult::success(emplace_node<TypeSpecifierNode>(
					underlying, TypeQualifier::None, underlying_size, underlying_token, CVQualifier::None));
			}
		}

		// If we have a type index, try to look up if it's an enum
		const TypeInfo& type_info = getTypeInfo(arg_type.type_index());
		if (type_info.enum_info_) {
			const EnumTypeInfo* enum_info = type_info.getEnumInfo();
			TypeCategory underlying = enum_info->underlying_type;
			int underlying_size = enum_info->sizeInBits().value;
			FLASH_LOG(Parser, Debug, "parse_type_specifier: __underlying_type resolved to ", static_cast<int>(underlying));
			return ParseResult::success(emplace_node<TypeSpecifierNode>(
				underlying, TypeQualifier::None, underlying_size, underlying_token, CVQualifier::None));
		}

		if (type_info.is_incomplete_instantiation_ || type_info.isDependentMemberType()) {
			FLASH_LOG(Templates, Trace, "parse_type_specifier: __underlying_type of incomplete dependent type, returning dependent placeholder");
			return ParseResult::success(makeDependentUnderlyingType(arg_type));
		}

		const std::string message = "__underlying_type requires an enumeration type";
		context_.diagnostics().report(
			DiagnosticId::UnderlyingTypeRequiresEnum,
			DiagnosticSeverity::Error,
			lexer_.getSourceLocation(underlying_token),
			message,
			{});
		return ParseResult::error(message, underlying_token);
	};

	// Check for __underlying_type(T) which returns the underlying type of an enum
	// This is a type-returning intrinsic used in <type_traits>:
	//   using type = __underlying_type(_Tp);
	// Note: __underlying_type is an identifier, not a keyword — string compare is required
	if (!peek().is_eof() && peek_info().type() == Token::Type::Identifier &&
		peek_info().value() == "__underlying_type") {
		return parseUnderlyingTypeSpecifier();
	}

	// Check for typename keyword (used in template-dependent contexts)
	// e.g., typename Container<T>::value_type
	// e.g., constexpr typename my_or<...>::type func()
	// This check MUST come after skipping function specifiers to handle patterns like:
	// "constexpr typename" which appear in standard library headers
	bool saw_typename_keyword = false;
	if (peek() == "typename"_tok) {
		advance(); // consume 'typename'
		saw_typename_keyword = true;
		// Continue parsing the actual type after typename
	}

	if (peek().is_eof() ||
		(!peek().is_keyword() && !peek().is_identifier() && peek() != "::"_tok)) {
		return ParseResult::error("Expected type specifier",
								  peek().is_eof() ? Token() : peek_info());
	}

	size_t long_count = 0;
	TypeQualifier qualifier = TypeQualifier::None;
	CVQualifier cv_qualifier = CVQualifier::None;

	// Parse CV-qualifiers and type qualifiers in any order
	// e.g., "const int", "int const", "const unsigned int", "unsigned const int"
	bool parsing_qualifiers = true;
	while (parsing_qualifiers && !peek().is_eof()) {
		auto k = peek();
		if (k == "const"_tok) {
			cv_qualifier = static_cast<CVQualifier>(
				static_cast<uint8_t>(cv_qualifier) | static_cast<uint8_t>(CVQualifier::Const));
			advance();
		} else if (k == "volatile"_tok) {
			cv_qualifier = static_cast<CVQualifier>(
				static_cast<uint8_t>(cv_qualifier) | static_cast<uint8_t>(CVQualifier::Volatile));
			advance();
		} else if (k == "long"_tok) {
			long_count++;
			advance();
		} else if (k == "signed"_tok) {
			qualifier = TypeQualifier::Signed;
			advance();
		} else if (k == "unsigned"_tok) {
			qualifier = TypeQualifier::Unsigned;
			advance();
		}
		// C99/C11 complex type specifiers - consume and ignore for now
		// _Complex float, _Complex double, __complex__ double, etc.
		// FlashCpp doesn't yet support complex arithmetic, so we treat it as the base type
		// Note: _Complex/_Imaginary/__complex__ are identifiers, not keywords — string compare required
		else if (k.is_identifier()) {
			std::string_view ident = peek_info().value();
			if (ident == "_Complex" || ident == "__complex__" || ident == "_Imaginary") {
				advance();
			} else {
				parsing_qualifiers = false;
			}
		}
		// Microsoft-specific type modifiers - consume and ignore
		// __ptr32/__ptr64: Pointer size modifiers (32-bit vs 64-bit) - not needed for x64-only target
		// __sptr/__uptr: Signed/unsigned pointer extension - only relevant for 32/64-bit mixing
		// __w64: Deprecated 64-bit portability warning marker
		// __unaligned: Alignment hint - doesn't affect type parsing
		else if (k == "__ptr32"_tok || k == "__ptr64"_tok ||
				 k == "__w64"_tok || k == "__unaligned"_tok ||
				 k == "__uptr"_tok || k == "__sptr"_tok) {
			advance();
		} else {
			parsing_qualifiers = false;
		}
	}

	// Leading cv-qualifiers also apply to intrinsic type specifiers such as
	// `const decltype(expr)` and `const __underlying_type(E)`. A `long`, `signed`
	// or `unsigned` already fixes the type, so a following decltype-specifier is
	// the nested-name-specifier owner of a member-pointer ptr-operator
	// (`long decltype(c)::*`), not another type specifier.
	const bool has_non_cv_type_specifier = long_count > 0 || qualifier != TypeQualifier::None;
	if (!has_non_cv_type_specifier && (peek() == "decltype"_tok || (!peek().is_eof() && (peek_info().value() == "__typeof__" || peek_info().value() == "__typeof"
		)))) {
		return applyLeadingCvToParsedType(parse_decltype_specifier(), cv_qualifier);
	}
	if (!peek().is_eof() && peek_info().type() == Token::Type::Identifier &&
		peek_info().value() == "__underlying_type") {
		return applyLeadingCvToParsedType(parseUnderlyingTypeSpecifier(), cv_qualifier);
	}

	// Check for typename keyword AFTER cv-qualifiers
	// This handles patterns like: constexpr const typename tuple_element<...>::type
	// where "const" comes before "typename"
	if (peek() == "typename"_tok) {
		advance(); // consume 'typename'
		saw_typename_keyword = true;
		// Continue parsing the actual type after typename
	}

	auto diagnoseMissingTypenameForDependentOwner =
		[&](TypeInfo::DependentQualifiedNameRecord::OwnerKind owner_kind,
			const Token& diagnostic_token,
			bool allow_member_template_type_id) -> std::optional<ParseResult> {
		const bool in_template_dependent_context =
			isTemplateParameterTrackingActive() || parsing_template_depth_ > 0;
		if (!in_template_dependent_context) {
			return std::nullopt;
		}
		if (saw_typename_keyword ||
			parsing_alias_type_id_ ||
			parsing_parameter_declaration_type_id_ ||
			parsing_implicit_typename_context_ ||
			allow_member_template_type_id ||
			!dependentQualifiedOwnerNeedsTypename(owner_kind)) {
			return std::nullopt;
		}
		StringBuilder message_builder;
		message_builder
			.append("Missing 'typename' before dependent qualified type name (")
			.append(dependentQualifiedOwnerKindName(owner_kind))
			.append(")");
		return ParseResult::error(std::string(message_builder.commit()), diagnostic_token);
	};

	// Static type map for most types. "long" and "wchar_t" are handled specially below.
	static const std::unordered_map<std::string_view, std::tuple<TypeCategory, size_t>>
		type_map = {
			{"void", {TypeCategory::Void, 0}},
			{"bool", {TypeCategory::Bool, 8}},
			{"char", {TypeCategory::Char, 8}},
			// Note: "wchar_t" is handled specially due to target-dependent size (16 on Windows, 32 on Linux)
			{"char8_t", {TypeCategory::Char8, 8}}, // C++20 UTF-8 character type
			{"char16_t", {TypeCategory::Char16, 16}}, // C++11 UTF-16 character type
			{"char32_t", {TypeCategory::Char32, 32}}, // C++11 UTF-32 character type
			{"short", {TypeCategory::Short, 16}},
			{"int", {TypeCategory::Int, 32}},
			// Note: "long" is handled specially due to target-dependent size
			{"float", {TypeCategory::Float, 32}},
			{"double", {TypeCategory::Double, 64}},
			{"auto", {TypeCategory::Auto, 0}},
			// Microsoft-specific type keywords
			{"__int8", {TypeCategory::Char, 8}},
			{"__int16", {TypeCategory::Short, 16}},
			{"__int32", {TypeCategory::Int, 32}},
			{"__int64", {TypeCategory::LongLong, 64}},
		};

	TypeCategory type_cat = TypeCategory::UserDefined;
	int type_size = 0;

	// Check if we have a type keyword, or if we only have qualifiers (e.g., "long", "unsigned")
	bool has_explicit_type = false;
	if (!peek().is_eof()) {
		auto k = peek();
		// Handle "long" specially due to target-dependent size
		if (k == "long"_tok) {
			type_cat = TypeCategory::Long;
			type_size = get_type_size_bits(TypeCategory::Long);
			has_explicit_type = true;
			// Handle "wchar_t" specially due to target-dependent size (16 on Windows, 32 on Linux)
		} else if (k == "wchar_t"_tok) {
			type_cat = TypeCategory::WChar;
			type_size = get_wchar_size_bits();
			has_explicit_type = true;
		} else {
			// For type_map lookup we still need the spelling string
			const auto& it = type_map.find(peek_info().value());
			if (it != type_map.end()) {
				type_cat = std::get<0>(it->second);
				type_size = static_cast<unsigned char>(std::get<1>(it->second));
				has_explicit_type = true;
			}
		}
	}

	// If we have an explicit type keyword, process it
	if (has_explicit_type) {

		// Apply signed/unsigned qualifier to integer types
		if (qualifier == TypeQualifier::Unsigned) {
			switch (type_cat) {
			case TypeCategory::Char:
				type_cat = TypeCategory::UnsignedChar;
				type_size = 8;
				break;
			case TypeCategory::Short:
				type_cat = TypeCategory::UnsignedShort;
				type_size = 16;
				break;
			case TypeCategory::Int:
				type_cat = TypeCategory::UnsignedInt;
				type_size = 32;
				break;
			case TypeCategory::Long:
				type_cat = TypeCategory::UnsignedLong;
				type_size = get_type_size_bits(TypeCategory::UnsignedLong);
				break;
			default:
				break;
			}
		} else if (qualifier == TypeQualifier::Signed) {
			// Explicitly signed types keep their current type but ensure correct size
			switch (type_cat) {
			case TypeCategory::Char:
				type_size = 8;
				break;
			case TypeCategory::Short:
				type_size = 16;
				break;
			case TypeCategory::Int:
				type_size = 32;
				break;
			case TypeCategory::Long:
				type_size = get_type_size_bits(TypeCategory::Long);
				break;
			default:
				break;
			}
		}

		if (long_count == 1) {
			if (type_cat == TypeCategory::Double) {
				type_cat = TypeCategory::LongDouble;
				type_size = get_type_size_bits(TypeCategory::Double);
			} else if (type_cat == TypeCategory::Int) {
				// "long int" -> long
				type_cat = TypeCategory::Long;
				type_size = get_type_size_bits(TypeCategory::Long);
			} else if (type_cat == TypeCategory::UnsignedInt) {
				// "long unsigned int" or "unsigned long int" -> unsigned long
				type_cat = TypeCategory::UnsignedLong;
				type_size = get_type_size_bits(TypeCategory::UnsignedLong);
			} else if (type_cat == TypeCategory::Long) {
				// "long long" -> long long
				type_cat = TypeCategory::LongLong;
				type_size = 64;
			} else if (type_cat == TypeCategory::UnsignedLong) {
				// "long long unsigned" or "unsigned long long" -> unsigned long long
				type_cat = TypeCategory::UnsignedLongLong;
				type_size = 64;
			}
		} else if (long_count == 2) {
			if (type_cat == TypeCategory::Int) {
				// "long long int" -> long long
				type_cat = TypeCategory::LongLong;
				type_size = 64;
			} else if (type_cat == TypeCategory::UnsignedInt) {
				// "unsigned long long int" or "long long unsigned int" -> unsigned long long
				type_cat = TypeCategory::UnsignedLongLong;
				type_size = 64;
			}
		}

		Token type_keyword_token = peek_info();
		advance();

		// Handle optional 'int' keyword after 'short', 'long', 'signed', or 'unsigned'
		// e.g., "short int", "long int", "unsigned int"
		if (peek() == "int"_tok &&
			(type_cat == TypeCategory::Short || type_cat == TypeCategory::UnsignedShort ||
			 type_cat == TypeCategory::Long || type_cat == TypeCategory::UnsignedLong ||
			 type_cat == TypeCategory::LongLong || type_cat == TypeCategory::UnsignedLongLong)) {
			advance(); // consume optional 'int'
		}

		// Check for trailing CV-qualifiers (e.g., "int const", "float volatile")
		while (true) {
			if (peek() == "const"_tok) {
				cv_qualifier = static_cast<CVQualifier>(
					static_cast<uint8_t>(cv_qualifier) | static_cast<uint8_t>(CVQualifier::Const));
				advance();
			} else if (peek() == "volatile"_tok) {
				cv_qualifier = static_cast<CVQualifier>(
					static_cast<uint8_t>(cv_qualifier) | static_cast<uint8_t>(CVQualifier::Volatile));
				advance();
			} else {
				break;
			}
		}

		return ParseResult::success(emplace_node<TypeSpecifierNode>(
			type_cat, qualifier, type_size, type_keyword_token, cv_qualifier));
	} else if (qualifier != TypeQualifier::None || long_count > 0) {
		// Handle cases like "unsigned", "signed", "long" without explicit type (defaults to int)
		// But NOT "const" alone - that could be "const Widget" which needs to continue
		// Examples: "unsigned" -> unsigned int, "signed" -> signed int, "long" -> long int

		if (long_count == 1) {
			// "long" or "const long" -> long int
			type_cat = (qualifier == TypeQualifier::Unsigned) ? TypeCategory::UnsignedLong : TypeCategory::Long;
			type_size = get_type_size_bits(type_cat);
		} else if (long_count == 2) {
			// "long long" or "const long long" -> long long int
			type_cat = (qualifier == TypeQualifier::Unsigned) ? TypeCategory::UnsignedLongLong : TypeCategory::LongLong;
			type_size = 64;
		} else {
			// "unsigned", "signed" without type -> int
			type_cat = (qualifier == TypeQualifier::Unsigned) ? TypeCategory::UnsignedInt : TypeCategory::Int;
			type_size = 32;
		}

		return ParseResult::success(emplace_node<TypeSpecifierNode>(
			type_cat, qualifier, type_size, Token(), cv_qualifier));
	}
	// If we only have CV-qualifiers (const/volatile) without unsigned/signed/long,
	// continue parsing - could be "const Widget&", "const int*", etc.
	// The following checks handle struct/class keywords and identifiers
	// Note: We don't handle 'enum' keyword here for type specifiers because:
	// - "enum TypeName" is handled in the identifier section below
	// - "enum : type { }" and "enum TypeName { }" are declarations, not type specifiers
	//   and should be caught by higher-level parsing (e.g., in struct member loop)
	else if (peek() == "struct"_tok || peek() == "class"_tok || peek() == "union"_tok) {
		// Handle "struct TypeName", "class TypeName", "union TypeName", and qualified names like "class std::type_info"
		advance(); // consume 'struct', 'class', or 'union'

		// Skip __declspec(...) between class/struct keyword and name (MSVC extension)
		// Example: class __declspec(dllimport) _Lockit { ... }
		parse_declspec_attributes();

		// Get the type name
		if (!peek().is_identifier()) {
			return ParseResult::error("Expected type name after 'struct', 'class', or 'union'",
									  peek().is_eof() ? Token() : peek_info());
		}

		// Build qualified name using StringBuilder for efficiency
		StringBuilder type_name_builder;
		type_name_builder.append(peek_info().value());
		Token type_name_token = peek_info();
		advance();

		// Handle qualified names (e.g., std::type_info)
		while (peek() == "::"_tok) {
			advance(); // consume '::'
			// Handle ::template for dependent member templates
			// Example: typename _Tp::template rebind<_Up>
			if (peek() == "template"_tok) {
				advance(); // consume 'template'
			}

			if (!peek().is_identifier()) {
				type_name_builder.reset(); // Discard the builder
				return ParseResult::error("Expected identifier after '::'",
										  peek().is_eof() ? Token() : peek_info());
			}
			type_name_builder.append("::"sv);
			type_name_builder.append(peek_info().value());
			type_name_token = peek_info(); // Update token for error reporting
			advance(); // consume identifier
		}

		StringHandle type_name_handle = StringTable::getOrInternStringHandle(type_name_builder.commit());

		// Look up the struct type
		auto type_it = getTypesByNameMap().find(type_name_handle);
		if (type_it != getTypesByNameMap().end() && type_it->second->isStruct()) {
			const TypeInfo* struct_type_info = type_it->second;
			const StructTypeInfo* struct_info = struct_type_info->getStructInfo();

			// If this is a typedef to a struct (no struct_info but has type_index pointing to the actual struct),
			// follow the type_index to get the actual struct TypeInfo
			if (!struct_info) {
				const TypeInfo& actual_struct = getTypeInfo(struct_type_info->type_index_);
				if (actual_struct.isStruct() && actual_struct.getStructInfo()) {
					struct_type_info = &actual_struct;
					struct_info = actual_struct.getStructInfo();
				}
			}

			if (struct_info) {
				type_size = static_cast<int>(struct_info->sizeInBits().value); // Convert bytes to bits
			} else {
				// Struct is being defined but not yet finalized (e.g., in member function parameters)
				// Use a placeholder size of 0 - it will be updated when the struct is finalized
				type_size = 0;
			}
			auto type_spec = emplace_node<TypeSpecifierNode>(
				struct_type_info->type_index_.withCategory(TypeCategory::Struct),
				type_size,
				type_name_token,
				cv_qualifier,
				ReferenceQualifier::None);
			bindInjectedClassIdentity(
				type_spec.as<TypeSpecifierNode>(),
				*type_it->second);
			return ParseResult::success(type_spec);
		}

		// Forward declaration: struct not yet defined
		// Create a placeholder type entry for it
		// This allows pointers to undefined structs (e.g., struct Foo* ptr;)
		TypeInfo& forward_decl_type = add_struct_type(type_name_handle, gSymbolTable.get_current_namespace_handle());
		type_size = 0; // Unknown size until defined
		return ParseResult::success(emplace_node<TypeSpecifierNode>(
			forward_decl_type.type_index_.withCategory(TypeCategory::Struct), type_size, type_name_token, cv_qualifier, ReferenceQualifier::None));
	}
	// Handle __builtin_va_list and __gnuc_va_list as GCC builtin types
	// These are used in <cstdarg> and libstdc++ headers for variadic argument handling.
	// They are registered as user-defined types in initialize_native_types().
	// Note: __builtin_va_list/__gnuc_va_list are identifiers, not keywords — string compare required
	else if (peek().is_identifier() &&
			 (peek_info().value() == "__builtin_va_list" || peek_info().value() == "__gnuc_va_list")) {
		Token va_list_token = peek_info();
		advance();
		auto type_name_handle = va_list_token.handle();
		auto type_it = getTypesByNameMap().find(type_name_handle);
		if (type_it != getTypesByNameMap().end()) {
			return ParseResult::success(emplace_node<TypeSpecifierNode>(
				TypeCategory::UserDefined, TypeQualifier::None,
				static_cast<int>(type_it->second->sizeInBits().value),
				va_list_token, cv_qualifier));
		}
		// Fallback: treat as void*
		TypeSpecifierNode va_list_type(TypeCategory::Void, TypeQualifier::None, 0, va_list_token, cv_qualifier);
		va_list_type.add_pointer_level();
		return ParseResult::success(emplace_node<TypeSpecifierNode>(va_list_type));
	} else if (peek() == "::"_tok) {
		auto withGlobalQualification = [](ParseResult result) -> ParseResult {
			if (std::optional<ASTNode> node = result.node(); node.has_value() && node->is<TypeSpecifierNode>()) {
				node->as<TypeSpecifierNode>().set_global_qualified(true);
			}
			return result;
		};
		// Handle global-scope-qualified types like ::__gnu_debug::_Safe_iterator
		// The '::' prefix denotes a type from the global namespace
		advance(); // consume '::'

		if (!peek().is_identifier()) {
			return ParseResult::error("Expected identifier after '::'", peek().is_eof() ? Token() : peek_info());
		}

		// Build qualified name WITHOUT the leading :: prefix.
		// The :: is just a scope resolution indicator meaning "start from the global namespace"
		// and should not be part of the stored type name.
		StringBuilder type_name_builder;
		type_name_builder.append(peek_info().value());
		Token type_name_token = peek_info();
		advance();

		// Continue building qualified name (e.g., __gnu_debug::_Safe_iterator)
		while (peek() == "::"_tok) {
			advance(); // consume '::'
			if (peek() == "template"_tok) {
				advance(); // consume 'template'
			}
			if (!peek().is_identifier()) {
				type_name_builder.reset();
				return ParseResult::error("Expected identifier after '::'", peek().is_eof() ? Token() : peek_info());
			}
			type_name_builder.append("::"sv).append(peek_info().value());
			advance();
		}

		std::string_view type_name = type_name_builder.commit();

		// Update the token to carry the full qualified name (e.g., "__gnu_debug::_Safe_iterator")
		// so that downstream consumers like FriendDeclarationNode get the complete type name.
		type_name_token = Token(Token::Type::Identifier, type_name,
								type_name_token.line(), type_name_token.column(), type_name_token.file_index());

		// Resolve global-scope-qualified alias templates (e.g. ::enable_if_t<...>)
		// instead of discarding their template arguments and leaving an unsized
		// placeholder named after the alias template itself.
		if (peek() == "<"_tok) {
			std::optional<TemplateArgumentVector> template_args;
			if (auto alias_template_opt = findAliasTemplateBySpelling(type_name);
				alias_template_opt.has_value() && alias_template_opt->is<TemplateAliasNode>()) {
				std::vector<ASTNode> template_arg_syntax_nodes;
				template_args = parse_explicit_template_arguments(
					alias_template_opt->as<TemplateAliasNode>().template_parameters(),
					&template_arg_syntax_nodes);
				if (template_args.has_value()) {
					const AliasTemplateArity arity = aliasTemplateArity(
						alias_template_opt->as<TemplateAliasNode>().template_parameters());
					if (!arity.accepts(template_args->size())) {
						return errorf(DiagnosticId::AliasTemplateArityMismatch, type_name_token,
							"Alias template '{}' expects {} to {} arguments, got {}",
							type_name, arity.required, arity.fixed, template_args->size());
					}
					appendAliasTypeDefaults(
						requireFrontendContext().canonicalTypes(),
						alias_template_opt->as<TemplateAliasNode>(),
						*template_args);
					AliasTemplateMaterializationResult materialized_alias =
						materializeAliasTemplateInstantiation(type_name, *template_args);
					const TypeInfo* resolved_type_info = nullptr;
					const TemplateAliasNode& alias_node = alias_template_opt->as<TemplateAliasNode>();
					if (const TypeInfo* concrete_member_info =
							materializeInstantiatedMemberAliasTarget(
								alias_node.target_type_node(),
								alias_node.template_parameters(),
								*template_args);
						concrete_member_info != nullptr) {
						resolved_type_info = concrete_member_info;
					}
					if (resolved_type_info == nullptr && !materialized_alias.instantiated_name.empty()) {
						if (const TypeInfo* alias_target_info = tryGetTypeInfo(alias_node.target_type_node().type_index())) {
							std::string_view alias_target_name = StringTable::getStringView(alias_target_info->name());
							if (size_t member_sep = alias_target_name.rfind("::");
								member_sep != std::string_view::npos) {
								std::string_view member_name = alias_target_name.substr(member_sep + 2);
								StringHandle concrete_member_handle = StringTable::getOrInternStringHandle(
									StringBuilder()
										.append(materialized_alias.instantiated_name)
										.append("::")
										.append(member_name)
										.commit());
								resolved_type_info = findTypeByName(concrete_member_handle);
							}
						}
					}
					if (resolved_type_info == nullptr && alias_node.is_deferred()) {
						if (auto target_args = materializeDeferredAliasTemplateArgs(alias_node, *template_args, nullptr);
							target_args.has_value() && !alias_node.target_template_name().empty()) {
							std::string_view target_instantiated_name =
								get_instantiated_class_name(alias_node.target_template_name(), *target_args);
							if (!target_instantiated_name.empty()) {
								if (const TypeInfo* alias_target_info = tryGetTypeInfo(alias_node.target_type_node().type_index())) {
									std::string_view alias_target_name = StringTable::getStringView(alias_target_info->name());
									if (size_t member_sep = alias_target_name.rfind("::");
										member_sep != std::string_view::npos) {
										std::string_view member_name = alias_target_name.substr(member_sep + 2);
										StringHandle concrete_member_handle = StringTable::getOrInternStringHandle(
											StringBuilder()
												.append(target_instantiated_name)
												.append("::")
												.append(member_name)
												.commit());
										resolved_type_info = findTypeByName(concrete_member_handle);
									}
								}
							}
						}
					}
					if (resolved_type_info == nullptr && !template_args->empty()) {
						for (size_t arg_index = template_args->size(); arg_index > 0; --arg_index) {
							const TemplateTypeArg& candidate_arg = (*template_args)[arg_index - 1];
							if (candidate_arg.is_value || candidate_arg.is_template_template_arg) {
								continue;
							}
							TypeSpecifierNode resolved_type =
								makeTypeSpecifierFromTemplateTypeArg(candidate_arg, type_name_token);
							if (const int resolved_size_bits = getTypeSpecSizeBits(resolved_type); resolved_size_bits > 0) {
								resolved_type.set_size_in_bits(resolved_size_bits);
								return withGlobalQualification(ParseResult::success(emplace_node<TypeSpecifierNode>(resolved_type)));
							}
						}
					}
					std::string_view alias_instantiated_name =
						get_instantiated_class_name(type_name, *template_args);
					if (resolved_type_info == nullptr && !alias_instantiated_name.empty()) {
						if (const TypeInfo* alias_type_info = findTypeByName(
								StringTable::getOrInternStringHandle(alias_instantiated_name));
							alias_type_info != nullptr && alias_type_info->isTypeAlias()) {
							resolved_type_info = alias_type_info;
						}
					}
					if (resolved_type_info == nullptr) {
						resolved_type_info = materialized_alias.resolved_type_info;
					}
					if (resolved_type_info == nullptr && !materialized_alias.instantiated_name.empty()) {
						resolved_type_info = findTypeByName(
							StringTable::getOrInternStringHandle(materialized_alias.instantiated_name));
					}
					if (materialized_alias.resolved_type_specifier.has_value() &&
						(materialized_alias.resolved_type_specifier->has_ordered_declarator() ||
						 materialized_alias.resolved_type_specifier->has_member_class() ||
						 materialized_alias.resolved_type_specifier->has_function_signature())) {
						TypeSpecifierNode resolved_alias_type =
							*materialized_alias.resolved_type_specifier;
						resolved_alias_type.add_cv_qualifier(cv_qualifier);
						if (!typeSpecStillUsesDependentPlaceholder(resolved_alias_type) &&
							resolved_alias_type.type() != TypeCategory::Template) {
							if (const int resolved_size_bits =
									getTypeSpecSizeBits(resolved_alias_type);
								resolved_size_bits > 0) {
								resolved_alias_type.set_size_in_bits(resolved_size_bits);
							}
							return withGlobalQualification(ParseResult::success(
								emplace_node<TypeSpecifierNode>(resolved_alias_type)));
						}
					}
					if (resolved_type_info != nullptr) {
						TypeSpecifierNode outer_spec(
							resolved_type_info->registeredTypeIndex().withCategory(resolved_type_info->typeEnum()),
							resolved_type_info->sizeInBits(),
							type_name_token,
							cv_qualifier,
							ReferenceQualifier::None);
						TypeSpecifierNode resolved_type = resolveTypeInfoToTypeSpec(*resolved_type_info, outer_spec);
						if (const int resolved_size_bits = getTypeSpecSizeBits(resolved_type); resolved_size_bits > 0) {
							resolved_type.set_size_in_bits(resolved_size_bits);
						}
						return withGlobalQualification(ParseResult::success(emplace_node<TypeSpecifierNode>(resolved_type)));
					}
					if (!materialized_alias.instantiated_name.empty()) {
						if (auto builtin_type = get_builtin_type_info(materialized_alias.instantiated_name)) {
							return withGlobalQualification(ParseResult::success(emplace_node<TypeSpecifierNode>(
								builtin_type->first,
								TypeQualifier::None,
								builtin_type->second,
								type_name_token,
								cv_qualifier)));
						}
					}
				}
			} else {
				skip_template_arguments();
			}
		}

		// Trailing CV-qualifiers
		while (peek() == "const"_tok || peek() == "volatile"_tok) {
			if (peek() == "const"_tok) {
				cv_qualifier = static_cast<CVQualifier>(
					static_cast<uint8_t>(cv_qualifier) | static_cast<uint8_t>(CVQualifier::Const));
			} else {
				cv_qualifier = static_cast<CVQualifier>(
					static_cast<uint8_t>(cv_qualifier) | static_cast<uint8_t>(CVQualifier::Volatile));
			}
			advance();
		}

		// Look up the type by its unqualified name
		StringHandle type_name_handle = StringTable::getOrInternStringHandle(type_name);
		auto type_it = getTypesByNameMap().find(type_name_handle);
		if (type_it != getTypesByNameMap().end()) {
			const TypeInfo* type_info = type_it->second;
			TypeIndex user_type_index = type_info->type_index_;
			int type_size_bits = static_cast<int>(type_info->sizeInBits().value);

			// A globally spelled alias must keep the declarator shape of its alias
			// chain. Reading the resolved ordered components preserves the cv on each
			// pointer level instead of rebuilding a pointer from the chain's depth.
			if (type_info->isTypeAlias()) {
				const TypeIndex alias_fallback = type_info->registeredTypeIndex().withCategory(type_info->typeEnum());
				const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(alias_fallback);
				if (typeAliasPreservesSurfaceModifiers(resolved_alias)) {
					int alias_size_bits = static_cast<int>(type_info->sizeInBits().value);
					if (const int element_size_bits = resolvedAliasElementSizeBits(*type_info, resolved_alias); element_size_bits > 0) {
						alias_size_bits = element_size_bits;
					}
					TypeSpecifierNode alias_spec = makeTypeSpecifierFromResolvedAlias(resolved_alias, alias_fallback, alias_size_bits, type_name_token);
					alias_spec.addCvToDenotedType(cv_qualifier);
					return withGlobalQualification(ParseResult::success(emplace_node<TypeSpecifierNode>(alias_spec)));
				}
			}

			// Determine the correct Type value from the found TypeInfo
			if (type_info->isStruct()) {
				const StructTypeInfo* struct_info = type_info->getStructInfo();
				if (struct_info) {
					type_size_bits = static_cast<int>(struct_info->sizeInBits().value);
				}
				return withGlobalQualification(ParseResult::success(emplace_node<TypeSpecifierNode>(
					user_type_index.withCategory(TypeCategory::Struct), type_size_bits, type_name_token, cv_qualifier, ReferenceQualifier::None)));
			} else {
				// Use the type's own Type value (Enum, UserDefined, etc.)
				return withGlobalQualification(ParseResult::success(emplace_node<TypeSpecifierNode>(
					user_type_index.withCategory(type_info->typeEnum()), type_size_bits, type_name_token, cv_qualifier, ReferenceQualifier::None)));
			}
		}

		if (qualifiedTypeNameDenotesNonType(type_name)) {
			return ParseResult::error("Qualified name denotes a non-type", type_name_token);
		}

		// Not found - create a placeholder type (forward declaration). Retain the
		// leading `::` on the unresolved identity so later scope lookups cannot
		// resolve a same-spelled type from another namespace through legacy keys.
		const StringHandle global_placeholder_handle = StringTable::getOrInternStringHandle(
			StringBuilder().append("::").append(type_name).commit());
		const Token global_placeholder_token(
			Token::Type::Identifier, StringTable::getStringView(global_placeholder_handle),
			type_name_token.line(), type_name_token.column(), type_name_token.file_index());
		TypeInfo& forward_decl_type = add_struct_type(global_placeholder_handle, gSymbolTable.get_current_namespace_handle());
		return withGlobalQualification(ParseResult::success(emplace_node<TypeSpecifierNode>(
			forward_decl_type.type_index_.withCategory(TypeCategory::Struct), 0, global_placeholder_token, cv_qualifier, ReferenceQualifier::None)));
	} else if (peek().is_identifier()) {
		// Handle user-defined type (struct, class, or other user-defined types)
		// Build qualified name using StringBuilder for efficiency
		SaveHandle type_name_start_pos = save_token_position();
		ScopeGuard type_name_start_guard([&]() {
			discard_saved_token(type_name_start_pos);
		});
		StringBuilder type_name_builder;
		type_name_builder.append(peek_info().value());
		Token type_name_token = peek_info(); // Save the token before consuming it
		Token last_qualified_token = type_name_token;
		advance();

		// Check for qualified name (e.g., Outer::Inner for nested classes)
		// Also track if ::template was used (indicates dependent member template access)
		bool has_explicit_template_keyword = false;
		while (peek() == "::"_tok) {
			advance(); // consume '::'

			// Handle ::template for dependent member templates
			// Example: typename _Tp::template rebind<_Up>
			// The 'template' keyword is a disambiguator for dependent contexts
			if (peek() == "template"_tok) {
				advance(); // consume 'template'
				has_explicit_template_keyword = true; // Remember that ::template was used
			}

			if (!peek().is_identifier()) {
				type_name_builder.reset(); // Discard the builder
				return ParseResult::error("Expected identifier after '::'", peek().is_eof() ? Token() : peek_info());
			}

			type_name_builder.append("::"sv).append(peek_info().value());
			last_qualified_token = peek_info();
			advance();
		}

		// Commit the StringBuilder to get a persistent string_view
		std::string_view type_name = type_name_builder.commit();
		std::string_view dependent_owner_name = type_name;

		// `typename T::template Member<U>::type` is consumed as a qualified
		// spelling before the ordinary active-template-parameter path below can
		// see its `T` root. Preserve the dependent member-template-id here rather
		// than trying to instantiate the spelling `T::Member`. The retained
		// TypeSpecifier syntax is used only for the type-only canonical stamp;
		// the dependent record remains the source representation for replay.
		const size_t dependent_member_first_scope_pos = type_name.find("::");
		if (is_replaying_published_function_template_body_ &&
			dependent_member_first_scope_pos != std::string_view::npos &&
			peek() == "<"_tok) {
			const StringHandle owner_param_name =
				StringTable::getOrInternStringHandle(
					type_name.substr(0, dependent_member_first_scope_pos));
			const auto owner_index = current_template_params_.indexOf(owner_param_name);
			const auto owner_kind = currentTemplateParamKind(owner_param_name);
			if (owner_index.has_value() &&
				(!owner_kind.has_value() || *owner_kind == TemplateParameterKind::Type)) {
				TypeInfo::DependentQualifiedNameRecord dependent_name_record;
				dependent_name_record.owner_kind =
					TypeInfo::DependentQualifiedNameRecord::OwnerKind::TemplateParameter;
				dependent_name_record.owner_name = owner_param_name;
				if (auto owner_it = getTypesByNameMap().find(owner_param_name);
					owner_it != getTypesByNameMap().end() && owner_it->second != nullptr) {
					dependent_name_record.owner_type = owner_it->second->registeredTypeIndex();
				}

				TemplateParamNameViewVector member_components =
					splitDependentMemberPathComponents(
						type_name.substr(dependent_member_first_scope_pos + 2));
				if (member_components.empty()) {
					return ParseResult::error("Expected dependent member template name", last_qualified_token);
				}
				std::vector<TypeSpecifierNode> member_template_arg_syntax;
				for (std::string_view component : member_components) {
					TypeInfo::DependentQualifiedNameRecord::Member member;
					member.name = StringTable::getOrInternStringHandle(component);
					dependent_name_record.member_chain.push_back(std::move(member));
				}

				std::vector<ASTNode> argument_syntax_nodes;
				auto member_template_args =
					parse_explicit_template_arguments(&argument_syntax_nodes);
				if (!member_template_args.has_value()) {
					return ParseResult::error(
						"Failed to parse template arguments for dependent member template",
						last_qualified_token);
				}
				auto& terminal_member = dependent_name_record.member_chain.back();
				terminal_member.has_template_keyword = has_explicit_template_keyword;
				terminal_member.has_template_arguments = true;
				terminal_member.template_arguments =
					TypeInfo::DependentQualifiedNameRecord::makeTemplateArgStorage(convertToTemplateArgInfo(*member_template_args));
				bool can_stamp_member_chain = true;
				if (!appendTypeOnlyArgSpecifiers(
						argument_syntax_nodes, member_template_arg_syntax)) {
					can_stamp_member_chain = false;
				}

				StringBuilder dependent_type_builder;
				dependent_type_builder.append(type_name)
					.append("<")
					.append(member_template_args->size())
					.append(" args>");
				Token dependent_type_token = last_qualified_token;
				while (peek() == "::"_tok) {
					advance();
					bool has_template_keyword = false;
					if (peek() == "template"_tok) {
						advance();
						has_template_keyword = true;
					}
					if (!peek().is_identifier()) {
						return ParseResult::error("Expected identifier after '::'", peek_info());
					}
					dependent_type_token = peek_info();
					advance();
					dependent_type_builder.append("::").append(dependent_type_token.value());
					TypeInfo::DependentQualifiedNameRecord::Member member;
					member.name = dependent_type_token.handle();
					member.has_template_keyword = has_template_keyword;
					if (peek() == "<"_tok) {
						std::vector<ASTNode> nested_argument_syntax_nodes;
						auto nested_template_args =
							parse_explicit_template_arguments(&nested_argument_syntax_nodes);
						if (!nested_template_args.has_value()) {
							return ParseResult::error(
								"Failed to parse template arguments for dependent member template",
								dependent_type_token);
						}
						member.has_template_arguments = true;
						member.template_arguments =
							TypeInfo::DependentQualifiedNameRecord::makeTemplateArgStorage(convertToTemplateArgInfo(*nested_template_args));
						if (!appendTypeOnlyArgSpecifiers(
								nested_argument_syntax_nodes, member_template_arg_syntax)) {
							can_stamp_member_chain = false;
						}
						dependent_type_builder.append("<")
							.append(nested_template_args->size())
							.append(" args>");
					}
					dependent_name_record.member_chain.push_back(std::move(member));
				}

				const StringHandle dependent_type_handle = StringTable::getOrInternStringHandle(
					dependent_type_builder.commit());
				TypeIndex dependent_type_index;
				auto dependent_type_it = getTypesByNameMap().find(dependent_type_handle);
				if (dependent_type_it == getTypesByNameMap().end()) {
					TypeInfo& placeholder_type = add_empty_type_entry();
					placeholder_type.fallback_size_bits_ = 0;
					placeholder_type.name_ = dependent_type_handle;
					placeholder_type.is_incomplete_instantiation_ = true;
					placeholder_type.placeholder_kind_ =
						DependentPlaceholderKind::DependentMemberType;
					placeholder_type.setDependentQualifiedName(dependent_name_record);
					getTypesByNameMap()[dependent_type_handle] = &placeholder_type;
					dependent_type_index = placeholder_type.type_index_;
				} else {
					dependent_type_index = dependent_type_it->second->registeredTypeIndex();
				}

				TypeSpecifierNode dependent_type_spec(
					dependent_type_index.withCategory(TypeCategory::UserDefined),
					0,
					dependent_type_token,
					cv_qualifier,
					ReferenceQualifier::None);
				if (can_stamp_member_chain) {
					tryStampDependentMemberChain(
						dependent_type_spec,
						owner_param_name,
						dependent_name_record,
						member_template_arg_syntax);
				}
				return ParseResult::success(emplace_node<TypeSpecifierNode>(dependent_type_spec));
			}
		}

		// Resolve a concrete qualified member through an active local alias before
		// consulting process-wide qualified-name entries. Each function-template
		// specialization may bind the same alias spelling to a different owner.
		if (peek() != "<"_tok) {
			const size_t first_scope_pos = type_name.find("::");
			if (first_scope_pos != std::string_view::npos) {
				std::string_view base_part = type_name.substr(0, first_scope_pos);
				StringHandle base_handle = StringTable::getOrInternStringHandle(base_part);
				const TypeInfo* base_info = lookupTypeInCurrentContext(base_handle);
				if (base_info != nullptr && !base_info->isDependentPlaceholder()) {
					std::string_view member_chain = type_name.substr(first_scope_pos + 2);
					if (const TypeInfo* member_info = resolveBaseClassMemberTypeChain(
							base_part,
							buildQualifiedTypeMemberChain(member_chain));
						member_info != nullptr && !member_info->is_incomplete_instantiation_) {
						TypeSpecifierNode outer_spec(member_info->registeredTypeIndex().withCategory(member_info->typeEnum()), member_info->sizeInBits(),
							last_qualified_token, CVQualifier::None, ReferenceQualifier::None);
						TypeSpecifierNode resolved_type = resolveTypeInfoToTypeSpec(*member_info, outer_spec);
						resolved_type.addCvToDenotedType(cv_qualifier);
						if (const int resolved_size_bits = getTypeSpecSizeBits(resolved_type); resolved_size_bits > 0) {
							resolved_type.set_size_in_bits(resolved_size_bits);
						}
						return ParseResult::success(emplace_node<TypeSpecifierNode>(resolved_type));
					}
				}
			}
		}

		// Preserve dependent qualified member types whose leftmost qualifier is a
		// member alias of the current class template.  For example:
		//
		//   template<class T> struct Indirect {
		//     using HolderType = TypeHolder<T>;
		//     typename HolderType::type f();
		//   };
		//
		// The semantic type is the dependent member type TypeHolder<T>::type, not
		// the alias target TypeHolder<T> itself.  Keep the full dependent member
		// chain so class-template/lazy-member substitution can later materialize
		// TypeHolder<int>::type rather than leaving codegen with an unsized
		// TypeHolder<T> placeholder.
		if (type_name.find("::") != std::string_view::npos &&
			peek() != "<"_tok &&
			isTemplateParameterTrackingActive()) {
			const size_t first_scope_pos = type_name.find("::");
			std::string_view base_part = type_name.substr(0, first_scope_pos);
			std::string_view member_suffix = type_name.substr(first_scope_pos);

			auto lookupCurrentStructAlias = [&](std::string_view alias_name) -> const TypeInfo* {
				StringHandle alias_handle = StringTable::getOrInternStringHandle(alias_name);
				auto lookup_by_handle = [](StringHandle handle) -> const TypeInfo* {
					auto it = getTypesByNameMap().find(handle);
					return it != getTypesByNameMap().end() ? it->second : nullptr;
				};

				for (auto it = struct_parsing_context_stack_.rbegin();
					 it != struct_parsing_context_stack_.rend(); ++it) {
					if (it->struct_name.empty()) {
						continue;
					}
					StringHandle qualified_alias_handle = StringTable::getOrInternStringHandle(
						StringBuilder()
							.append(it->struct_name)
							.append("::")
							.append(alias_name)
							.commit());
					if (const TypeInfo* qualified_alias = lookup_by_handle(qualified_alias_handle)) {
						return qualified_alias;
					}
				}

				for (auto it = member_function_context_stack_.rbegin();
					 it != member_function_context_stack_.rend(); ++it) {
					std::string_view struct_name = StringTable::getStringView(it->struct_name);
					if (struct_name.empty()) {
						continue;
					}
					StringHandle qualified_alias_handle = StringTable::getOrInternStringHandle(
						StringBuilder()
							.append(struct_name)
							.append("::")
							.append(alias_name)
							.commit());
					if (const TypeInfo* qualified_alias = lookup_by_handle(qualified_alias_handle)) {
						return qualified_alias;
					}
				}

				return lookup_by_handle(alias_handle);
			};

			if (const TypeInfo* base_alias_info = lookupCurrentStructAlias(base_part);
				base_alias_info != nullptr && base_alias_info->isTypeAlias()) {
				ResolvedAliasTypeInfo resolved_base_alias = resolveAliasTypeInfo(
					base_alias_info->registeredTypeIndex().withCategory(base_alias_info->typeEnum()));
				const TypeInfo* alias_target_info = resolved_base_alias.terminal_type_info;
				if (alias_target_info == nullptr && resolved_base_alias.type_index.is_valid()) {
					alias_target_info = tryGetTypeInfo(resolved_base_alias.type_index);
				}

				const bool target_is_dependent = alias_target_info != nullptr &&
					(alias_target_info->is_incomplete_instantiation_ ||
					 alias_target_info->isDependentPlaceholder() ||
					 alias_target_info->isTemplateInstantiation());
				if (target_is_dependent) {
					auto make_alias_target_dependent_record =
						[&]() -> std::optional<TypeInfo::DependentQualifiedNameRecord> {
						if (alias_target_info == nullptr) {
							return std::nullopt;
						}
						std::string_view suffix_path = member_suffix;
						if (suffix_path.starts_with("::")) {
							suffix_path.remove_prefix(2);
						}
						if (suffix_path.empty()) {
							return std::nullopt;
						}

						auto append_suffix_chain =
							[&](TypeInfo::DependentQualifiedNameRecord& record) {
							appendDependentMemberPathComponents(record, suffix_path);
						};

						if (alias_target_info->hasDependentQualifiedName()) {
							TypeInfo::DependentQualifiedNameRecord record =
								*alias_target_info->dependentQualifiedName();
							append_suffix_chain(record);
							return record;
						}

						if (!alias_target_info->isTemplateInstantiation()) {
							return std::nullopt;
						}

						TypeInfo::DependentQualifiedNameRecord record;
						record.owner_kind =
							TypeInfo::DependentQualifiedNameRecord::OwnerKind::DependentInstantiation;
						record.owner_name = alias_target_info->baseTemplateName();
						StringHandle qualified_owner_name =
							gNamespaceRegistry.buildQualifiedIdentifier(
								alias_target_info->sourceNamespace(),
								alias_target_info->baseTemplateName());
						if (qualified_owner_name.isValid() &&
							!StringTable::getStringView(qualified_owner_name).empty()) {
							record.owner_name = qualified_owner_name;
						}
						record.owner_template_arguments =
							TypeInfo::DependentQualifiedNameRecord::makeTemplateArgStorage(alias_target_info->templateArgs());
						auto classify_current_instantiation_owner =
							[&](TypeIndex current_owner_type_index,
								const StructDeclarationNode* current_owner_declaration) {
								if (!current_owner_type_index.is_valid()) {
									return false;
								}
								const TypeInfo* current_owner_type_info =
									tryGetTypeInfo(current_owner_type_index);
								if (current_owner_type_info == nullptr ||
									!current_owner_type_info->isTemplateInstantiation() ||
									patternDeclaration(declarationForTypeInfo(alias_target_info)) !=
										patternDeclaration(current_owner_declaration)) {
									return false;
								}
								TemplateArgumentVector alias_target_args =
									toTemplateTypeArgList(alias_target_info->templateArgs());
								if (!templateArgumentsMatchCurrentInstantiation(
										std::span<const TemplateTypeArg>(
											alias_target_args.data(),
											alias_target_args.size()),
										current_owner_type_info)) {
									return false;
								}
							record.owner_kind =
								TypeInfo::DependentQualifiedNameRecord::OwnerKind::CurrentInstantiation;
								record.owner_type =
									current_owner_type_info->registeredTypeIndex();
								record.names_current_instantiation = true;
								record.current_instantiation_declaration =
									patternDeclaration(current_owner_declaration);
								return true;
							};
						bool is_current_instantiation_owner = false;
						if (!member_function_context_stack_.empty()) {
							const MemberFunctionContext& member_context =
								member_function_context_stack_.back();
							is_current_instantiation_owner =
								classify_current_instantiation_owner(
									member_context.struct_type_index,
									member_context.struct_node);
						}
						if (!is_current_instantiation_owner &&
							!struct_parsing_context_stack_.empty()) {
							StringHandle active_struct_handle =
								StringTable::getOrInternStringHandle(
									struct_parsing_context_stack_.back().struct_name);
							if (auto active_struct_it = getTypesByNameMap().find(active_struct_handle);
								active_struct_it != getTypesByNameMap().end() &&
								active_struct_it->second != nullptr) {
								is_current_instantiation_owner =
									classify_current_instantiation_owner(
										active_struct_it->second->registeredTypeIndex(),
										struct_parsing_context_stack_.back().struct_node);
							}
						}
						if (!is_current_instantiation_owner &&
							(!struct_parsing_context_stack_.empty() ||
							 !member_function_context_stack_.empty())) {
							record.owner_kind =
								TypeInfo::DependentQualifiedNameRecord::OwnerKind::UnknownSpecialization;
						}

						append_suffix_chain(record);
						return record;
					};
					std::optional<TypeInfo::DependentQualifiedNameRecord> dependent_record =
						make_alias_target_dependent_record();
					StringHandle target_member_handle = StringTable::getOrInternStringHandle(
						StringBuilder()
							.append(StringTable::getStringView(alias_target_info->name()))
							.append(member_suffix)
							.commit());
					auto existing_target_member = getTypesByNameMap().find(target_member_handle);
					TypeIndex target_member_index;
					if (existing_target_member != getTypesByNameMap().end()) {
						if (dependent_record.has_value() &&
							existing_target_member->second != nullptr &&
							existing_target_member->second->isDependentMemberType() &&
							!existing_target_member->second->hasDependentQualifiedName()) {
							existing_target_member->second->setDependentQualifiedName(*dependent_record);
						}
						target_member_index = existing_target_member->second->registeredTypeIndex();
					} else {
						TypeInfo& placeholder_type = add_empty_type_entry();
						placeholder_type.fallback_size_bits_ = 0;
						placeholder_type.name_ = target_member_handle;
						placeholder_type.is_incomplete_instantiation_ = true;
						placeholder_type.placeholder_kind_ = DependentPlaceholderKind::DependentMemberType;
						if (dependent_record.has_value()) {
							placeholder_type.setDependentQualifiedName(*dependent_record);
						}
						if (alias_target_info->isTemplateInstantiation()) {
							placeholder_type.setTemplateInstantiationInfo(
								alias_target_info->base_template_,
								alias_target_info->templateArgs(),
								publishedOwnerClassTemplatePrimary(*alias_target_info));
						}
						if (alias_target_info->hasInstantiationContext()) {
							const TypeInfo::InstantiationContext* target_context = alias_target_info->instantiationContext();
							placeholder_type.setInstantiationContext(
								target_context->param_names,
								TemplateArgInfoVector(target_context->param_args()),
								target_context->parent);
						}
						getTypesByNameMap()[target_member_handle] = &placeholder_type;
						target_member_index = placeholder_type.type_index_;
					}

					return ParseResult::success(emplace_node<TypeSpecifierNode>(
						target_member_index.withCategory(TypeCategory::UserDefined),
						0,
						last_qualified_token,
						cv_qualifier,
						ReferenceQualifier::None));
				}
			}
		}

		// Preserve simple dependent qualified member types like T::value_type or T::size_type
		// as placeholder types so template instantiation can resolve them later.
		// Without this, they can collapse to bare T before instantiation.
		if (type_name.find("::") != std::string_view::npos && peek() != "<"_tok) {
			std::string_view base_part = type_name.substr(0, type_name.find("::"));
			StringHandle base_handle = StringTable::getOrInternStringHandle(base_part);
			bool is_dependent_qualified_type = false;
			for (const auto& param_name : currentTemplateParamNames()) {
				if (param_name == base_handle) {
					is_dependent_qualified_type = true;
					break;
				}
			}
			if (!is_dependent_qualified_type) {
				if (auto base_type_it = getTypesByNameMap().find(base_handle);
					base_type_it != getTypesByNameMap().end() &&
					base_type_it->second != nullptr &&
					base_type_it->second->isDependentPlaceholder()) {
					is_dependent_qualified_type = true;
				}
			}

			if (is_dependent_qualified_type) {
				const TypeInfo* owner_type_info = nullptr;
				TypeInfo::DependentQualifiedNameRecord::OwnerKind owner_kind =
					TypeInfo::DependentQualifiedNameRecord::OwnerKind::TemplateParameter;
				TemplateArgInfoVector owner_template_arguments;
				StringHandle owner_name_handle =
					StringTable::getOrInternStringHandle(base_part);
				TypeIndex owner_type_index{};
				if (auto owner_it = getTypesByNameMap().find(owner_name_handle);
					owner_it != getTypesByNameMap().end() &&
					owner_it->second != nullptr) {
					owner_type_info = owner_it->second;
					owner_type_index = owner_type_info->registeredTypeIndex();
					if (owner_type_info->isTemplateInstantiation()) {
						owner_kind =
							TypeInfo::DependentQualifiedNameRecord::OwnerKind::DependentInstantiation;
						owner_name_handle = owner_type_info->baseTemplateName();
						StringHandle qualified_owner_name =
							gNamespaceRegistry.buildQualifiedIdentifier(
								owner_type_info->sourceNamespace(),
								owner_type_info->baseTemplateName());
						if (qualified_owner_name.isValid() &&
							!StringTable::getStringView(qualified_owner_name).empty()) {
							owner_name_handle = qualified_owner_name;
						}
						owner_template_arguments = owner_type_info->templateArgs();
					}
				}
				if (auto typename_error = diagnoseMissingTypenameForDependentOwner(
						owner_kind,
						last_qualified_token,
						false);
					typename_error.has_value()) {
					return *typename_error;
				}
				StringHandle type_handle = StringTable::getOrInternStringHandle(type_name);
				auto make_simple_dependent_record =
					[&]() -> TypeInfo::DependentQualifiedNameRecord {
					if (owner_type_info != nullptr &&
						owner_type_info->hasDependentQualifiedName()) {
						TypeInfo::DependentQualifiedNameRecord record =
							*owner_type_info->dependentQualifiedName();
						std::string_view member_path;
						if (size_t owner_sep = type_name.find("::");
							owner_sep != std::string_view::npos) {
							member_path = type_name.substr(owner_sep + 2);
						}
						appendDependentMemberPathComponents(record, member_path);
						return record;
					}
					return makeDependentQualifiedNameRecord(
						owner_name_handle,
						owner_type_index,
						owner_kind,
						owner_template_arguments,
						type_name.substr(type_name.find("::") + 2),
						{});
				};
				TypeInfo::DependentQualifiedNameRecord dependent_record =
					make_simple_dependent_record();
				auto type_it = getTypesByNameMap().find(type_handle);
				TypeIndex type_idx;
				if (type_it == getTypesByNameMap().end()) {
					TypeInfo& placeholder_type = add_empty_type_entry();
					placeholder_type.fallback_size_bits_ = 0;
					placeholder_type.name_ = type_handle;
					placeholder_type.is_incomplete_instantiation_ = true;
					placeholder_type.placeholder_kind_ = DependentPlaceholderKind::DependentMemberType;
					placeholder_type.setDependentQualifiedName(dependent_record);
					if (owner_type_info != nullptr &&
						owner_type_info->hasInstantiationContext()) {
						const TypeInfo::InstantiationContext* owner_context =
							owner_type_info->instantiationContext();
						placeholder_type.setInstantiationContext(
							owner_context->param_names,
							TemplateArgInfoVector(owner_context->param_args()),
							owner_context->parent);
					}
					getTypesByNameMap()[type_handle] = &placeholder_type;
					type_idx = placeholder_type.type_index_;
				} else {
					if (type_it->second != nullptr &&
						type_it->second->isDependentMemberType() &&
						!type_it->second->hasDependentQualifiedName()) {
						type_it->second->setDependentQualifiedName(dependent_record);
					}
					if (type_it->second != nullptr &&
						owner_type_info != nullptr &&
						!type_it->second->hasInstantiationContext() &&
						owner_type_info->hasInstantiationContext()) {
						const TypeInfo::InstantiationContext* owner_context =
							owner_type_info->instantiationContext();
						type_it->second->setInstantiationContext(
							owner_context->param_names,
							TemplateArgInfoVector(owner_context->param_args()),
							owner_context->parent);
					}
					type_idx = type_it->second->type_index_;
				}

				TypeSpecifierNode type_spec(
					type_idx.withCategory(TypeCategory::UserDefined),
					0,
					last_qualified_token,
					cv_qualifier,
					ReferenceQualifier::None);
				tryStampDependentMemberChain(
					type_spec,
					dependent_record.owner_name,
					dependent_record,
					{});
				return ParseResult::success(emplace_node<TypeSpecifierNode>(type_spec));
			}
		}

		// Check for template arguments: Container<int>
		std::optional<TemplateArgumentVector> template_args;
		std::vector<ASTNode> template_arg_syntax_nodes;
		if (peek() == "<"_tok) {
			// Before parsing < as template arguments, check if the type name is actually a template
			// This prevents misinterpreting patterns like _R1::num < _R2::num> where < is comparison
			bool should_parse_as_template = true;

			// If ::template was used, always parse < as template arguments
			// This is the explicit template disambiguator for dependent contexts
			std::optional<KnownMemberTemplate> known_member_template;
			if (has_explicit_template_keyword) {
				should_parse_as_template = true;
			} else {
				// Check if this is a qualified name (contains ::)
				size_t last_colon_pos = type_name.rfind("::");
				if (last_colon_pos != std::string_view::npos) {
					// Extract the member name (part after the last ::)
					std::string_view member_name = type_name.substr(last_colon_pos + 2);
					known_member_template =
						findKnownQualifiedMemberTemplate(type_name, member_name);

					if (!known_member_template.has_value()) {
						// Member is NOT a known template
						// Check if the base (before ::) is a template parameter - if so, this is dependent
						// and we should NOT parse < as template arguments
						std::string_view base_name = type_name.substr(0, last_colon_pos);

						// Check if base is a template parameter
						bool base_is_template_param = false;
						for (const auto& param_name : currentTemplateParamNames()) {
							if (StringTable::getStringView(param_name) == base_name) {
								base_is_template_param = true;
								break;
							}
						}

						if (base_is_template_param) {
							// Pattern like _R1::num where _R1 is a template parameter
							// The member 'num' is likely a static data member, not a template
							// Treat < as comparison operator
							FLASH_LOG_FORMAT(Templates, Trace,
											 "Qualified name '{}' has template param base and non-template member - treating '<' as comparison operator",
											 type_name);
							should_parse_as_template = false;
						}
					}
				}
			}

			if (should_parse_as_template) {
				if (!known_member_template.has_value()) {
					std::string_view simple_member_name;
					if (size_t last_colon_pos = type_name.rfind("::");
						last_colon_pos != std::string_view::npos) {
						simple_member_name = type_name.substr(last_colon_pos + 2);
					}
					known_member_template =
						findKnownQualifiedMemberTemplate(type_name, simple_member_name);
				}
				if (known_member_template.has_value() &&
					known_member_template->kind == KnownMemberTemplateKind::Alias) {
					template_args = parse_explicit_template_arguments(
						known_member_template->pattern.as<TemplateAliasNode>()
							.template_parameters(),
						&template_arg_syntax_nodes);
				} else if (known_member_template.has_value() &&
						   known_member_template->kind == KnownMemberTemplateKind::Class) {
					template_args = parse_explicit_template_arguments(
						known_member_template->pattern.as<TemplateClassDeclarationNode>()
							.template_parameters(),
						&template_arg_syntax_nodes);
				} else {
					template_args = parse_explicit_template_arguments(&template_arg_syntax_nodes);
				}
			}
			if (template_args.has_value()) {
				if (auto template_opt = findClassTemplatePatternBySpelling(type_name);
					template_opt.has_value() && template_opt->is<TemplateClassDeclarationNode>()) {
					normalizeDependentNonTypeTemplateArgs(
						template_opt->as<TemplateClassDeclarationNode>().template_parameters(),
						*template_args);
				}
				for (size_t index = 0;
					 index < template_args->size() && index < template_arg_syntax_nodes.size();
					 ++index) {
					if (!template_arg_syntax_nodes[index].is<TypeSpecifierNode>()) {
						continue;
					}
					const StringHandle argument_name =
						template_arg_syntax_nodes[index].as<TypeSpecifierNode>().token().handle();
					if (!current_template_params_.publishedBindingOf(argument_name).has_value()) {
						continue;
					}
					// Preserve published dependent identity before the legacy argument
					// projection chooses a concrete materialization path. The handle is
					// used only to locate the scoped binding; canonical equality later
					// uses that binding's TemplateDeclId and parameter index.
					(*template_args)[index].is_dependent = true;
					(*template_args)[index].dependent_name = argument_name;
				}
			}
			// If parsing succeeded, check if this is an alias template first
			if (template_args.has_value()) {
				// Check if this is an alias template
				FLASH_LOG_FORMAT(Parser, Debug, "Checking for alias template: '{}'", type_name);
				auto alias_opt = findAliasTemplateBySpelling(type_name);
				if (alias_opt.has_value()) {
					FLASH_LOG_FORMAT(Parser, Debug, "Found alias template for '{}', is_deferred={}", type_name, alias_opt->as<TemplateAliasNode>().is_deferred());
					const TemplateAliasNode& alias_node = alias_opt->as<TemplateAliasNode>();
					const TemplateParameterVector& alias_template_parameters = alias_node.template_parameters();
					bool needs_template_template_classification = false;
					for (size_t arg_index = 0;
						arg_index < alias_template_parameters.size() && arg_index < template_args->size();
						++arg_index) {
						if (alias_template_parameters[arg_index].kind() == TemplateParameterKind::Template &&
							!(*template_args)[arg_index].is_template_template_arg) {
							needs_template_template_classification = true;
							break;
						}
					}
					if (needs_template_template_classification) {
						classifyExplicitTemplateArgumentsAgainstParameters(
							alias_template_parameters,
							*template_args,
							std::span<const ASTNode>(
								template_arg_syntax_nodes.data(),
								template_arg_syntax_nodes.size()));
					}
					const AliasTemplateArity arity = aliasTemplateArity(alias_template_parameters);
					// A registry spelling can also name a class template in the current scope.
					// Only diagnose arity when this use resolves to the alias.
					if (!arity.accepts(template_args->size()) &&
						!findClassTemplatePatternBySpelling(type_name).has_value()) {
						return errorf(DiagnosticId::AliasTemplateArityMismatch, type_name_token,
							"Alias template '{}' expects {} to {} arguments, got {}",
							type_name, arity.required, arity.fixed, template_args->size());
					}
					appendAliasTypeDefaults(
						requireFrontendContext().canonicalTypes(), alias_node, *template_args);
					const TypeSpecifierNode& alias_target_type_spec = alias_node.target_type_node();
					const bool alias_target_preserves_surface_modifiers =
						typeSpecifierPreservesSurfaceModifiers(
							alias_target_type_spec);

					// Check for recursion: if we're already resolving this alias, return error
					if (resolving_aliases_.find(type_name) != resolving_aliases_.end()) {
						FLASH_LOG(Parser, Error, "Circular template alias dependency detected for '", type_name, "'");
						return ParseResult::error("Circular template alias dependency", type_name_token);
					}

					// Add this alias to the resolution stack
					resolving_aliases_.insert(type_name);

					// RAII guard to ensure we remove the alias from the stack even if we return early
					ScopeGuard alias_guard([this, type_name]() {
						resolving_aliases_.erase(type_name);
					});

					std::optional<std::string_view> targetMemberName;
					{
						const auto& alias_target_spec = alias_node.target_type();
						if (const TypeInfo* alias_target_info = tryGetTypeInfo(alias_target_spec.type_index())) {
							std::string_view alias_target_name = StringTable::getStringView(alias_target_info->name());
							size_t member_sep = alias_target_name.rfind("::");
							if (member_sep != std::string_view::npos) {
								targetMemberName = alias_target_name.substr(member_sep + 2);
							}
						}
					}

					auto findOrCreateQualifiedMemberType = [&](std::string_view base_type_name, std::string_view member_name) -> const TypeInfo& {
						StringHandle qualified_member_handle = buildQualifiedMemberNameHandle(
							StringTable::getOrInternStringHandle(base_type_name),
							StringTable::getOrInternStringHandle(member_name));
						auto refreshDependentMemberMetadata =
							[&](TypeInfo& member_type_info) {
							if (!member_type_info.isDependentMemberType()) {
								return;
							}
							auto base_type_it = getTypesByNameMap().find(
								StringTable::getOrInternStringHandle(base_type_name));
							if (base_type_it == getTypesByNameMap().end() ||
								base_type_it->second == nullptr) {
								return;
							}
							const TypeInfo& base_type_info = *base_type_it->second;
							if (base_type_info.hasDependentQualifiedName()) {
								TypeInfo::DependentQualifiedNameRecord dependent_record =
									*base_type_info.dependentQualifiedName();
								appendDependentMemberPathComponents(dependent_record, member_name);
								member_type_info.setDependentQualifiedName(std::move(dependent_record));
							} else if (!member_type_info.hasDependentQualifiedName() &&
								base_type_info.isTemplateInstantiation()) {
								StringHandle owner_name = base_type_info.baseTemplateName();
								if (!owner_name.isValid()) {
									owner_name = base_type_info.name();
								}
								TemplateArgInfoVector owner_template_arguments =
									base_type_info.templateArgs();
								DependentMemberSegmentInfo terminal_segment_info;
								member_type_info.setDependentQualifiedName(
									makeDependentQualifiedNameRecord(
										owner_name,
										base_type_info.registeredTypeIndex(),
										TypeInfo::DependentQualifiedNameRecord::OwnerKind::DependentInstantiation,
										std::move(owner_template_arguments),
										member_name,
										std::span<const DependentMemberSegmentInfo>(
											&terminal_segment_info,
											1)));
							}
							const TypeInfo::InstantiationContext* base_context =
								base_type_info.instantiationContext();
							if (template_args.has_value()) {
								TemplateParamNameVector alias_param_names;
								TemplateArgInfoVector alias_context_args;
								const auto& alias_params = alias_node.template_parameters();
								const size_t binding_count = std::min(
									alias_params.size(),
									template_args->size());
								alias_param_names.reserve(binding_count);
								alias_context_args.reserve(binding_count);
								for (size_t i = 0; i < binding_count; ++i) {
									alias_param_names.push_back(alias_params[i].nameHandle());
									alias_context_args.push_back(toTemplateArgInfo(
										enrichTemplateArgForParameter(alias_params[i], (*template_args)[i])));
								}
								member_type_info.setInstantiationContext(
									std::move(alias_param_names),
									std::move(alias_context_args),
									base_context);
							} else if (base_context != nullptr) {
								member_type_info.setInstantiationContext(
									base_context->param_names,
									TemplateArgInfoVector(base_context->param_args()),
									base_context->parent);
							}
						};
						auto member_type_it = getTypesByNameMap().find(qualified_member_handle);
						if (member_type_it == getTypesByNameMap().end()) {
							TypeInfo& placeholder_type = add_empty_type_entry();
							placeholder_type.fallback_size_bits_ = 0;
							placeholder_type.name_ = qualified_member_handle;
							placeholder_type.is_incomplete_instantiation_ = true;
							placeholder_type.placeholder_kind_ = DependentPlaceholderKind::DependentMemberType;
							refreshDependentMemberMetadata(placeholder_type);
							getTypesByNameMap()[qualified_member_handle] = &placeholder_type;
							return placeholder_type;
						}
						if (member_type_it->second != nullptr) {
							refreshDependentMemberMetadata(*member_type_it->second);
						}
						return *member_type_it->second;
					};

					auto buildTypeFromInfo = [&](const TypeInfo& type_info, const Token& token, bool resolve_aliases) -> ParseResult {
						TypeIndex resolved_type_index = type_info.registeredTypeIndex();
						TypeCategory resolved_category = type_info.typeEnum();
						size_t resolved_pointer_depth = 0;
						ReferenceQualifier resolved_reference = ReferenceQualifier::None;
						std::vector<size_t> resolved_array_dimensions;
						std::optional<FunctionSignature> resolved_function_signature;
						CVQualifier resolved_cv = CVQualifier::None;
						std::optional<ResolvedAliasTypeInfo> resolved_alias;
						if (resolve_aliases || type_info.isTypeAlias()) {
							resolved_alias =
								resolveAliasTypeInfo(type_info.registeredTypeIndex());
							if (resolve_aliases && resolved_alias->type_index.is_valid()) {
								resolved_type_index = resolved_alias->type_index;
								resolved_category = resolved_alias->typeEnum();
							}
							resolved_pointer_depth = resolved_alias->pointer_depth;
							resolved_reference = resolved_alias->reference_qualifier;
							resolved_array_dimensions = resolved_alias->array_dimensions;
							resolved_function_signature = resolved_alias->function_signature;
							resolved_cv = resolved_alias->cv_qualifier;
						}
						int resolved_size_bits = type_info.hasStoredSize() ? static_cast<int>(type_info.sizeInBits().value) : 0;
						if (resolved_alias.has_value()) {
							if (const int element_size_bits = resolvedAliasElementSizeBits(type_info, *resolved_alias); element_size_bits > 0) {
								resolved_size_bits = element_size_bits;
							}
						}
						auto type_node = emplace_node<TypeSpecifierNode>(resolved_type_index.withCategory(resolved_category), resolved_size_bits, token,
							resolved_cv, ReferenceQualifier::None);
						if (resolved_pointer_depth > 0) {
							type_node.as<TypeSpecifierNode>().add_pointer_levels(resolved_pointer_depth);
						}
						if (resolved_reference != ReferenceQualifier::None) {
							type_node.as<TypeSpecifierNode>().set_reference_qualifier(resolved_reference);
						}
						if (!resolved_array_dimensions.empty()) {
							type_node.as<TypeSpecifierNode>().set_array_dimensions(resolved_array_dimensions);
						}
						if (resolved_function_signature.has_value()) {
							type_node.as<TypeSpecifierNode>().set_function_signature(*resolved_function_signature);
						}
						if (resolved_alias.has_value()) {
							if (resolved_alias->has_ordered_declarator) {
								TypeSpecifierNode resolved_type_specifier =
									type_node.as<TypeSpecifierNode>();
								resolved_type_specifier.set_ordered_declarator(
									resolved_alias->ordered_declarator);
								if (!resolved_type_specifier.ordered_declarator_has_legacy_projection()) {
									type_node.as<TypeSpecifierNode>().set_ordered_declarator(
										resolved_alias->ordered_declarator);
								}
							}
							// Nested Typedefs::Field / Nested::Run must keep mop/MFP
							// owner TypeId authority the same way unqualified aliases do.
							if (resolved_alias->has_member_class_owner()) {
								applyResolvedAliasMemberOwner(
									type_node.as<TypeSpecifierNode>(), *resolved_alias);
							}
						}
						type_node.as<TypeSpecifierNode>().addCvToDenotedType(cv_qualifier);
						return ParseResult::success(type_node);
					};

					auto finalizeInstantiatedAliasType = [&](std::string_view instantiated_type_name, const TypeInfo* instantiated_type_info) -> std::optional<ParseResult> {
						std::string_view resolved_instantiated_type_name = instantiated_type_name;
						if (resolved_instantiated_type_name.empty() && instantiated_type_info != nullptr) {
							resolved_instantiated_type_name = StringTable::getStringView(instantiated_type_info->name());
						}
						if (resolved_instantiated_type_name.empty()) {
							return std::nullopt;
						}

						// Some deferred aliases encode a nested member type in the target itself
						// (e.g. using enable_if_t = typename enable_if<B, T>::type;). Resolve that
						// member against the concrete instantiated base before falling back to the
						// placeholder type carried by the alias target.
						if (peek() != "::"_tok && targetMemberName.has_value()) {
							// A chained alias may already be fully materialized to its resolved
							// member type (e.g. require_integral<int> -> enable_if_t<...>::type ->
							// int).  In that case `instantiated_type_name` denotes the terminal type
							// rather than the base struct that exposes the member, so re-deriving
							// "name::member" would fabricate a bogus dependent placeholder (size 0).
							// Only append the member when the base type actually declares it.
							StringHandle resolved_member_handle = buildQualifiedMemberNameHandle(
								StringTable::getOrInternStringHandle(resolved_instantiated_type_name),
								StringTable::getOrInternStringHandle(*targetMemberName));
							const bool base_declares_member =
								getTypesByNameMap().find(resolved_member_handle) != getTypesByNameMap().end();
							if (!base_declares_member) {
								// Map the terminal back to a concrete type.  The materialized name
								// may be a builtin spelling ("int") or a canonical native name
								// ("longlong"); both are already terminal and lack the member.
								TypeCategory terminal_category = TypeCategory::Invalid;
								if (auto builtin_type = get_builtin_type_info(resolved_instantiated_type_name)) {
									terminal_category = builtin_type->first;
								} else {
									terminal_category = TemplateRegistry::stringToType(resolved_instantiated_type_name);
								}
								if (terminal_category != TypeCategory::Invalid) {
									if (const TypeInfo* native_type_info =
											tryGetTypeInfo(nativeTypeIndex(terminal_category));
										native_type_info != nullptr) {
										return buildTypeFromInfo(*native_type_info, type_name_token, true);
									}
								}
								if (const TypeInfo* terminal_type_info = findTypeByName(
										StringTable::getOrInternStringHandle(resolved_instantiated_type_name));
									terminal_type_info != nullptr &&
									!terminal_type_info->is_incomplete_instantiation_) {
									return buildTypeFromInfo(*terminal_type_info, type_name_token, true);
								}
							}
							if (const TypeInfo* concrete_member_info =
									materializeInstantiatedMemberAliasTarget(
										alias_node.target_type_node(),
										alias_node.template_parameters(),
										*template_args);
								concrete_member_info != nullptr) {
								return buildTypeFromInfo(*concrete_member_info, type_name_token, true);
							}
							if (const TypeInfo* alias_target_info =
									tryGetTypeInfo(alias_node.target_type_node().type_index());
								alias_target_info != nullptr &&
								alias_target_info->isDependentMemberType() &&
								alias_target_info->hasDependentQualifiedName()) {
								const TypeInfo::DependentQualifiedNameRecord* dependent_record =
									alias_target_info->dependentQualifiedName();
								const bool has_nested_or_templated_member_chain =
									dependent_record != nullptr &&
									(dependent_record->member_chain.size() > 1 ||
									 std::ranges::any_of(
										 dependent_record->member_chain,
										 [](const TypeInfo::DependentQualifiedNameRecord::Member& member) {
											 return member.has_template_arguments;
										 }));
								if (has_nested_or_templated_member_chain) {
									return buildTypeFromInfo(*alias_target_info, type_name_token, false);
								}
							}
							const TypeInfo& member_type_info =
								findOrCreateQualifiedMemberType(resolved_instantiated_type_name, *targetMemberName);
							return buildTypeFromInfo(member_type_info, type_name_token, true);
						}

						// Check for member type access after alias template resolution
						// Pattern: typename alias_template<...>::type
						if (peek() == "::"_tok) {
							SaveHandle scope_pos = save_token_position();
							advance(); // consume '::'

							Token member_token = peek_info();
							if (member_token.type() == Token::Type::Identifier) {
								std::string_view member_name = member_token.value();
								advance(); // consume member name
								discard_saved_token(scope_pos);

								// Build qualified type name
								std::string_view qualified_type_name = StringTable::getStringView(
									buildQualifiedMemberNameHandle(
										StringTable::getOrInternStringHandle(resolved_instantiated_type_name),
										member_token.handle()));

								FLASH_LOG(Parser, Debug, "Looking up member type '", qualified_type_name, "' after alias template resolution");

								const TypeInfo& member_type_info =
									findOrCreateQualifiedMemberType(resolved_instantiated_type_name, member_name);
								FLASH_LOG(Parser, Debug, "Found member type '", qualified_type_name, "' at index ", member_type_info.type_index_);
								return buildTypeFromInfo(member_type_info, member_token, false);
							}
							// Next token after '::' is not an identifier — restore position
							// so the '::' token is not silently consumed.
							restore_token_position(scope_pos);
						}

						if (instantiated_type_info == nullptr) {
							if (auto builtin_type = get_builtin_type_info(resolved_instantiated_type_name);
								builtin_type.has_value()) {
								if (const TypeInfo* native_type_info =
										tryGetTypeInfo(nativeTypeIndex(builtin_type->first));
									native_type_info != nullptr) {
									return buildTypeFromInfo(*native_type_info, type_name_token, true);
								}
							}
							if (TypeCategory terminal_category =
									TemplateRegistry::stringToType(resolved_instantiated_type_name);
								terminal_category != TypeCategory::Invalid) {
								if (const TypeInfo* native_type_info =
										tryGetTypeInfo(nativeTypeIndex(terminal_category));
									native_type_info != nullptr) {
									return buildTypeFromInfo(*native_type_info, type_name_token, true);
								}
							}
							return std::nullopt;
						}
						return buildTypeFromInfo(*instantiated_type_info, type_name_token, false);
					};
					auto aliasTemplateArgsStillDependent =
						[](std::span<const TemplateTypeArg> args) -> bool {
						for (const TemplateTypeArg& arg : args) {
							if (arg.is_dependent ||
								arg.is_pack ||
								(!arg.is_value &&
								 arg.category() == TypeCategory::Template) ||
								arg.dependent_name.isValid() ||
								arg.dependent_expr.has_value() ||
								(!arg.is_value &&
								 typeIndexContainsDependentPlaceholder(arg.type_index))) {
								return true;
							}
						}
						return false;
					};
					const bool has_dependent_alias_args =
						aliasTemplateArgsStillDependent(*template_args);
					const TypeSpecifierNode& alias_target = alias_node.target_type_node();
					const TypeInfo* deferred_decltype_type_info =
						tryGetTypeInfo(alias_target.type_index());
					const bool has_deferred_decltype_target =
						deferred_decltype_type_info != nullptr &&
						deferred_decltype_type_info->deferredDecltypeExpression() != nullptr;
					auto resolveAliasDeclarator = [&]() -> std::optional<TypeSpecifierNode> {
						TypeSpecifierNode resolved_type = alias_target_type_spec;
						if (resolved_type.has_ordered_declarator()) {
							const auto bound_expressions = alias_node.arrayBoundExpressions();
							if (!has_dependent_alias_args &&
								!resolveOrderedDeclaratorArrayBounds(
									resolved_type,
									bound_expressions,
									[&](const ASTNode& bound_expression) -> std::optional<size_t> {
										auto bound = evaluateDependentNTTPExpression(
											bound_expression,
											alias_node.template_parameters(),
											*template_args);
										if (!bound.has_value() || !bound->is_value || bound->value <= 0) {
											return std::nullopt;
										}
										return static_cast<size_t>(bound->value);
									})) {
								return std::nullopt;
							}
							return resolved_type;
						}

						std::vector<size_t> dimensions(
							alias_target_type_spec.array_dimensions().begin(),
							alias_target_type_spec.array_dimensions().end());
						if (!has_dependent_alias_args) {
							const auto bound_expressions = alias_node.arrayBoundExpressions();
							for (size_t i = 0; i < bound_expressions.size() && i < dimensions.size(); ++i) {
								if (dimensions[i] != 0) {
									continue;
								}
								auto bound = evaluateDependentNTTPExpression(
									bound_expressions[i], alias_node.template_parameters(), *template_args);
								if (!bound.has_value() || !bound->is_value || bound->value <= 0) {
									return std::nullopt;
								}
								dimensions[i] = static_cast<size_t>(bound->value);
							}
						}
						resolved_type.set_array_dimensions(dimensions);
						return resolved_type;
					};
					std::optional<TypeSpecifierNode> resolved_alias_target =
						resolveAliasDeclarator();
					if (!resolved_alias_target.has_value()) {
						return error(
							DiagnosticId::AliasTemplateArrayBoundUnresolved,
							type_name_token,
							"Alias template array bound must be a positive constant expression");
					}
					TypeSpecifierNode resolved_alias_target_type_spec =
						std::move(*resolved_alias_target);
					const std::vector<size_t> resolved_alias_dimensions(
						resolved_alias_target_type_spec.array_dimensions().begin(),
						resolved_alias_target_type_spec.array_dimensions().end());
					const std::optional<TemplateTypeArg> direct_rebound_alias_arg =
						!has_dependent_alias_args
							? tryRebindAliasTargetTemplateArg(alias_node, *template_args)
							: std::nullopt;

					// OPTION 1: Alias materialization for concrete arguments (preferred over
					// placeholder fallback and string parsing). Deferred aliases are still
					// handled via the same materialization entrypoint when arguments are concrete.
					if (!has_dependent_alias_args &&
						(alias_node.is_deferred() ||
						 !direct_rebound_alias_arg.has_value())) {
						FLASH_LOG(Parser, Debug, "Using alias materialization for alias '", type_name, "' -> '", alias_node.target_template_name(), "'");

						// Route directly through the alias-specific materialization path
						// since we already know this is an alias template.
						AliasTemplateMaterializationResult materialized_alias =
							materializeAliasTemplateInstantiation(type_name, *template_args);
						const bool has_unresolved_materialized_specifier =
							!materialized_alias.resolved_type_specifier.has_value() ||
							materialized_alias.resolved_type_specifier->category() ==
								TypeCategory::Invalid ||
							materialized_alias.resolved_type_specifier->category() ==
								TypeCategory::Template ||
							isPlaceholderAutoType(
								materialized_alias.resolved_type_specifier->category());
						if (has_deferred_decltype_target &&
							materialized_alias.resolved_type_info == nullptr &&
							has_unresolved_materialized_specifier) {
							return ParseResult::success(emplace_node<TypeSpecifierNode>(
								buildDependentAliasTemplateTypeSpecifier(
									type_name,
									alias_node,
									*template_args,
									template_arg_syntax_nodes,
									type_name_token,
									cv_qualifier)));
						}
						if (materialized_alias.resolved_type_info != nullptr) {
							const TypeInfo* materialized_info = materialized_alias.resolved_type_info;
							FLASH_LOG(
								Parser,
								Debug,
								"Alias materialized: name='",
								materialized_alias.instantiated_name,
								"', resolved='",
								StringTable::getStringView(materialized_info->name()),
								"', type=",
								static_cast<int>(materialized_info->typeEnum()),
								", type_index=",
								materialized_info->registeredTypeIndex().index());
							if (const TypeSpecifierNode* alias_spec = materialized_info->aliasTypeSpecifier();
								alias_spec != nullptr) {
								FLASH_LOG(
									Parser,
									Debug,
									"Alias materialized spec: type=",
									static_cast<int>(alias_spec->type()),
									", type_index=",
									alias_spec->type_index().index(),
									", cv=",
									static_cast<int>(alias_spec->cv_qualifier()),
									", ref=",
									static_cast<int>(alias_spec->reference_qualifier()),
									", ptr=",
									alias_spec->pointer_depth());
							}
						}
						if (!materialized_alias.instantiated_name.empty()) {
							normalizePendingSemanticRoots();
							if (materialized_alias.resolved_type_info == nullptr) {
								materialized_alias.resolved_type_info =
									findTypeByName(StringTable::getOrInternStringHandle(materialized_alias.instantiated_name));
							}
						}
						if (alias_target_preserves_surface_modifiers &&
							materialized_alias.resolved_type_info != nullptr) {
							ASTNode substituted_alias_target = substituteTemplateParameters(
								ASTNode::emplace_node<TypeSpecifierNode>(resolved_alias_target_type_spec),
								alias_node.template_parameters(),
								*template_args);
							if (substituted_alias_target.is<TypeSpecifierNode>()) {
								TypeSpecifierNode& substituted_target =
									substituted_alias_target.as<TypeSpecifierNode>();
								if (substituted_target.has_function_signature()) {
									// A function-type alias target keeps a structured
									// signature whose dependent parameters must be
									// substituted through the shared declaration-signature
									// helper before the target can be used concretely.
									substituted_target.set_function_signature(substituteTemplateFunctionSignatureTypes(substituted_target.function_signature(),
										alias_node.template_parameters(), *template_args, requireFrontendContext().canonicalTypes(), alias_node.template_decl_id()));
								}
								if (alias_target_type_spec.has_ordered_declarator()) {
									refreshSubstitutedAliasTargetDeclarator(substituted_target, resolved_alias_target_type_spec);
								} else if (alias_target_type_spec.is_array()) {
									substituted_target.set_array_dimensions(resolved_alias_dimensions);
								}
								if (!typeSpecStillUsesDependentPlaceholder(substituted_target) &&
									substituted_target.type() != TypeCategory::Template) {
									if (orderedDeclaratorFormsPointerToReference(substituted_target)) {
										throwPointerToReferenceType(context_.diagnostics(), lexer_, type_name_token);
									}
									substituted_target.addCvToDenotedType(cv_qualifier);
									return ParseResult::success(emplace_node<TypeSpecifierNode>(substituted_target));
								}
							}
						}
						if (materialized_alias.resolved_type_specifier.has_value() &&
							typeSpecifierPreservesSurfaceModifiers(
								*materialized_alias.resolved_type_specifier) &&
							peek() != "::"_tok) {
							TypeSpecifierNode resolved_alias_type =
								*materialized_alias.resolved_type_specifier;
							resolved_alias_type.addCvToDenotedType(cv_qualifier);
							if (!typeSpecStillUsesDependentPlaceholder(resolved_alias_type) &&
								resolved_alias_type.type() != TypeCategory::Template) {
								if (orderedDeclaratorFormsPointerToReference(resolved_alias_type)) {
									throwPointerToReferenceType(context_.diagnostics(), lexer_, type_name_token);
								}
								if (!resolved_alias_type.is_array_object()) {
									if (const int resolved_size_bits = getTypeSpecSizeBits(resolved_alias_type); resolved_size_bits > 0) {
										resolved_alias_type.set_size_in_bits(resolved_size_bits);
									}
								}
								return ParseResult::success(
									emplace_node<TypeSpecifierNode>(resolved_alias_type));
							}
						}
						if (std::optional<ParseResult> finalized_alias =
								finalizeInstantiatedAliasType(
									materialized_alias.instantiated_name,
									materialized_alias.resolved_type_info);
							finalized_alias.has_value()) {
							return *finalized_alias;
						}

						if (!materialized_alias.instantiated_name.empty()) {
							FLASH_LOG(Parser, Debug, "Deferred instantiation: type '", materialized_alias.instantiated_name,
									  "' not found after materialization at line ", type_name_token.line());
						}

						// Fall through to simple alias handling if deferred instantiation failed or not applicable
					}

					// Handle non-deferred aliases (e.g., template<typename T> using Ptr = T*)
					// Substitute template arguments into the target type
					TypeSpecifierNode instantiated_type = alias_node.target_type_node();
					if (direct_rebound_alias_arg.has_value()) {
						const TemplateTypeArg& rebound_arg = *direct_rebound_alias_arg;
						if (rebound_arg.is_value) {
							FLASH_LOG(Parser, Error, "Non-type template arguments not supported in alias templates yet");
							context_.diagnostics().report(
								DiagnosticId::NonTypeAliasTargetUnsupported,
								DiagnosticSeverity::Error,
								lexer_.getSourceLocation(type_name_token),
								"Non-type template arguments not supported in alias templates",
								{});
							return ParseResult::error("Non-type template arguments not supported in alias templates", type_name_token);
						}
						const TemplateTypeArg* base_argument = &rebound_arg;
						if (alias_target_type_spec.has_ordered_declarator()) {
							const std::optional<size_t> target_parameter_index =
								findAliasTargetTemplateParamIndex(alias_node, *template_args);
							if (!target_parameter_index.has_value()) {
								throw InternalError(
									"ordered direct alias target lost its template parameter index");
							}
							base_argument = &(*template_args)[*target_parameter_index];
						}
						if (has_dependent_alias_args && alias_target_type_spec.is_array_object()) {
							return ParseResult::success(emplace_node<TypeSpecifierNode>(buildDependentDirectAliasTypeSpecifier(
								type_name, alias_node, *template_args, template_arg_syntax_nodes, type_name_token, cv_qualifier)));
						}
						instantiated_type = makeTypeSpecifierFromTemplateTypeArg(
							*base_argument,
							Token());
						if (alias_target_type_spec.has_ordered_declarator()) {
							applyOuterDeclaratorShapeForSubstitution(
								instantiated_type,
								resolved_alias_target_type_spec);
							if (orderedDeclaratorFormsPointerToReference(instantiated_type)) {
								throwPointerToReferenceType(context_.diagnostics(), lexer_, type_name_token);
							}
							// The ordered shape carries the alias target's callable signature, whose
							// structured return and parameter components are still written in terms of
							// the template parameters (for example `T(*[2])(T)`); substitute them so
							// a direct call through the instantiated element is concrete.
							if (instantiated_type.has_function_signature()) {
								instantiated_type.set_function_signature(substituteTemplateFunctionSignatureTypes(instantiated_type.function_signature(),
									alias_node.template_parameters(), *template_args, requireFrontendContext().canonicalTypes(), alias_node.template_decl_id()));
							}
						} else if (alias_target_type_spec.is_array()) {
							// rebindDependentTemplateTypeArg merges cv/pointer/reference
							// surface but not array dimensions, so apply the alias
							// target's array wrapper (outer dims) around any element dims
							// the rebind already carried.
							std::vector<size_t> combined(
								resolved_alias_dimensions.begin(),
								resolved_alias_dimensions.end());
							combined.insert(
								combined.end(),
								instantiated_type.array_dimensions().begin(),
								instantiated_type.array_dimensions().end());
							instantiated_type.set_array_dimensions(std::move(combined));
						}
					} else if (!has_dependent_alias_args) {
						if (const TypeInfo* concrete_member_info =
								materializeInstantiatedMemberAliasTarget(
									instantiated_type,
									alias_node.template_parameters(),
									*template_args);
							concrete_member_info != nullptr) {
							instantiated_type = resolveTypeInfoToTypeSpec(*concrete_member_info, instantiated_type);
						} else if (const TypeInfo* alias_target_info =
									   tryGetTypeInfo(instantiated_type.type_index());
								   alias_target_info != nullptr &&
								   alias_target_info->isTemplateInstantiation()) {
							const std::optional<AliasTargetTemplateHeadBinding> target_head_binding =
								tryResolveAliasTargetTemplateHeadBinding(
									alias_target_info->baseTemplateName(),
									alias_node.template_parameters(),
									*template_args);
							const StringHandle qualified_target_template_name =
								gNamespaceRegistry.buildQualifiedIdentifier(
									alias_target_info->sourceNamespace(),
									alias_target_info->baseTemplateName());
							bool target_available =
								target_head_binding.has_value() &&
								target_head_binding->published_primary;
							if (!target_head_binding.has_value()) {
								target_available =
									gTemplateRegistry.lookup_alias_template(qualified_target_template_name).has_value() ||
									gTemplateRegistry.lookup_alias_template(
										alias_target_info->baseTemplateName()).has_value();
							}
							if (target_available) {
								std::vector<TemplateTypeArg> concrete_target_args =
									materializeTemplateArgs(
										*alias_target_info,
										alias_node.template_parameters(),
										*template_args,
										[this](
											const ASTNode& expr,
											std::span<const ASTNode> params,
											std::span<const TemplateTypeArg> args) -> std::optional<TemplateTypeArg> {
											return this->evaluateDependentNTTPExpression(expr, params, args);
										});
								const StringHandle target_template_handle =
									target_head_binding.has_value()
										? target_head_binding->spelling
										: qualified_target_template_name;
								const std::string_view target_template_name =
									StringTable::getStringView(target_template_handle);
								AliasTemplateMaterializationResult materialized_target =
									target_head_binding.has_value() && target_head_binding->published_primary
										? materializePublishedTemplateInstantiationForLookup(
											target_template_name,
											target_head_binding->published_primary,
											concrete_target_args)
										: materializeTemplateInstantiationForLookup(
											target_template_name,
											concrete_target_args);
								if (!target_head_binding.has_value() &&
									!materialized_target.resolved_type_info &&
									qualified_target_template_name != alias_target_info->baseTemplateName()) {
									materialized_target = materializeTemplateInstantiationForLookup(
										StringTable::getStringView(alias_target_info->baseTemplateName()),
										concrete_target_args);
								}
								if (materialized_target.resolved_type_info != nullptr) {
									instantiated_type = materialized_target.resolved_type_specifier.has_value()
										? *materialized_target.resolved_type_specifier : resolveTypeInfoToTypeSpec(*materialized_target.resolved_type_info, instantiated_type);
								}
							}
						} else {
							ASTNode substituted_alias_target = substituteTemplateParameters(
								ASTNode::emplace_node<TypeSpecifierNode>(resolved_alias_target_type_spec),
								alias_node.template_parameters(),
								*template_args);
							if (substituted_alias_target.is<TypeSpecifierNode>()) {
								instantiated_type =
									substituted_alias_target.as<TypeSpecifierNode>();
								if (instantiated_type.has_function_signature()) {
									// A function-type alias target keeps a structured
									// signature whose dependent parameters must be
									// substituted through the shared declaration-signature
									// helper before the target can be used concretely.
									instantiated_type.set_function_signature(substituteTemplateFunctionSignatureTypes(instantiated_type.function_signature(),
										alias_node.template_parameters(), *template_args, requireFrontendContext().canonicalTypes(), alias_node.template_decl_id()));
								}
							}
						}
					}
					if (has_dependent_alias_args && peek() != "::"_tok) {
						if (!findDirectAliasTargetParameterIndex(alias_node).has_value()) {
							// Deferred non-direct aliases with a dependent NTTP (e.g.
							// conditional_t<Trait_v<T>, A, B>) must keep call-site arguments
							// on a DependentArgs placeholder. Dependent type args alone can
							// still rematerialize through the unresolved Conditional::type
							// member path that already worked for literal bool NTTPs.
							bool has_dependent_nttp = false;
							for (const TemplateTypeArg& alias_arg : *template_args) {
								if (alias_arg.is_value &&
									(alias_arg.is_dependent ||
									 alias_arg.dependent_name.isValid() ||
									 alias_arg.dependent_expr.has_value())) {
									has_dependent_nttp = true;
									break;
								}
							}
							const bool has_dependent_callable_target =
								alias_target.is_function_pointer() ||
								alias_target.is_member_function_pointer() ||
								alias_target.has_function_signature() ||
								std::ranges::any_of(
									alias_target.declarator_components(),
									[](const DeclaratorComponent& component) {
										return component.kind ==
											DeclaratorComponentKind::Function ||
										component.kind ==
											DeclaratorComponentKind::MemberFunctionPointer;
									});
							const bool has_nested_alias_template_id =
								partialPatternAliasTargetHasNestedAliasTemplateId(alias_target);
							// [temp.dep.type]/1: a dependent alias-template-id keeps its
							// declaration identity until every argument and the target
							// import concretely. A variadic alias parameter list and an
							// alias target that is still a dependent member type cannot be
							// substituted into one type specifier here, so keep the alias
							// specialization rather than projecting its lossy type index.
							const bool has_variadic_alias_parameters =
								std::ranges::any_of(alias_node.template_parameters(),
									[](const TemplateParameterNode& parameter) { return parameter.is_variadic(); });
							const bool alias_target_unmaterializable =
								inPartialPatternAliasScope() &&
								(alias_target.has_dependent_name_type() || alias_target.category() == TypeCategory::Invalid);
							const bool variadic_pattern_alias = inPartialPatternAliasScope() && has_variadic_alias_parameters;
							bool has_template_template_target_head = false;
							if (const TypeInfo* alias_target_info = tryGetTypeInfo(alias_target.type_index());
								alias_target_info != nullptr && alias_target_info->isTemplateInstantiation()) {
								has_template_template_target_head =
									tryResolveAliasTargetTemplateHeadBinding(
										alias_target_info->baseTemplateName(),
										alias_node.template_parameters(),
										*template_args).has_value();
							}
							if (has_dependent_nttp || has_deferred_decltype_target || has_dependent_callable_target ||
								alias_target.is_alias_template_specialization() || has_nested_alias_template_id ||
								variadic_pattern_alias || alias_target_unmaterializable ||
								has_template_template_target_head) {
								return ParseResult::success(emplace_node<TypeSpecifierNode>(
									buildDependentAliasTemplateTypeSpecifier(
										type_name,
										alias_node,
										*template_args,
										template_arg_syntax_nodes,
										type_name_token,
										cv_qualifier)));
							}
							// The alias body's dependent-member placeholder keeps the
							// body's own parameter spellings. Rebind them to the
							// use-site arguments so later substitution passes can
							// resolve the record through the active environment.
							if (auto rewritten_dependent_type =
									rewriteDependentMemberTypeSpellings(
										instantiated_type,
										alias_node.template_parameters(),
										*template_args,
										type_name_token,
										cv_qualifier);
								rewritten_dependent_type.has_value()) {
								return ParseResult::success(
									emplace_node<TypeSpecifierNode>(*rewritten_dependent_type));
							}
							// [temp.alias]/2: a dependent use still substitutes every
							// argument into the target. Only the mixed type/value
							// shape needs that substitution here: its concrete
							// non-type argument must replace the alias declaration's
							// parameter spelling, or the pattern keeps the
							// declaration-time placeholder instead of the use-site
							// value. Other dependent aliases keep their existing path.
							const bool has_concrete_non_type_arg = std::ranges::any_of(
								*template_args,
								[](const TemplateTypeArg& arg) {
									return arg.is_value && !arg.is_dependent && !arg.dependent_name.isValid() && !arg.dependent_expr.has_value();
								});
							bool target_has_non_type_slot = false;
							if (has_concrete_non_type_arg && alias_target.has_template_specialization()) {
								for (size_t slot = 0; slot < alias_target.specialization_arg_count(); ++slot) {
									if (!alias_target.specialization_arg_is_type(slot) && !alias_target.specialization_arg_is_template(slot) &&
										!alias_target.specialization_arg_is_dependent_template(slot)) {
										target_has_non_type_slot = true;
										break;
									}
								}
							}
							if (has_concrete_non_type_arg && target_has_non_type_slot) {
								ASTNode substituted_alias_target = substituteTemplateParameters(
									ASTNode::emplace_node<TypeSpecifierNode>(resolved_alias_target_type_spec),
									alias_node.template_parameters(),
									*template_args);
								if (substituted_alias_target.is<TypeSpecifierNode>()) {
									instantiated_type = substituted_alias_target.as<TypeSpecifierNode>();
								}
							}
							return ParseResult::success(emplace_node<TypeSpecifierNode>(instantiated_type));
						}
						return ParseResult::success(emplace_node<TypeSpecifierNode>(
							buildDependentDirectAliasTypeSpecifier(
								type_name,
								alias_node,
								*template_args,
								template_arg_syntax_nodes,
								type_name_token,
								cv_qualifier)));
					}

					if (const TypeInfo* instantiated_type_info =
							tryGetTypeInfo(instantiated_type.type_index());
						instantiated_type_info != nullptr &&
						(instantiated_type_info->isTypeAlias() ||
						 instantiated_type_info->isTemplateInstantiation())) {
						ResolvedAliasTypeInfo resolved_instantiated_alias = resolveAliasTypeInfo(
							instantiated_type.type_index());
						if (resolved_instantiated_alias.type_index.is_valid() &&
							resolved_instantiated_alias.type_index != instantiated_type.type_index()) {
							instantiated_type = resolveTypeInfoToTypeSpec(*instantiated_type_info, instantiated_type);
						}
					}

					// When the substituted type carries pointer/reference modifiers from the
					// alias target (e.g., `using Storage = U*` → int*), those modifiers live
					// on the TypeSpecifierNode but NOT on the underlying TypeInfo.
					// finalizeInstantiatedAliasType/buildTypeFromInfo would reconstruct the
					// type from TypeInfo alone, losing the pointer depth and causing a
					// runtime crash (the member is treated as int instead of int*).
					// Only route through finalizeInstantiatedAliasType when the instantiated
					// type has no such modifiers that would be dropped.
					if (instantiated_type.pointer_depth() == 0 &&
						instantiated_type.reference_qualifier() == ReferenceQualifier::None &&
						instantiated_type.cv_qualifier() == CVQualifier::None &&
						!instantiated_type.is_array() &&
						!instantiated_type.has_function_signature()) {
						if (const TypeInfo* instantiated_type_info = tryGetTypeInfo(instantiated_type.type_index())) {
							if (std::optional<ParseResult> finalized_alias =
									finalizeInstantiatedAliasType(
										StringTable::getStringView(instantiated_type_info->name()),
										instantiated_type_info);
								finalized_alias.has_value()) {
								return *finalized_alias;
							}
						}
					}

					instantiated_type.addCvToDenotedType(cv_qualifier);
					return ParseResult::success(emplace_node<TypeSpecifierNode>(instantiated_type));
				}

				// Resolve template template parameter aliases before deciding that
				// `Container<T>` is still dependent.  During instantiation-body
				// reparse, the active template parameter list may still contain
				// the parameter name, but template_param_substitutions_ binds it
				// to the concrete primary template (e.g. Container -> MyVec).
				// Substituting first ensures layout/codegen see MyVec<T>, not an
				// unsized dependent placeholder.
				{
					StringHandle tn_handle = StringTable::getOrInternStringHandle(type_name);
					for (const auto& subst : template_param_substitutions_) {
						if (subst.is_template_template_param && subst.param_name == tn_handle &&
							subst.concrete_template_name.isValid()) {
							type_name = StringTable::getStringView(subst.concrete_template_name);
							type_name_token = Token(Token::Type::Identifier, type_name,
													type_name_token.line(), type_name_token.column(), type_name_token.file_index());
							if (subst.concrete_template_decl_id) {
								published_template_lookup_override_ = PublishedTemplateLookupOverride{
									StringTable::getOrInternStringHandle(type_name), subst.concrete_template_decl_id};
							}
							dependent_owner_name = StringTable::getStringView(subst.param_name);
							FLASH_LOG(Templates, Trace, "Resolved template template param alias -> '", type_name, "'");
							break;
						}
					}
				}

				auto lookup_variable_template_for_type_name = [&]() -> std::optional<ASTNode> {
					auto var_template_check = gTemplateRegistry.lookupVariableTemplate(type_name);
					if (!var_template_check.has_value()) {
						NamespaceHandle current_namespace = gSymbolTable.get_current_namespace_handle();
						if (!current_namespace.isGlobal()) {
							StringHandle type_handle = StringTable::getOrInternStringHandle(type_name);
							StringHandle qualified_handle = gNamespaceRegistry.buildQualifiedIdentifier(current_namespace, type_handle);
							var_template_check = gTemplateRegistry.lookupVariableTemplate(StringTable::getStringView(qualified_handle));
						}
					}
					return var_template_check;
				};
				if (lookup_variable_template_for_type_name().has_value()) {
					FLASH_LOG_FORMAT(Templates, Trace, "Rejecting variable template '{}' as a type-specifier", type_name);
					restore_token_position(type_name_start_pos);
					return ParseResult::null();
				}

				// Check if this is a template parameter being used with template arguments (e.g., Container<T>)
				// When parsing a template body, if the type name is a template parameter (type or template template param),
				// we should NOT try to instantiate it - it's a dependent type that will be resolved during instantiation
				bool is_dependent_template_param = false;
				if (isTemplateBodyWithActiveParameters()) {
					for (const auto& param_name : currentTemplateParamNames()) {
						if (param_name == type_name) {
							is_dependent_template_param = true;
							break;
						}
					}
				}

				if (is_dependent_template_param) {
					// This is a template parameter being used with template arguments (e.g., Op<Args...>)
					// Check for nested type access (e.g., Op<Args...>::type) before returning early
					if (peek() == "::"_tok) {
						// Build a dependent type name: Op<Args...>::type::other
						// For dependent types, we create a placeholder type that will be resolved during instantiation
						StringBuilder dependent_type_builder;
						dependent_type_builder.append(type_name);
						dependent_type_builder.append("<...>");
						Token nested_token = peek_info();
					TypeInfo::DependentQualifiedNameRecord dependent_name_record;
					dependent_name_record.owner_kind =
						TypeInfo::DependentQualifiedNameRecord::OwnerKind::TemplateParameter;
					dependent_name_record.owner_name =
						StringTable::getOrInternStringHandle(type_name);
					if (auto owner_it = getTypesByNameMap().find(dependent_name_record.owner_name);
						owner_it != getTypesByNameMap().end() &&
						owner_it->second != nullptr) {
						dependent_name_record.owner_type = owner_it->second->registeredTypeIndex();
					}
					dependent_name_record.owner_template_arguments =
						TypeInfo::DependentQualifiedNameRecord::makeTemplateArgStorage(convertToTemplateArgInfo(*template_args));

						while (peek() == "::"_tok) {
							advance(); // consume '::'

							// Handle optional 'template' keyword for dependent contexts
							bool has_template_keyword = false;
							if (peek() == "template"_tok) {
								advance(); // consume 'template'
								has_template_keyword = true;
							}

							if (!peek().is_identifier()) {
								return ParseResult::error("Expected identifier after '::'", peek_info());
							}

							nested_token = peek_info();
							advance(); // consume the identifier
							dependent_type_builder.append("::").append(nested_token.value());
							TypeInfo::DependentQualifiedNameRecord::Member member_record;
							member_record.name = nested_token.handle();
							member_record.has_template_keyword = has_template_keyword;

							if (peek() == "<"_tok) {
								auto nested_template_args = parse_explicit_template_arguments();
								if (!nested_template_args.has_value()) {
									return ParseResult::error("Failed to parse template arguments for dependent nested type", nested_token);
								}
								member_record.template_arguments =
									TypeInfo::DependentQualifiedNameRecord::makeTemplateArgStorage(convertToTemplateArgInfo(*nested_template_args));
								member_record.has_template_arguments = true;
								dependent_type_builder.append("<")
													.append(nested_template_args->size())
													.append(" args>");
							}
							dependent_name_record.member_chain.push_back(std::move(member_record));
						}
						std::string_view dependent_type_name = dependent_type_builder.commit();

						// Create or look up a placeholder type for this dependent type
						auto type_handle = StringTable::getOrInternStringHandle(dependent_type_name);
						auto type_it = getTypesByNameMap().find(type_handle);
						TypeIndex type_idx;
						if (type_it == getTypesByNameMap().end()) {
							// Create a new placeholder type
							TypeInfo& placeholder_type = add_empty_type_entry();
							placeholder_type.fallback_size_bits_ = 0;
							placeholder_type.name_ = type_handle;
							placeholder_type.is_incomplete_instantiation_ = true;
							placeholder_type.placeholder_kind_ = DependentPlaceholderKind::DependentMemberType;
							placeholder_type.setDependentQualifiedName(dependent_name_record);
							placeholder_type.setTemplateInstantiationInfo(
								QualifiedIdentifier::fromQualifiedName(type_name, gSymbolTable.get_current_namespace_handle()),
								convertToTemplateArgInfo(*template_args),
								TemplateDeclId{});
							getTypesByNameMap()[type_handle] = &placeholder_type;
							type_idx = placeholder_type.type_index_;
							FLASH_LOG(Templates, Trace, "Created placeholder for dependent nested type: ", dependent_type_name);
						} else {
							type_idx = type_it->second->type_index_;
						}

						auto type_spec_node = emplace_node<TypeSpecifierNode>(
							type_idx.withCategory(TypeCategory::UserDefined),
							0, // Size unknown for dependent type
							nested_token,
							cv_qualifier,
							ReferenceQualifier::None);
						return ParseResult::success(type_spec_node);
					}

					// No nested type access - create a dependent type reference
					// This will be resolved during instantiation of the containing template
					// When template args are present (e.g., TT<int> or TTT<Inner>), create a dependent
					// placeholder that preserves the args so they can be instantiated during substitution.
					if (!template_args->empty()) {
						std::string_view instantiated_name = get_instantiated_class_name(type_name, *template_args);
						auto type_handle = StringTable::getOrInternStringHandle(instantiated_name);

						// Reuse existing placeholder if already created
						auto existing = getTypesByNameMap().find(type_handle);
						if (existing != getTypesByNameMap().end()) {
							const TypeInfo* existing_info = existing->second;
							TypeCategory reuse_cat = existing_info->getStructInfo() != nullptr
								? TypeCategory::Struct
								: TypeCategory::UserDefined;
							return ParseResult::success(emplace_node<TypeSpecifierNode>(
								existing_info->registeredTypeIndex().withCategory(reuse_cat), 0, type_name_token, CVQualifier::None, ReferenceQualifier::None));
						}

						// Create a new dependent placeholder with template instantiation metadata.
						// Stamp incompleteness so later [temp.inst] can upgrade this entry in place
						// instead of treating the `$hash` name as a completed instantiation.
						TypeInfo& type_info = add_empty_type_entry();
						type_info.fallback_size_bits_ = 0;
						type_info.name_ = type_handle;
						type_info.is_incomplete_instantiation_ = true;
						type_info.placeholder_kind_ = DependentPlaceholderKind::DependentArgs;
						getTypesByNameMap()[type_handle] = &type_info;

						auto template_args_info = convertToTemplateArgInfo(*template_args);
						TemplateParamNameVector placeholder_param_names;
						std::optional<ASTNode> placeholder_template_opt = findClassTemplatePatternBySpelling(type_name);
						if (placeholder_template_opt.has_value() && placeholder_template_opt->is<TemplateClassDeclarationNode>()) {
							const auto& placeholder_params = placeholder_template_opt->as<TemplateClassDeclarationNode>().template_parameters();
							size_t count = std::min(placeholder_params.size(), template_args->size());
							placeholder_param_names.reserve(count);
							for (size_t i = 0; i < count; ++i) {
								if (const TemplateParameterNode* placeholder_param = tryGetTemplateParameterNode(placeholder_params[i]);
									placeholder_param != nullptr) {
									placeholder_param_names.push_back(placeholder_param->nameHandle());
								}
							}
						}
						type_info.setTemplateInstantiationInfo(
							QualifiedIdentifier::fromQualifiedName(type_name, gSymbolTable.get_current_namespace_handle()),
							template_args_info,
							publishedPrimaryId(placeholder_template_opt));
						type_info.setInstantiationContext(
							std::move(placeholder_param_names),
							template_args_info,
							nullptr);
						FLASH_LOG_FORMAT(Templates, Trace, "Created dependent template-template placeholder '{}' with {} args",
										 instantiated_name, template_args_info.size());

						return ParseResult::success(emplace_node<TypeSpecifierNode>(
							type_info.type_index_.withCategory(TypeCategory::UserDefined), 0, type_name_token, CVQualifier::None, ReferenceQualifier::None));
					}

					// Fallback: no template args - just reference the template parameter type
					auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(type_name));
			if (type_it != getTypesByNameMap().end()) {
				TypeIndex type_idx = TypeIndex{static_cast<size_t>(type_it->second - &getTypeInfo(TypeIndex{0}))};
				auto type_spec_node = emplace_node<TypeSpecifierNode>(
					type_idx.withCategory(TypeCategory::UserDefined),
							0, // Size unknown for dependent type
							type_name_token,
							CVQualifier::None,
							ReferenceQualifier::None);
						return ParseResult::success(type_spec_node);
					}
				}

				// Resolve template template parameter aliases: when re-parsing a function body
				// with concrete substitutions, "Container" may be bound to e.g., "MyVec".
				// Replace type_name with the concrete template name so instantiation and name
				// lookup use the correct target template.
				{
					StringHandle tn_handle = StringTable::getOrInternStringHandle(type_name);
					for (const auto& subst : template_param_substitutions_) {
						if (subst.is_template_template_param && subst.param_name == tn_handle &&
							subst.concrete_template_name.isValid()) {
							type_name = StringTable::getStringView(subst.concrete_template_name);
							type_name_token = Token(Token::Type::Identifier, type_name,
													type_name_token.line(), type_name_token.column(), type_name_token.file_index());
							if (subst.concrete_template_decl_id) {
								published_template_lookup_override_ = PublishedTemplateLookupOverride{
									StringTable::getOrInternStringHandle(type_name), subst.concrete_template_decl_id};
							}
							dependent_owner_name = StringTable::getStringView(subst.param_name);
							FLASH_LOG(Templates, Trace, "Resolved template template param alias -> '", type_name, "'");
							break;
						}
					}
				}

				// [temp.inst]: naming the specialization as an alias or
				// pointer/referent does not require choosing a class body.
				if (gTemplateRegistry.hasAmbiguousCallablePartialSpecialization(type_name, *template_args, *this) &&
					(canLeaveClassTemplateTypeIncomplete() || isDeclarationOnlyClassTemplateUse())) {
					const auto incomplete = ensureIncompleteClassTemplateSpecializationPlaceholder(type_name, *template_args);
					if (incomplete.resolved_type_info == nullptr) {
						throw InternalError("Ambiguous class template is missing its incomplete specialization");
					}
					const TypeIndex index = incomplete.resolved_type_info->registeredTypeIndex().withCategory(TypeCategory::UserDefined);
					auto type = emplace_node<TypeSpecifierNode>(index, 0, type_name_token, cv_qualifier, ReferenceQualifier::None);
					tryStampTypeOnlyClassTemplateSpecialization(type.as<TypeSpecifierNode>(), StringTable::getOrInternStringHandle(type_name),
						*template_args, template_arg_syntax_nodes);
					return ParseResult::success(type);
				}

#if WITH_PARSER_RUNTIME_STATS
				if (runtime_stats_enabled_) {
					++runtime_stats_.type_specifier_triggered_template_instantiations;
				}
#endif
				auto class_result = try_instantiate_class_template(type_name, *template_args, false);
				auto& instantiated_class = class_result.declaration;

				// If instantiation returned a struct node, add it to the AST so it gets visited during codegen
				if (instantiated_class.has_value() && instantiated_class->is<StructDeclarationNode>()) {
					registerAndNormalizeLateMaterializedTopLevelNode(*instantiated_class);
				}

				// Fill in default template arguments to get the actual instantiated name
				// (try_instantiate_class_template fills them internally, we need to do the same here)
				TemplateArgumentVector filled_template_args = *template_args;
				auto template_opt = findClassTemplatePatternBySpelling(type_name);
				if (template_opt.has_value() && template_opt->is<TemplateClassDeclarationNode>()) {
					const auto& template_class = template_opt->as<TemplateClassDeclarationNode>();
					const auto& template_params = template_class.template_parameters();
					const std::vector<std::string_view> template_param_names =
						buildTemplateParamNames(template_params);

					// Fill in defaults for missing parameters
					for (size_t i = filled_template_args.size(); i < template_params.size(); ++i) {
						const TemplateParameterNode* param = tryGetTemplateParameterNode(template_params[i]);
						if (param == nullptr) {
							FLASH_LOG_FORMAT(Templates, Error, "Template parameter {} is not a TemplateParameterNode", i);
							continue;
						}
						if (!param->has_default()) {
							continue;
						}
						const ASTNode& default_node = param->default_value();
						TemplateArgumentVector inline_filled_args = filled_template_args;
						if (param->kind() == TemplateParameterKind::Type && default_node.is<TypeSpecifierNode>()) {
							ASTNode substituted_default_node = default_node;
							if (!inline_filled_args.empty()) {
								substituted_default_node = substituteTemplateParameters(default_node, template_params, inline_filled_args);
							}
							if (substituted_default_node.is<TypeSpecifierNode>()) {
								filled_template_args.push_back(TemplateTypeArg(substituted_default_node.as<TypeSpecifierNode>()));
							}
						} else if (param->kind() == TemplateParameterKind::NonType && default_node.is<ExpressionNode>()) {
							if (auto evaluated_default = substituteAndEvaluateNonTypeDefault(
									default_node,
									template_params,
									std::span<const TemplateTypeArg>(
										filled_template_args.data(),
										filled_template_args.size()),
									template_param_names);
								evaluated_default.has_value()) {
								filled_template_args.push_back(*evaluated_default);
							}
						}
					}
				}

				// Whether instantiation succeeded or returned nullopt (for specializations),
				// If filling defaults changed the template-id, instantiate that completed spelling too
				// so nested aliases like enable_if<true>::type can be looked up via the normalized
				// specialization (enable_if<true, void>).
				if (!class_result.class_type.is_valid() && filled_template_args.size() != template_args->size()) {
#if WITH_PARSER_RUNTIME_STATS
					if (runtime_stats_enabled_) {
						++runtime_stats_.type_specifier_triggered_template_instantiations;
					}
#endif
					auto normalized = try_instantiate_class_template(type_name, filled_template_args, false);
					if (normalized.declaration) {
						registerLateMaterializedTopLevelNode(*normalized.declaration);
					}
					if (normalized.name().isValid()) {
						class_result = normalized;
					}
				}

				auto instantiated_name = class_result.name().isValid() ? class_result.name().view() : get_instantiated_class_name(type_name, filled_template_args);

				// Check if any template arguments are dependent or pack expansions
				// If so, we cannot instantiate the template, but we can still parse ::member syntax
				// Check both filled_template_args (for is_dependent) and original template_args (for is_pack)
				bool has_dependent_args = false;
				for (const auto& arg : filled_template_args) {
					if (arg.is_dependent) {
						has_dependent_args = true;
						break;
					}
				}
				// Also check original template_args for pack expansions
				if (!has_dependent_args) {
					for (const auto& arg : *template_args) {
						if (arg.is_pack || arg.is_dependent) {
							has_dependent_args = true;
							break;
						}
					}
				}
				// A nested member template can retain outer parameters in its syntax
				// while the legacy TemplateTypeArg projection no longer reports them
				// as dependent. Published parameter identity is the authoritative
				// structural signal here; without it, Root<Outer>::member takes the
				// concrete lookup path and never reaches Spec-rooted stamping.
				if (!has_dependent_args) {
					for (const ASTNode& argument_syntax : template_arg_syntax_nodes) {
						if (!argument_syntax.is<TypeSpecifierNode>()) {
							continue;
						}
						const TypeSpecifierNode& argument_type =
							argument_syntax.as<TypeSpecifierNode>();
						if (argument_type.has_template_parameter_decl() ||
							argument_type.has_dependent_name_type() ||
							current_template_params_.publishedBindingOf(
								argument_type.token().handle()).has_value()) {
							has_dependent_args = true;
							break;
						}
					}
				}
				if (!has_dependent_args) {
					for (const TemplateTypeArg& argument : filled_template_args) {
						if (argument.dependent_name.isValid() &&
							current_template_params_.publishedBindingOf(
								argument.dependent_name).has_value()) {
							has_dependent_args = true;
							break;
						}
					}
				}
				// Also check if the instantiated name itself contains dependent template arguments
				// (e.g., remove_cv<remove_reference<T>::type> where the arg is a dependent placeholder).
				//
				// A UserDefined/Struct template argument is not inherently dependent: it may be a
				// fully materialized class-template specialization such as Pair<int, double>.
				// Treating every UserDefined argument as dependent causes nested concrete
				// template-ids (Wrap<Pair<int, double>>) to bypass the concrete struct result and
				// later fail aggregate/member layout.  Ask the type graph whether the argument
				// still contains an actual dependent placeholder instead.
				if (!has_dependent_args) {
					auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(instantiated_name));
					if (type_it != getTypesByNameMap().end()) {
						const TypeInfo* type_info = type_it->second;
						// Check if this instantiation has template arguments and any are dependent
						if (type_info->isTemplateInstantiation()) {
							const auto& template_arg_infos = type_info->templateArgs();
							for (const auto& arg_info : template_arg_infos) {
								if (templateArgInfoContainsDependentPlaceholder(arg_info)) {
									has_dependent_args = true;
									FLASH_LOG_FORMAT(Templates, Trace, "Instantiated name '{}' has dependent template arguments", instantiated_name);
									break;
								}
							}
						}
					}
				}
				// If we're in a template body and the template wasn't found/instantiated,
				// treat the type as dependent (e.g., self-referential templates)
				if (!has_dependent_args && isTemplateParameterTrackingActive()) {
					if (!instantiated_class.has_value() && !findClassTemplatePatternBySpelling(type_name).has_value()) {
						has_dependent_args = true;
						FLASH_LOG_FORMAT(Templates, Trace, "Template '{}' not found in template body - treating as dependent", type_name);
					}
				}

				// Check for qualified name after template arguments: Template<T>::nested or Template<T>::type
				if (peek() == "::"_tok) {
					// Parse the qualified identifier path (e.g., Template<int>::Inner)
					bool had_template_keyword = false;
					auto qualified_result = parse_qualified_identifier_after_template(type_name_token, &had_template_keyword);
					if (qualified_result.is_error()) {
						FLASH_LOG(Parser, Error, "parse_qualified_identifier_after_template failed");
						return qualified_result;
					}

					// Build fully qualified type name using instantiated template name
					const auto& qualified_node = asQualifiedIdentifier(*qualified_result.node());
					// Get the qualified namespace name and append the identifier
					std::string_view ns_qualified = gNamespaceRegistry.getQualifiedName(qualified_node.namespace_handle());
					auto buildQualifiedTypeName = [&](std::string_view parent_name) {
						StringBuilder qualified_type_name_builder;
						qualified_type_name_builder.append(parent_name);
						const std::string_view terminal_name =
							qualified_node.identifier_token().value();
						auto append_member_suffix = [&](std::string_view member_path) {
							// The qualified parser can include the terminal identifier in
							// its namespace handle. It is appended below, so retain only
							// genuine intermediate components here.
							if (member_path == terminal_name) {
								return;
							}
							qualified_type_name_builder.append("::").append(member_path);
						};
						// If there are additional namespace parts beyond the template, append them
						// The namespace handle might include parts beyond just the template name
						if (!ns_qualified.empty() && ns_qualified != type_name) {
							// Check if ns_qualified starts with type_name:: - if so, append the rest
							if (ns_qualified.starts_with(type_name) && ns_qualified.size() > type_name.size() + 2 &&
								ns_qualified.substr(type_name.size(), 2) == "::") {
								append_member_suffix(ns_qualified.substr(type_name.size() + 2));
							} else if (const size_t owner_scope = type_name.rfind("::");
									   owner_scope != std::string_view::npos) {
								// Namespace-qualified owner: the qualified parser reports the
								// member chain relative to the enclosing namespace (for example
								// `n::Inner` for `n::Outer<int>::Inner::type`), so strip that
								// namespace prefix before appending the member path.
								const std::string_view namespace_prefix =
									type_name.substr(0, owner_scope + 2);
								if (ns_qualified.starts_with(namespace_prefix) &&
									ns_qualified.size() > namespace_prefix.size()) {
									append_member_suffix(
										ns_qualified.substr(namespace_prefix.size()));
								}
							}
						}
						return qualified_type_name_builder.append("::").append(terminal_name).commit();
					};
					auto buildResolvedTypeNode = [&](const TypeInfo& resolved_type_info) -> ASTNode {
						if (resolved_type_info.isStruct() && !resolved_type_info.isTypeAlias()) {
							const StructTypeInfo* struct_info = resolved_type_info.getStructInfo();
							int resolved_type_size = struct_info
								? static_cast<int>(struct_info->sizeInBits().value)
								: 0;
							auto type_spec = emplace_node<TypeSpecifierNode>(
								resolved_type_info.type_index_.withCategory(TypeCategory::Struct),
								resolved_type_size,
								type_name_token,
								cv_qualifier,
								ReferenceQualifier::None);
							bindInjectedClassIdentity(
								type_spec.as<TypeSpecifierNode>(),
								resolved_type_info);
							return type_spec;
						}

						ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(
							resolved_type_info.registeredTypeIndex().withCategory(resolved_type_info.typeEnum()));
						int resolved_type_size = static_cast<int>(resolved_type_info.sizeInBits().value);
						auto type_spec_node = emplace_node<TypeSpecifierNode>(resolved_alias.type_index, resolved_type_size, type_name_token,
							resolved_alias.cv_qualifier, ReferenceQualifier::None);
						if (resolved_alias.has_ordered_declarator) {
							type_spec_node.as<TypeSpecifierNode>().set_ordered_declarator(
								resolved_alias.ordered_declarator);
						} else {
							addAliasPointerLevels(resolved_alias, type_spec_node.as<TypeSpecifierNode>());
							if (resolved_alias.pointee_array_declarator) {
								type_spec_node.as<TypeSpecifierNode>().set_pointee_array_dimensions(
									resolved_alias.array_dimensions);
								type_spec_node.as<TypeSpecifierNode>().set_pointee_array_declarator(true);
							} else if (resolved_alias.isArray()) {
								type_spec_node.as<TypeSpecifierNode>().set_array_dimensions(
									resolved_alias.array_dimensions);
							}
						}
						if (resolved_alias.reference_qualifier != ReferenceQualifier::None) {
							type_spec_node.as<TypeSpecifierNode>().set_reference_qualifier(resolved_alias.reference_qualifier);
						}
						if (resolved_alias.function_signature.has_value()) {
							type_spec_node.as<TypeSpecifierNode>().set_function_signature(*resolved_alias.function_signature);
						}
						if (resolved_alias.has_member_class_owner()) {
							applyResolvedAliasMemberOwner(
								type_spec_node.as<TypeSpecifierNode>(),
								resolved_alias);
						}
						type_spec_node.as<TypeSpecifierNode>().addCvToDenotedType(cv_qualifier);
						return type_spec_node;
					};
					auto tryResolveQualifiedType = [&](std::string_view candidate_qualified_type_name) -> std::optional<ASTNode> {
						auto candidate_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(candidate_qualified_type_name));
						if (candidate_type_it == getTypesByNameMap().end()) {
							return std::nullopt;
						}

						return buildResolvedTypeNode(*candidate_type_it->second);
					};
					std::string_view qualified_type_name = buildQualifiedTypeName(instantiated_name);

					// For dependent templates, if the qualified type is not found, check for template arguments
					// before creating a placeholder
					std::string_view member_name = qualified_node.identifier_token().value();
					bool has_template_args = (peek() == "<"_tok);
					std::vector<DependentMemberSegmentInfo> nested_segment_infos;
					auto append_nested_qualified_type_chain = [&]() {
						while (peek() == "::"_tok) {
							SaveHandle nested_pos = save_token_position();
							advance(); // consume '::'

							bool nested_has_template_keyword = false;
							if (peek() == "template"_tok) {
								advance(); // consume 'template'
								nested_has_template_keyword = true;
							}

							if (!peek().is_identifier()) {
								restore_token_position(nested_pos);
								break;
							}

							std::string_view nested_member = peek_info().value();
							advance(); // consume identifier

							StringBuilder nested_builder;
							qualified_type_name = nested_builder
													  .append(qualified_type_name)
													  .append("::")
													  .append(nested_member)
													  .commit();
							discard_saved_token(nested_pos);

							std::optional<TemplateArgInfoVector> nested_seg_args;
							std::optional<std::vector<TypeSpecifierNode>> nested_type_arg_syntax;
							if (peek() == "<"_tok) {
								std::vector<ASTNode> nested_arg_nodes;
								auto nested_tmpl_args =
									parse_explicit_template_arguments(&nested_arg_nodes);
								if (nested_tmpl_args.has_value()) {
									nested_seg_args = convertToTemplateArgInfo(*nested_tmpl_args);
									if (auto collected = collectTypeOnlyArgSpecifiers(nested_arg_nodes);
										collected.has_value()) {
										nested_type_arg_syntax = std::move(*collected);
									}
									StringBuilder tmpl_builder;
									qualified_type_name = tmpl_builder
															  .append(qualified_type_name)
															  .append("<")
															  .append(nested_tmpl_args->size())
															  .append(" args>")
															  .commit();
								}
							}
							nested_segment_infos.push_back({
								nested_has_template_keyword,
								std::move(nested_seg_args),
								std::move(nested_type_arg_syntax)});
						}
					};
					auto create_dependent_qualified_type_placeholder =
						[&](std::optional<StringHandle> dependent_member_template_base,
							std::optional<TemplateArgInfoVector> dependent_member_template_args,
							std::optional<std::vector<TypeSpecifierNode>>
								dependent_member_type_arg_syntax) -> ParseResult {
						FLASH_LOG_FORMAT(Templates, Trace, "Creating dependent type placeholder for {}", qualified_type_name);
						auto type_name_handle = StringTable::getOrInternStringHandle(qualified_type_name);
						TypeInfo& type_info = add_empty_type_entry();
						type_info.fallback_size_bits_ = 0; // Unknown size for dependent type
						type_info.name_ = type_name_handle;
						type_info.is_incomplete_instantiation_ = true;
						type_info.placeholder_kind_ = DependentPlaceholderKind::DependentMemberType;
						TypeInfo::DependentQualifiedNameRecord::OwnerKind owner_kind =
							TypeInfo::DependentQualifiedNameRecord::OwnerKind::DependentInstantiation;
						TypeIndex owner_type_index{};
						const StructDeclarationNode* selected_owner_declaration = nullptr;
						if (instantiated_class.has_value() &&
							instantiated_class->is<StructDeclarationNode>()) {
							selected_owner_declaration =
								&instantiated_class->as<StructDeclarationNode>();
						}
						if (selected_owner_declaration == nullptr) {
							auto selected_owner_it = getTypesByNameMap().find(
								StringTable::getOrInternStringHandle(instantiated_name));
							if (selected_owner_it != getTypesByNameMap().end()) {
								selected_owner_declaration =
									declarationForTypeInfo(selected_owner_it->second);
							}
						}
						if (selected_owner_declaration == nullptr) {
							selected_owner_declaration =
								classTemplateDeclarationForExactName(
									StringTable::getOrInternStringHandle(type_name));
						}
						const StructDeclarationNode* current_instantiation_declaration = nullptr;
						auto classify_owner_as_current_instantiation =
							[&](TypeIndex current_owner_type_index,
								const StructDeclarationNode* current_owner_declaration) {
							if (!current_owner_type_index.is_valid()) {
								return false;
							}
							const TypeInfo* current_owner_type_info =
								tryGetTypeInfo(current_owner_type_index);
							if (current_owner_type_info == nullptr) {
								return false;
							}
							const StructDeclarationNode* current_pattern_declaration =
								patternDeclaration(current_owner_declaration);
							const bool arguments_match_current_instantiation =
								templateArgumentsMatchCurrentInstantiation(
									std::span<const TemplateTypeArg>(
										filled_template_args.data(),
										filled_template_args.size()),
									current_owner_type_info);
							const StringHandle selected_owner_name =
								StringTable::getOrInternStringHandle(type_name);
							std::string_view current_injected_class_name =
								current_owner_declaration != nullptr
									? StringTable::getStringView(
										current_owner_declaration->semantic_name())
									: std::string_view{};
							if (size_t scope = current_injected_class_name.rfind("::");
								scope != std::string_view::npos) {
								current_injected_class_name.remove_prefix(scope + 2);
							}
							const bool names_active_injected_class =
								type_name.find("::") == std::string_view::npos &&
								selected_owner_name.isValid() &&
								StringTable::getStringView(selected_owner_name) ==
									current_injected_class_name;
							const StructDeclarationNode* selected_pattern_declaration =
								names_active_injected_class
									? current_pattern_declaration
									: patternDeclaration(selected_owner_declaration);
							if (selected_pattern_declaration !=
									current_pattern_declaration ||
								!arguments_match_current_instantiation) {
								return false;
							}
							owner_kind = TypeInfo::DependentQualifiedNameRecord::OwnerKind::CurrentInstantiation;
							owner_type_index = current_owner_type_info->registeredTypeIndex();
							current_instantiation_declaration = current_pattern_declaration;
							return true;
						};
						bool classified_current_instantiation = false;
						if (!member_function_context_stack_.empty()) {
							const MemberFunctionContext& member_ctx =
								member_function_context_stack_.back();
							classified_current_instantiation =
								classify_owner_as_current_instantiation(
									member_ctx.struct_type_index,
									member_ctx.struct_node);
						}
						if (!classified_current_instantiation &&
							!struct_parsing_context_stack_.empty()) {
							StringHandle active_struct_handle =
								StringTable::getOrInternStringHandle(
									struct_parsing_context_stack_.back().struct_name);
							if (auto active_struct_it = getTypesByNameMap().find(active_struct_handle);
								active_struct_it != getTypesByNameMap().end() &&
								active_struct_it->second != nullptr) {
								classified_current_instantiation =
									classify_owner_as_current_instantiation(
										active_struct_it->second->registeredTypeIndex(),
										struct_parsing_context_stack_.back().struct_node);
							}
						}
						if (!owner_type_index.is_valid() && !instantiated_name.empty()) {
							auto owner_type_it = getTypesByNameMap().find(
								StringTable::getOrInternStringHandle(instantiated_name));
							if (owner_type_it != getTypesByNameMap().end() &&
								owner_type_it->second != nullptr) {
								owner_type_index = owner_type_it->second->registeredTypeIndex();
							}
						}
						if (!classified_current_instantiation && is_dependent_template_param) {
							owner_kind = TypeInfo::DependentQualifiedNameRecord::OwnerKind::TemplateParameter;
						} else if (!classified_current_instantiation &&
								   owner_kind == TypeInfo::DependentQualifiedNameRecord::OwnerKind::DependentInstantiation &&
								   has_dependent_args &&
								   (!struct_parsing_context_stack_.empty() || !member_function_context_stack_.empty())) {
							owner_kind = TypeInfo::DependentQualifiedNameRecord::OwnerKind::UnknownSpecialization;
						}
						if (auto typename_error =
								diagnoseMissingTypenameForDependentOwner(
									owner_kind,
									type_name_token,
									parsing_alias_type_id_ &&
										had_template_keyword &&
										dependent_member_template_args.has_value());
							typename_error.has_value()) {
							return *typename_error;
						}
						StringBuilder member_path_builder;
						if (qualified_type_name.starts_with(instantiated_name) &&
							qualified_type_name.size() > instantiated_name.size() + 2 &&
							qualified_type_name.substr(instantiated_name.size(), 2) == "::") {
							member_path_builder.append(qualified_type_name.substr(instantiated_name.size() + 2));
						} else if (!ns_qualified.empty() && ns_qualified != type_name &&
							ns_qualified.starts_with(type_name) &&
							ns_qualified.size() > type_name.size() + 2 &&
							ns_qualified.substr(type_name.size(), 2) == "::") {
							member_path_builder.append(ns_qualified.substr(type_name.size() + 2)).append("::");
							member_path_builder.append(member_name);
						} else {
							member_path_builder.append(member_name);
						}
						std::string_view dependent_member_path =
							member_path_builder.commit();
						TemplateParamNameViewVector dependent_member_components =
							splitDependentMemberPathComponents(dependent_member_path);
						TemplateVector<DependentMemberSegmentInfo, 4> all_segment_infos;
						// The member path may contain prefix components (e.g. "Node" in
						// "Node::Apply<1 args>") that appear before the terminal member
						// whose template args we just parsed.  Without padding, those
						// prefix components would receive the terminal member's template
						// args in makeDependentQualifiedNameRecord.  Insert one null entry
						// per prefix component so the segment info indices stay aligned
						// with the path component indices.
						{
							const size_t total_components = dependent_member_components.size();
							const size_t suffix_count = 1u + nested_segment_infos.size();
							const size_t prefix_count =
								total_components > suffix_count ? total_components - suffix_count : 0u;
							for (size_t i = 0; i < prefix_count; ++i) {
								all_segment_infos.push_back({false, std::nullopt, std::nullopt});
							}
						}
						all_segment_infos.push_back({
							had_template_keyword,
							dependent_member_template_args,
							std::move(dependent_member_type_arg_syntax)});
						for (const DependentMemberSegmentInfo& seg : nested_segment_infos)
							all_segment_infos.push_back(seg);
						TypeInfo::DependentQualifiedNameRecord dependent_record =
							makeDependentQualifiedNameRecord(
								StringTable::getOrInternStringHandle(dependent_owner_name),
								owner_type_index,
								owner_kind,
								convertToTemplateArgInfo(*template_args),
								dependent_member_path,
								all_segment_infos);
						dependent_record.current_instantiation_declaration =
							current_instantiation_declaration;
						type_info.setDependentQualifiedName(std::move(dependent_record));
						std::optional<size_t> terminal_template_member_index;
						for (size_t i = 0; i < all_segment_infos.size(); ++i) {
							if (all_segment_infos[i].template_args.has_value()) {
								terminal_template_member_index = i;
							}
						}
						if (terminal_template_member_index.has_value() &&
							*terminal_template_member_index < dependent_member_components.size()) {
							StringBuilder terminal_template_name_builder;
							terminal_template_name_builder.append(type_name);
							for (size_t i = 0; i <= *terminal_template_member_index; ++i) {
								terminal_template_name_builder.append("::");
								terminal_template_name_builder.append(
									dependent_member_components[i]);
							}
							type_info.setTemplateInstantiationInfo(
								QualifiedIdentifier::fromQualifiedName(
									terminal_template_name_builder.commit(),
									gSymbolTable.get_current_namespace_handle()),
								*all_segment_infos[*terminal_template_member_index].template_args,
								TemplateDeclId{});
						} else if (dependent_member_template_base.has_value() && dependent_member_template_args.has_value()) {
							type_info.setTemplateInstantiationInfo(
								QualifiedIdentifier::fromQualifiedName(
									StringTable::getStringView(*dependent_member_template_base),
									gSymbolTable.get_current_namespace_handle()),
								*dependent_member_template_args,
								TemplateDeclId{});
						}
						size_t sep_pos = qualified_type_name.rfind("::");
						if (sep_pos != std::string_view::npos) {
							StringHandle base_handle = StringTable::getOrInternStringHandle(qualified_type_name.substr(0, sep_pos));
							auto base_type_it = getTypesByNameMap().find(base_handle);
							// Keep the member-template metadata above when present; only fall back
							// to the owner placeholder's metadata for non-template member placeholders
							// such as `Owner<T>::value_type`.
							if (!type_info.isTemplateInstantiation() &&
								base_type_it != getTypesByNameMap().end() &&
								base_type_it->second->isTemplateInstantiation()) {
								type_info.setTemplateInstantiationInfo(
									base_type_it->second->base_template_,
									base_type_it->second->templateArgs(),
									publishedOwnerClassTemplatePrimary(*base_type_it->second));
							}
							if (base_type_it != getTypesByNameMap().end() && base_type_it->second->hasInstantiationContext()) {
								const auto* base_ctx = base_type_it->second->instantiationContext();
								type_info.setInstantiationContext(
									base_ctx->param_names,
									TemplateArgInfoVector(base_ctx->param_args()),
									base_ctx->parent);
							}
						}
						getTypesByNameMap()[type_name_handle] = &type_info;

						TypeSpecifierNode type_spec(
							type_info.type_index_.withCategory(TypeCategory::UserDefined),
							0,
							type_name_token,
							cv_qualifier,
							ReferenceQualifier::None);
						if (const TypeInfo::DependentQualifiedNameRecord* dependent_name =
								type_info.dependentQualifiedName();
							dependent_name != nullptr) {
							std::vector<TypeSpecifierNode> member_template_arg_syntax;
							bool can_stamp_member_templates = true;
							for (size_t member_index = 0;
								 member_index < dependent_name->member_chain.size();
								 ++member_index) {
								if (!dependent_name->member_chain[member_index].has_template_arguments) {
									continue;
								}
								if (member_index >= all_segment_infos.size() ||
									!all_segment_infos[member_index].type_arg_syntax.has_value()) {
									can_stamp_member_templates = false;
									break;
								}
								const std::vector<TypeSpecifierNode>& type_args =
									*all_segment_infos[member_index].type_arg_syntax;
								member_template_arg_syntax.insert(
									member_template_arg_syntax.end(),
									type_args.begin(),
									type_args.end());
							}
							if (can_stamp_member_templates) {
								tryStampDependentInstantiationMemberChain(
									type_spec,
									StringTable::getOrInternStringHandle(type_name),
									filled_template_args,
									template_arg_syntax_nodes,
									*dependent_name,
									member_template_arg_syntax);
							}
						}
						return ParseResult::success(emplace_node<TypeSpecifierNode>(type_spec));
					};

					if (has_dependent_args) {
						// Phase 4: Check for lazy nested type instantiation before lookup
						// If this is a nested type (e.g., outer_int::inner), try lazy instantiation
						StringHandle parent_name_handle = StringTable::getOrInternStringHandle(instantiated_name);
						StringHandle nested_name_handle = StringTable::getOrInternStringHandle(member_name);
						if (LazyNestedTypeRegistry::getInstance().needsInstantiation(parent_name_handle, nested_name_handle)) {
							auto inst_result = instantiateLazyNestedType(parent_name_handle, nested_name_handle);
							if (inst_result.has_value()) {
								FLASH_LOG(Templates, Trace, "Used lazy nested type instantiation for: ", qualified_type_name);
							}
						}

						// Phase 3: Check for lazy type alias evaluation before lookup
						// If this is a member type alias (e.g., remove_const_int::type), try lazy evaluation
						StringHandle class_name_handle = StringTable::getOrInternStringHandle(instantiated_name);
						StringHandle member_name_handle_alias = StringTable::getOrInternStringHandle(member_name);
						if (LazyTypeAliasRegistry::getInstance().needsEvaluation(class_name_handle, member_name_handle_alias)) {
							auto eval_result = evaluateLazyTypeAlias(class_name_handle, member_name_handle_alias);
							if (eval_result.has_value()) {
								FLASH_LOG(Templates, Trace, "Used lazy type alias evaluation for: ", qualified_type_name);
							}
						}

						auto qual_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(qualified_type_name));
						if (qual_type_it == getTypesByNameMap().end()) {
							// Keep any parsed member-template instantiation metadata alive until we
							// create the placeholder below; that placeholder must remember the member
							// template base (`Holder::Box`) rather than only the outer owner.
							std::optional<StringHandle> dependent_member_template_base;
							std::optional<TemplateArgInfoVector> dependent_member_template_args;
							std::optional<std::vector<TypeSpecifierNode>>
								dependent_member_type_arg_syntax;

							// Type not found
							// If there are template arguments, we need to parse them and include in the type name
							// BUT: Check if the member is actually a known template first.
							// This avoids misinterpreting comparison operators like `R1::num < R2::num>`
							// as template arguments for `num`.
							// EXCEPTION: If the 'template' keyword was present (e.g., ::template type<Args>),
							// then we MUST treat the member as a template regardless of registry lookup.
							if (has_template_args && !had_template_keyword) {
								// Check if the member is a known template before parsing < as template arguments.
								if (!findKnownQualifiedMemberTemplate(qualified_type_name, member_name)
										 .has_value()) {
									// Member is NOT a known template, so < is likely a comparison operator
									// Don't parse it as template arguments - create placeholder without template args
									FLASH_LOG_FORMAT(Templates, Trace,
													 "Member '{}' is not a known template - treating '<' as comparison operator, not template args",
													 member_name);
									has_template_args = false; // Reset flag to skip template arg parsing
								}
							}

							if (has_template_args) {
								// Parse template arguments for the member (e.g., type<_If, _Else>)
								std::vector<ASTNode> member_arg_nodes;
								auto member_template_args =
									parse_explicit_template_arguments(&member_arg_nodes);
								if (!member_template_args.has_value()) {
									return ParseResult::error("Failed to parse template arguments for dependent member template", type_name_token);
								}

								dependent_member_template_args = convertToTemplateArgInfo(*member_template_args);
								if (auto collected = collectTypeOnlyArgSpecifiers(member_arg_nodes);
									collected.has_value()) {
									dependent_member_type_arg_syntax = std::move(*collected);
								}
								StringBuilder member_template_builder;
								auto parent_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(instantiated_name));
								if (parent_type_it != getTypesByNameMap().end() && parent_type_it->second->isTemplateInstantiation()) {
									member_template_builder.append(parent_type_it->second->baseTemplateName());
								} else {
									member_template_builder.append(instantiated_name);
								}
								dependent_member_template_base = StringTable::getOrInternStringHandle(
									member_template_builder.append("::").append(member_name).commit());

								// Append template arguments to qualified_type_name
								// For dependent types, include argument count for better debugging
								StringBuilder extended_name_builder;
								qualified_type_name = extended_name_builder
														  .append(qualified_type_name)
														  .append("<")
														  .append(member_template_args->size())
														  .append(" args>")
														  .commit();
							}

							// Handle further nested type access after member template arguments
							// e.g., ::template rebind<_Tp>::other
							append_nested_qualified_type_chain();
							return create_dependent_qualified_type_placeholder(
								dependent_member_template_base,
								dependent_member_template_args,
								std::move(dependent_member_type_arg_syntax));
						}
						append_nested_qualified_type_chain();
						qual_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(qualified_type_name));
						if (qual_type_it == getTypesByNameMap().end()) {
							return create_dependent_qualified_type_placeholder(
								std::nullopt, std::nullopt, std::nullopt);
						}
					}

					// Look up the fully qualified type (e.g., "Traits_int::nested")
					if (auto resolved_type = tryResolveQualifiedType(qualified_type_name); resolved_type.has_value()) {
						return ParseResult::success(*resolved_type);
					}

					auto tryResolveQualifiedTypeFromParent = [&](std::string_view parent_name) -> std::optional<ASTNode> {
						StringHandle parent_handle = StringTable::getOrInternStringHandle(parent_name);
						StringHandle member_handle = StringTable::getOrInternStringHandle(member_name);
						if (LazyTypeAliasRegistry::getInstance().needsEvaluation(parent_handle, member_handle)) {
							evaluateLazyTypeAlias(parent_handle, member_handle);
						}
						if (std::optional<ASTNode> direct_type = tryResolveQualifiedType(buildQualifiedTypeName(parent_name));
							direct_type.has_value()) {
							return direct_type;
						}
						if (const TypeInfo* inherited_type = lookup_inherited_type_alias(parent_handle, member_handle);
							inherited_type != nullptr) {
							return buildResolvedTypeNode(*inherited_type);
						}
						return std::nullopt;
					};

					std::string_view user_provided_instantiation = get_instantiated_class_name(type_name, *template_args);
					std::string_view instantiation_with_defaults = get_instantiated_class_name(type_name, filled_template_args);
					std::array<std::string_view, 3> candidate_parent_names = {
						instantiated_name,
						instantiation_with_defaults,
						user_provided_instantiation
					};
					std::array<std::string_view, 3> previously_checked_parents{};
					size_t previously_checked_parent_count = 0;
					for (std::string_view candidate_parent_name : candidate_parent_names) {
						if (candidate_parent_name.empty()) {
							continue;
						}
						bool already_checked = false;
						for (size_t checked_index = 0; checked_index < previously_checked_parent_count; ++checked_index) {
							std::string_view previous_parent_name = previously_checked_parents[checked_index];
							if (previous_parent_name == candidate_parent_name) {
								already_checked = true;
								break;
							}
						}
						if (already_checked) {
							continue;
						}
						previously_checked_parents[previously_checked_parent_count++] = candidate_parent_name;
						if (auto resolved_type = tryResolveQualifiedTypeFromParent(candidate_parent_name); resolved_type.has_value()) {
							return ParseResult::success(*resolved_type);
						}
					}

					// Check if this is a member class template (e.g., Outer<int>::Inner<int>)
					if (has_template_args) {
						StringHandle member_template_name_handle = StringTable::getOrInternStringHandle(qualified_type_name);
						auto member_template_opt = gTemplateRegistry.lookupTemplate(StringTable::getStringView(member_template_name_handle));

						// Member templates are registered on the primary class template name (e.g., Outer::Inner),
						// while lookups here use the instantiated name (e.g., Outer$hash::Inner).
						// A selected partial specialization owns its own nested member templates, so prefer
						// the registered pattern owner before falling back to the primary outer template.
						auto parent_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(instantiated_name));
						if (!member_template_opt.has_value()) {
							auto pattern_name_opt = gTemplateRegistry.get_instantiation_pattern(
								StringTable::getOrInternStringHandle(instantiated_name));
							if (pattern_name_opt.has_value()) {
								StringBuilder pattern_member_builder;
								pattern_member_builder.append(*pattern_name_opt).append("::").append(member_name);
								member_template_name_handle = StringTable::getOrInternStringHandle(pattern_member_builder.commit());
								member_template_opt = gTemplateRegistry.lookupTemplate(StringTable::getStringView(member_template_name_handle));
							}
						}
						if (!member_template_opt.has_value()) {
							if (parent_type_it != getTypesByNameMap().end() && parent_type_it->second->isTemplateInstantiation()) {
								StringBuilder template_member_builder;
								std::string_view template_member_name = template_member_builder.append(parent_type_it->second->baseTemplateName())
																			.append("::")
																			.append(member_name)
																			.commit();
								member_template_name_handle = StringTable::getOrInternStringHandle(template_member_name);
								member_template_opt = gTemplateRegistry.lookupTemplate(StringTable::getStringView(member_template_name_handle));
							}
						}

						if (member_template_opt.has_value() && member_template_opt->is<TemplateClassDeclarationNode>()) {
							auto member_template_args = parse_explicit_template_arguments();
							if (!member_template_args.has_value()) {
								return ParseResult::error("Failed to parse template arguments for member class template", type_name_token);
							}

							if (parent_type_it != getTypesByNameMap().end()) {
								OuterTemplateBinding outer_binding =
									buildAccumulatedOuterTemplateBinding(
										parent_type_it->second,
										nullptr,
										StringHandle{});
								if (!outer_binding.param_names.empty()) {
									gTemplateRegistry.registerOuterTemplateBinding(member_template_name_handle, std::move(outer_binding));
								}
							}

							auto member_result = try_instantiate_class_template(member_template_name_handle.view(), *member_template_args, false);
							if (member_result.declaration) {
								registerAndNormalizeLateMaterializedTopLevelNode(*member_result.declaration);
							}
							std::string_view member_instantiated_name = member_result.name().isValid() ? member_result.name().view() :
								get_instantiated_class_name(member_template_name_handle.view(), *member_template_args);
							const TypeInfo* selected_member = member_result.typeInfo();
							if (!selected_member) {
								selected_member = findTypeByName(StringTable::getOrInternStringHandle(member_instantiated_name));
							}

							// Handle multi-level member template chains: Outer<4>::Middle<5>::Inner<6>
							// After resolving Middle<5>, continue resolving ::Inner<6> if present.
							while (peek() == "::"_tok) {
								SaveHandle chain_save = save_token_position();
								advance(); // consume '::'

								if (peek() == "template"_tok) {
									advance(); // consume disambiguating 'template'
								}

								if (!peek().is_identifier()) {
									restore_token_position(chain_save);
									break;
								}

								Token chain_member_tok = peek_info();
								advance(); // consume the member name

								if (peek() != "<"_tok) {
									// Not a template instantiation - restore and stop
									restore_token_position(chain_save);
									break;
								}

								// Look up the next member template using the base template name
								auto chain_parent_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(member_instantiated_name));
								if (chain_parent_it == getTypesByNameMap().end() || !chain_parent_it->second->isTemplateInstantiation()) {
									restore_token_position(chain_save);
									break;
								}

								// Reconstruct the full qualified base template name (e.g. "Outer::Middle")
								// using the namespace handle + identifier_handle from the type info.
								StringHandle chain_full_base_handle = gNamespaceRegistry.buildQualifiedIdentifier(
									chain_parent_it->second->sourceNamespace(),
									chain_parent_it->second->baseTemplateName());
								StringBuilder chain_template_name_builder;
								std::string_view chain_template_name = chain_template_name_builder
									.append(StringTable::getStringView(chain_full_base_handle))
									.append("::")
									.append(chain_member_tok.value())
									.commit();

								auto chain_template_opt = gTemplateRegistry.lookupTemplate(chain_template_name);
								if (!chain_template_opt.has_value() || !chain_template_opt->is<TemplateClassDeclarationNode>()) {
									restore_token_position(chain_save);
									break;
								}

								discard_saved_token(chain_save);

								// Register outer binding for the next level from the chain parent's accumulated
								// ancestor bindings plus the chain parent's own template params.
								// The instantiation context only contains the CURRENT level's params, so we
								// must also pull in whatever outer binding was used for the chain parent.
								StringHandle chain_template_handle = StringTable::getOrInternStringHandle(chain_template_name);
								{
									OuterTemplateBinding chain_outer_binding =
										buildAccumulatedOuterTemplateBinding(
											chain_parent_it->second,
											nullptr,
											chain_full_base_handle);
									if (!chain_outer_binding.param_names.empty()) {
										gTemplateRegistry.registerOuterTemplateBinding(chain_template_handle, std::move(chain_outer_binding));
									}
								}

								auto chain_template_args = parse_explicit_template_arguments();
								if (!chain_template_args.has_value()) {
									return ParseResult::error("Failed to parse template arguments for member class template", chain_member_tok);
								}

								auto chain_result = try_instantiate_class_template(chain_template_name, *chain_template_args, false);
								if (chain_result.declaration) {
									registerAndNormalizeLateMaterializedTopLevelNode(*chain_result.declaration);
								}
								member_instantiated_name = chain_result.name().isValid() ? chain_result.name().view() :
									get_instantiated_class_name(chain_template_name, *chain_template_args);
								selected_member = chain_result.typeInfo();
								if (!selected_member) {
									selected_member = findTypeByName(StringTable::getOrInternStringHandle(member_instantiated_name));
								}
							}

							// The instantiated member template body publishes its own
							// nested classes and member typedefs under the instantiated
							// name. Consume a trailing non-template member chain such as
							// `Outer<int>::Inner<int>::type` so the qualified type-id
							// resolves instead of leaving `::type` unparsed.
							while (peek() == "::"_tok) {
								SaveHandle trailing_save = save_token_position();
								advance(); // consume '::'
								if (peek() == "template"_tok) {
									advance(); // consume disambiguating 'template'
								}
								if (!peek().is_identifier()) {
									restore_token_position(trailing_save);
									break;
								}
								Token trailing_member_tok = peek_info();
								advance(); // consume the member name
								StringBuilder trailing_builder;
								std::string_view trailing_name = trailing_builder
									.append(member_instantiated_name)
									.append("::")
									.append(trailing_member_tok.value())
									.commit();
								auto trailing_it = getTypesByNameMap().find(
									StringTable::getOrInternStringHandle(trailing_name));
								if (trailing_it == getTypesByNameMap().end()) {
									restore_token_position(trailing_save);
									break;
								}
								discard_saved_token(trailing_save);
								member_instantiated_name = trailing_name;
								selected_member = trailing_it->second;
							}

							if (selected_member != nullptr) {
								// Resolve aliases the same way the ordinary qualified
								// type-id path does, so a member template-id qualifier
								// ending in a typedef yields the aliased type (with its
								// size and modifiers) instead of the alias entry itself.
								return ParseResult::success(buildResolvedTypeNode(*selected_member));
							}
							return ParseResult::error("Failed to resolve instantiated member class template type", type_name_token);
						}
					}

					// Check if this might be a member template alias (e.g., Template<int>::type<Args>)
					// member_name and has_template_args already declared above

					// Check if the next token is '<', indicating template arguments for the member
					if (has_template_args) {
						// Identity first on the instantiated owner spelling
						// (Outer$hash::Meter): resolveOwnerChainClassOwner maps
						// the specialization back to the primary's TemplateDeclId
						// via the injected pattern. Prefer the primary pattern
						// spelling (Outer::Meter) for materialization and outer
						// binding, matching the member class-template arm.
						StringHandle member_alias_name =
							StringTable::getOrInternStringHandle(qualified_type_name);
						auto member_alias_opt = findAliasTemplateBySpelling(qualified_type_name);
						auto parent_type_it = getTypesByNameMap().find(
							StringTable::getOrInternStringHandle(instantiated_name));
						if (parent_type_it != getTypesByNameMap().end() &&
							parent_type_it->second->isTemplateInstantiation()) {
							StringBuilder template_member_builder;
							std::string_view template_member_name =
								template_member_builder
									.append(parent_type_it->second->baseTemplateName())
									.append("::")
									.append(member_name)
									.commit();
							if (!member_alias_opt.has_value()) {
								member_alias_opt =
									findAliasTemplateBySpelling(template_member_name);
							}
							if (member_alias_opt.has_value()) {
								member_alias_name =
									StringTable::getOrInternStringHandle(template_member_name);
							}
						}

						// Fail-closed legacy fallbacks for partial-spec patterns
						// and inherited member aliases identity cannot answer yet.
						if (!member_alias_opt.has_value()) {
							auto pattern_name_opt = gTemplateRegistry.get_instantiation_pattern(
								StringTable::getOrInternStringHandle(instantiated_name));
							if (pattern_name_opt.has_value()) {
								StringBuilder pattern_builder;
								std::string_view pattern_member_alias_name =
									pattern_builder.append(*pattern_name_opt)
										.append("::")
										.append(member_name)
										.preview();
								member_alias_opt =
									gTemplateRegistry.lookup_alias_template(pattern_member_alias_name);
								if (member_alias_opt.has_value()) {
									member_alias_name =
										StringTable::getOrInternStringHandle(pattern_member_alias_name);
								}
								pattern_builder.reset();
							}
						}

						if (!member_alias_opt.has_value()) {
							std::string_view base_template_name = instantiated_name;
							while (!member_alias_opt.has_value() && !base_template_name.empty()) {
								size_t underscore_pos = base_template_name.find_last_of('_');
								if (underscore_pos == std::string_view::npos) {
									break;
								}

								base_template_name = base_template_name.substr(0, underscore_pos);
								if (base_template_name.empty()) {
									break;
								}

								StringBuilder base_builder;
								std::string_view base_member_alias_name =
									base_builder.append(base_template_name)
										.append("::")
										.append(member_name)
										.preview();
								member_alias_opt =
									gTemplateRegistry.lookup_alias_template(base_member_alias_name);
								if (member_alias_opt.has_value()) {
									member_alias_name =
										StringTable::getOrInternStringHandle(base_member_alias_name);
								}
								base_builder.reset();
							}
						}

						if (!member_alias_opt.has_value()) {
							std::string_view inherited_member_alias_name =
								lookup_inherited_member_template_name(
									StringTable::getOrInternStringHandle(instantiated_name),
									StringTable::getOrInternStringHandle(member_name),
									0);
							if (!inherited_member_alias_name.empty()) {
								member_alias_opt =
									gTemplateRegistry.lookup_alias_template(inherited_member_alias_name);
								if (member_alias_opt.has_value()) {
									member_alias_name =
										StringTable::getOrInternStringHandle(inherited_member_alias_name);
								}
							}
						}

						if (member_alias_opt.has_value()) {
							const TemplateAliasNode& alias_node = member_alias_opt->as<TemplateAliasNode>();

							// Parse template arguments for the member alias
							std::vector<ASTNode> member_template_arg_nodes;
							auto member_template_args = parse_explicit_template_arguments(
								alias_node.template_parameters(), &member_template_arg_nodes);
							if (!member_template_args.has_value()) {
								return ParseResult::error(
									std::string(
										StringBuilder()
											.append("Failed to parse template arguments for member template alias: ")
											.append(StringTable::getStringView(member_alias_name))
											.commit()),
									type_name_token);
							}
							const AliasTemplateArity arity = aliasTemplateArity(alias_node.template_parameters());
							if (!arity.accepts(member_template_args->size())) {
								return errorf(DiagnosticId::AliasTemplateArityMismatch, type_name_token,
									"Alias template '{}' expects {} to {} arguments, got {}",
									StringTable::getStringView(member_alias_name), arity.required,
									arity.fixed, member_template_args->size());
							}

							if (parent_type_it != getTypesByNameMap().end()) {
								OuterTemplateBinding outer_binding =
									buildAccumulatedOuterTemplateBinding(
										parent_type_it->second,
										nullptr,
										StringHandle{});
								if (!outer_binding.param_names.empty()) {
									gTemplateRegistry.registerOuterTemplateBinding(
										member_alias_name,
										std::move(outer_binding));
								}
							}

							// Prefer the shared alias-template materializer first: it knows how to
							// replay deferred member suffixes and merge enclosing class-template
							// bindings for aliases such as Owner<T>::Node::template Apply<U>.
							AliasTemplateMaterializationResult materialized_alias =
								materializeAliasTemplateInstantiation(
									StringTable::getStringView(member_alias_name),
									*member_template_args);
							if (materialized_alias.resolved_type_specifier.has_value() &&
								(materialized_alias.resolved_type_specifier->has_ordered_declarator() ||
								 materialized_alias.resolved_type_specifier->has_member_class() ||
								 materialized_alias.resolved_type_specifier->has_function_signature()) &&
								!typeSpecStillUsesDependentPlaceholder(*materialized_alias.resolved_type_specifier)) {
								return ParseResult::success(
									emplace_node<TypeSpecifierNode>(*materialized_alias.resolved_type_specifier));
							}
							if (materialized_alias.resolved_type_info != nullptr) {
								return ParseResult::success(emplace_node<TypeSpecifierNode>(
									resolveTypeInfoToTypeSpec(
										*materialized_alias.resolved_type_info,
										alias_node.target_type_node())));
							}

							// Instantiate the member template alias with the provided arguments
							TypeSpecifierNode instantiated_type = alias_node.target_type_node();
							if (std::optional<TemplateTypeArg> rebound_arg =
									tryRebindAliasTargetTemplateArg(alias_node, *member_template_args);
								rebound_arg.has_value()) {
								if (rebound_arg->is_value) {
									FLASH_LOG(Parser, Error, "Non-type template arguments not supported in member template aliases yet");
									return ParseResult::error("Non-type template arguments not supported in member template aliases", type_name_token);
								}
								instantiated_type = makeTypeSpecifierFromTemplateTypeArg(
									*rebound_arg,
									Token());
							} else if (const TypeInfo* materialized_member_alias_target =
									materializeInstantiatedMemberAliasTarget(
										instantiated_type,
										alias_node.template_parameters(),
										*member_template_args);
								materialized_member_alias_target != nullptr) {
								instantiated_type = resolveTypeInfoToTypeSpec(
									*materialized_member_alias_target,
									instantiated_type);
							} else {
								ASTNode substituted_member_alias_target = substituteTemplateParameters(
									ASTNode::emplace_node<TypeSpecifierNode>(alias_node.target_type_node()),
									alias_node.template_parameters(),
									*member_template_args);
								if (substituted_member_alias_target.is<TypeSpecifierNode>()) {
									instantiated_type =
										substituted_member_alias_target.as<TypeSpecifierNode>();
								}
							}
							if (instantiated_type.type_index().is_valid()) {
								if (TypeInfo* instantiated_type_info =
										tryGetTypeInfoMut(instantiated_type.type_index());
									instantiated_type_info != nullptr &&
									instantiated_type_info->isDependentMemberType() &&
									instantiated_type_info->hasDependentQualifiedName()) {
									TemplateParamNameVector merged_param_names;
									TemplateArgInfoVector merged_param_args;
									if (instantiated_type_info->hasInstantiationContext()) {
										const TypeInfo::InstantiationContext* existing_context =
											instantiated_type_info->instantiationContext();
										merged_param_names = existing_context->param_names;
										merged_param_args = existing_context->param_args();
									}
									const auto alias_arg_infos =
										convertToTemplateArgInfo(*member_template_args);
									const size_t alias_pair_count = std::min(
										alias_node.template_parameters().size(),
										alias_arg_infos.size());
									for (size_t i = 0; i < alias_pair_count; ++i) {
										const StringHandle alias_param_name =
											alias_node.template_parameters()[i].nameHandle();
										auto existing_name_it = std::find(
											merged_param_names.begin(),
											merged_param_names.end(),
											alias_param_name);
										if (existing_name_it == merged_param_names.end()) {
											merged_param_names.push_back(alias_param_name);
											merged_param_args.push_back(alias_arg_infos[i]);
										} else {
											const size_t existing_index =
												static_cast<size_t>(std::distance(
													merged_param_names.begin(),
													existing_name_it));
											merged_param_args[existing_index] = alias_arg_infos[i];
										}
									}
									if (!merged_param_names.empty() && !merged_param_args.empty()) {
										instantiated_type_info->setInstantiationContext(
											std::move(merged_param_names),
											std::move(merged_param_args),
											nullptr);
									}
								}
							}

							return ParseResult::success(emplace_node<TypeSpecifierNode>(instantiated_type));
						}
					}

					// If we're in a template body and the instantiated name is an incomplete instantiation,
					// this is likely a template-dependent nested type that can't be resolved yet.
					StringHandle inst_name_handle = StringTable::getOrInternStringHandle(instantiated_name);
					auto inst_type_it = getTypesByNameMap().find(inst_name_handle);
					bool inst_is_incomplete = inst_type_it != getTypesByNameMap().end() && inst_type_it->second->is_incomplete_instantiation_;
					if (parsing_template_depth_ > 0 && inst_is_incomplete) {
						// Create a placeholder UserDefined type for template-dependent nested types
						return ParseResult::success(emplace_node<TypeSpecifierNode>(
							TypeIndex{}.withCategory(TypeCategory::UserDefined), 0, type_name_token, cv_qualifier, ReferenceQualifier::None));
					}

					// During template definition parsing, unresolved nested members of an
					// instantiated template-id can still participate in deferred validity
					// checks ([temp.res], IFNDR cases). Preserve them as dependent-member
					// placeholders instead of producing an eager hard error.
					if (parsing_template_depth_ > 0 && isTemplateBodyWithActiveParameters()) {
						StringHandle qualified_handle = StringTable::getOrInternStringHandle(qualified_type_name);
						auto existing_it = getTypesByNameMap().find(qualified_handle);
						TypeIndex placeholder_index{};
						if (existing_it != getTypesByNameMap().end() && existing_it->second != nullptr) {
							placeholder_index = existing_it->second->registeredTypeIndex();
						} else {
							TypeInfo& placeholder_type = add_empty_type_entry();
							placeholder_type.fallback_size_bits_ = 0;
							placeholder_type.name_ = qualified_handle;
							placeholder_type.is_incomplete_instantiation_ = true;
							placeholder_type.placeholder_kind_ = DependentPlaceholderKind::DependentMemberType;
							getTypesByNameMap()[qualified_handle] = &placeholder_type;
							placeholder_index = placeholder_type.type_index_;
						}
						return ParseResult::success(emplace_node<TypeSpecifierNode>(
							placeholder_index.withCategory(TypeCategory::UserDefined),
							0,
							type_name_token,
							cv_qualifier,
							ReferenceQualifier::None));
					}

					// SFINAE: If we're in a substitution context and can't find the nested type,
					// this is a substitution failure, not a hard error
					if (!isHardUseLikeInstantiationMode()) {
						FLASH_LOG_FORMAT(Parser, Debug, "SFINAE: Substitution failure - unknown nested type: {}", qualified_type_name);
						// Return a placeholder type that will cause instantiation to fail
						// The caller (try_instantiate_single_template) will catch this and try the next overload
						StringBuilder error_builder;
						std::string_view error_msg = error_builder.append("SFINAE substitution failure: ").append(qualified_type_name).commit();
						return ParseResult::error(std::string(error_msg), type_name_token);
					}

					StringBuilder error_builder;
					std::string_view error_msg = error_builder.append("Unknown nested type: ").append(qualified_type_name).commit();
					return ParseResult::error(std::string(error_msg), type_name_token);
				}

				auto inst_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(instantiated_name));
				const StringHandle primary_template_handle =
					StringTable::getOrInternStringHandle(type_name);
				if (inst_type_it != getTypesByNameMap().end()) {
					const TypeInfo* existing_type = inst_type_it->second;
					if (existing_type->isStruct()) {
						// Return existing struct type
						const StructTypeInfo* struct_info = existing_type->getStructInfo();
						if (struct_info) {
							type_size = static_cast<int>(struct_info->sizeInBits().value);
						} else {
							type_size = 0;
						}
						auto type_spec = emplace_node<TypeSpecifierNode>(
							existing_type->type_index_.withCategory(TypeCategory::Struct),
							type_size,
							type_name_token,
							cv_qualifier,
							ReferenceQualifier::None);
						// This path follows an explicit template-argument list. A
						// simple-template-id such as Wrapper<long long> names that
						// specialization; it is not the bare injected-class-name of
						// the surrounding class template.
						tryStampTypeOnlyClassTemplateSpecialization(
							type_spec.as<TypeSpecifierNode>(),
							primary_template_handle,
							filled_template_args,
							template_arg_syntax_nodes);
						tryStampTypeParamOwnedMemberTemplateId(
							type_spec.as<TypeSpecifierNode>(),
							type_name,
							template_arg_syntax_nodes,
							nullptr);
						return ParseResult::success(type_spec);
					} else {
						// Return existing placeholder (UserDefined) - don't create duplicates
						auto type_spec = emplace_node<TypeSpecifierNode>(
							existing_type->registeredTypeIndex().withCategory(existing_type->typeEnum()),
							0,
							type_name_token,
							cv_qualifier,
							ReferenceQualifier::None);
						tryStampTypeOnlyClassTemplateSpecialization(
							type_spec.as<TypeSpecifierNode>(),
							primary_template_handle,
							filled_template_args,
							template_arg_syntax_nodes);
						tryStampTypeParamOwnedMemberTemplateId(
							type_spec.as<TypeSpecifierNode>(),
							type_name,
							template_arg_syntax_nodes,
							nullptr);
						return ParseResult::success(type_spec);
					}
				}

				// If type not found and we have dependent template args, create a placeholder type
				// with the full instantiated name (e.g., "is_function__Tp" instead of "is_function")
				// This preserves the dependent type information for use in nested template instantiations
				if (has_dependent_args) {
					FLASH_LOG_FORMAT(Templates, Trace, "Creating dependent template placeholder for '{}'", instantiated_name);
					auto type_idx = StringTable::getOrInternStringHandle(instantiated_name);
					TypeInfo& type_info = add_empty_type_entry();
					type_info.fallback_size_bits_ = 0; // Unknown size for dependent type
					type_info.name_ = type_idx;
					getTypesByNameMap()[type_idx] = &type_info;

					// Set template instantiation metadata so isTemplateInstantiation() returns true
					// This is needed for deferred alias template detection
					// Keep the explicit argument list for replay. A dependent sibling
					// does not prevent binding a concrete value to its primary parameter.
					TemplateArgInfoVector template_args_info;
					TemplateParamNameVector placeholder_param_names;
					if (template_opt.has_value() && template_opt->is<TemplateClassDeclarationNode>()) {
						const auto& parameters = template_opt->as<TemplateClassDeclarationNode>().template_parameters();
						template_args_info = collectBoundClassArguments(parameters, *template_args);
						const size_t count = std::min(parameters.size(), template_args->size());
						placeholder_param_names.reserve(count);
						for (size_t i = 0; i < count; ++i) {
							placeholder_param_names.push_back(parameters[i].nameHandle());
						}
					} else {
						template_args_info = convertToTemplateArgInfo(*template_args);
					}
					type_info.setTemplateInstantiationInfo(
						QualifiedIdentifier::fromQualifiedName(type_name, gSymbolTable.get_current_namespace_handle()),
						template_args_info, publishedPrimaryId(template_opt));
					type_info.setInstantiationContext(
						std::move(placeholder_param_names),
						template_args_info,
						nullptr);
					FLASH_LOG_FORMAT(Templates, Trace, "Set template instantiation metadata for dependent placeholder: base='{}', args={}",
									 type_name, template_args_info.size());

					auto type_spec = emplace_node<TypeSpecifierNode>(
						type_info.type_index_.withCategory(TypeCategory::UserDefined),
						0,
						type_name_token,
						cv_qualifier,
						ReferenceQualifier::None);
					tryStampTypeOnlyClassTemplateSpecialization(
						type_spec.as<TypeSpecifierNode>(),
						primary_template_handle,
						filled_template_args,
						template_arg_syntax_nodes);
					tryStampTypeParamOwnedMemberTemplateId(
						type_spec.as<TypeSpecifierNode>(),
						type_name,
						template_arg_syntax_nodes,
						nullptr);
					return ParseResult::success(type_spec);
				}
				// If type not found, fall through to error handling below
			}
		}

		// Check if this is a template with all default parameters (e.g., Container instead of Container<>)
		auto template_opt = findClassTemplatePatternBySpelling(type_name);
		if (template_opt.has_value() && template_opt->is<TemplateClassDeclarationNode>()) {
			const auto& template_class = template_opt->as<TemplateClassDeclarationNode>();
			const auto& template_params = template_class.template_parameters();

			// Check if all parameters have defaults (C++ allows naming such a
			// template without an argument list). Parameters without defaults,
			// unknown parameter nodes, and empty parameter lists must not be
			// treated as "all defaulted" — that used to instantiate class
			// templates such as Selector<Tp, bool = ..., bool = ...> with 0 args.
			bool all_have_defaults = !template_params.empty();
			for (const auto& param_node : template_params) {
				const TemplateParameterNode* param = tryGetTemplateParameterNode(param_node);
				if (param == nullptr || !param->has_default()) {
					all_have_defaults = false;
					break;
				}
			}

			if (all_have_defaults) {
				// Instantiate with empty args - defaults will be filled in
				std::vector<TemplateTypeArg> empty_args;
				auto default_result = try_instantiate_class_template(type_name, empty_args, false);
				if (const TypeInfo* struct_type_info = default_result.typeInfo(); struct_type_info != nullptr && struct_type_info->isStruct()) {
					const StructTypeInfo* struct_info = struct_type_info->getStructInfo();

					if (struct_info) {
						type_size = static_cast<int>(struct_info->sizeInBits().value);
					} else {
						type_size = 0;
					}
					auto type_spec = emplace_node<TypeSpecifierNode>(
						struct_type_info->type_index_.withCategory(TypeCategory::Struct),
						type_size,
						type_name_token,
						cv_qualifier,
						ReferenceQualifier::None);
					bindInjectedClassIdentity(
						type_spec.as<TypeSpecifierNode>(),
						*struct_type_info);
					return ParseResult::success(type_spec);
				}
			}
		}

		// Check if the identifier is a template parameter (e.g., _Tp in template<typename _Tp>)
		// This must be checked BEFORE looking up in getTypesByNameMap() to handle patterns like:
		// __has_trivial_destructor(_Tp) where _Tp is a template parameter
		// IMPORTANT: Skip this check during SoftProbe mode, because in that case
		// the template parameters have been substituted with concrete types in getTypesByNameMap(), and we
		// should use the substituted types instead of creating dependent type placeholders.
		StringHandle type_name_handle = StringTable::getOrInternStringHandle(type_name);
		bool names_active_template_param = false;
		for (const auto& param_name : currentTemplateParamNames()) {
			if (param_name == type_name_handle) {
				names_active_template_param = true;
				break;
			}
		}
		const bool should_preserve_dependent_qualified_template_param =
			names_active_template_param && peek() == "::"_tok;
		if ((isTemplateBodyWithActiveParameters() ||
			 should_preserve_dependent_qualified_template_param) &&
			template_instantiation_mode_ != TemplateInstantiationMode::SoftProbe) {
			for (const auto& param_name : currentTemplateParamNames()) {
				if (param_name == type_name_handle) {
					if (peek() == "::"_tok) {
						StringBuilder dependent_type_builder;
						dependent_type_builder.append(type_name);
						Token nested_token = type_name_token;
						TypeInfo::DependentQualifiedNameRecord dependent_name_record;
						dependent_name_record.owner_kind =
							TypeInfo::DependentQualifiedNameRecord::OwnerKind::TemplateParameter;
						dependent_name_record.owner_name = type_name_handle;
						if (auto owner_it = getTypesByNameMap().find(type_name_handle);
							owner_it != getTypesByNameMap().end() &&
							owner_it->second != nullptr) {
							dependent_name_record.owner_type = owner_it->second->registeredTypeIndex();
						}
						std::vector<TypeSpecifierNode> member_template_arg_syntax;
						bool stamp_member_chain = true;

						while (peek() == "::"_tok) {
							advance();
							bool has_template_keyword = false;
							if (peek() == "template"_tok) {
								advance();
								has_template_keyword = true;
							}
							if (!peek().is_identifier()) {
								return ParseResult::error("Expected identifier after '::'", peek_info());
							}

							nested_token = peek_info();
							advance();
							dependent_type_builder.append("::").append(nested_token.value());
							TypeInfo::DependentQualifiedNameRecord::Member member_record;
							member_record.name = nested_token.handle();
							member_record.has_template_keyword = has_template_keyword;
							if (peek() == "<"_tok) {
								std::vector<ASTNode> argument_syntax_nodes;
								auto nested_template_args =
									parse_explicit_template_arguments(&argument_syntax_nodes);
								if (!nested_template_args.has_value()) {
									return ParseResult::error("Failed to parse template arguments for dependent nested type", nested_token);
								}
								member_record.template_arguments =
									TypeInfo::DependentQualifiedNameRecord::makeTemplateArgStorage(convertToTemplateArgInfo(*nested_template_args));
								member_record.has_template_arguments = true;
								if (!appendTypeOnlyArgSpecifiers(
										argument_syntax_nodes, member_template_arg_syntax)) {
									stamp_member_chain = false;
								}
								dependent_type_builder.append("<")
									.append(nested_template_args->size())
									.append(" args>");
							}
							dependent_name_record.member_chain.push_back(std::move(member_record));
						}

						std::string_view dependent_type_name = dependent_type_builder.commit();
						StringHandle dependent_type_handle =
							StringTable::getOrInternStringHandle(dependent_type_name);
						auto dependent_type_it = getTypesByNameMap().find(dependent_type_handle);
						TypeIndex dependent_type_idx;
						if (dependent_type_it == getTypesByNameMap().end()) {
							TypeInfo& placeholder_type = add_empty_type_entry();
							placeholder_type.fallback_size_bits_ = 0;
							placeholder_type.name_ = dependent_type_handle;
							placeholder_type.is_incomplete_instantiation_ = true;
							placeholder_type.placeholder_kind_ = DependentPlaceholderKind::DependentMemberType;
							placeholder_type.setDependentQualifiedName(dependent_name_record);
							getTypesByNameMap()[dependent_type_handle] = &placeholder_type;
							dependent_type_idx = placeholder_type.type_index_;
						} else {
							dependent_type_idx = dependent_type_it->second->type_index_;
							if (dependent_type_it->second != nullptr &&
								dependent_type_it->second->isDependentMemberType() &&
								!dependent_type_it->second->hasDependentQualifiedName()) {
								dependent_type_it->second->setDependentQualifiedName(dependent_name_record);
							}
						}

						TypeSpecifierNode dependent_type_spec(
							dependent_type_idx.withCategory(TypeCategory::UserDefined),
							0,
							nested_token,
							cv_qualifier,
							ReferenceQualifier::None);
						if (stamp_member_chain) {
							tryStampDependentMemberChain(
								dependent_type_spec,
								type_name_handle,
								dependent_name_record,
								member_template_arg_syntax);
						}
						return ParseResult::success(
							emplace_node<TypeSpecifierNode>(dependent_type_spec));
					}
					// This is a template parameter - create a dependent type placeholder
					// Look up the TypeInfo for this parameter (it should have been registered when
					// the template parameters were parsed)
					auto param_type_it = getTypesByNameMap().find(param_name);
					if (param_type_it != getTypesByNameMap().end()) {
						const TypeInfo* param_type_info = param_type_it->second;
						if (param_type_info != nullptr &&
							param_type_info->isTypeAlias() &&
							!typeIndexContainsDependentPlaceholder(param_type_info->registeredTypeIndex())) {
							TypeSpecifierNode outer_spec(
								param_type_info->registeredTypeIndex().withCategory(param_type_info->typeEnum()),
								param_type_info->sizeInBits(),
								type_name_token,
								cv_qualifier,
								ReferenceQualifier::None);
							TypeSpecifierNode concrete_type = resolveTypeInfoToTypeSpec(*param_type_info, outer_spec);
							concrete_type.set_template_parameter_identity(type_name_handle);
							stampActiveTemplateParameterDecl(concrete_type, type_name_handle);
							if (const int concrete_size_bits = getTypeSpecSizeBits(concrete_type); concrete_size_bits > 0) {
								concrete_type.set_size_in_bits(concrete_size_bits);
							}
							return ParseResult::success(emplace_node<TypeSpecifierNode>(concrete_type));
						}
						TypeIndex param_type_idx = param_type_info->type_index_;
						FLASH_LOG_FORMAT(Templates, Trace,
										 "parse_type_specifier: '{}' is a template parameter, returning dependent type at index {}",
										 type_name, param_type_idx);
						TypeSpecifierNode param_type(
							param_type_idx.withCategory(TypeCategory::UserDefined), 0, type_name_token, cv_qualifier, ReferenceQualifier::None);
						param_type.set_template_parameter_identity(type_name_handle);
						stampActiveTemplateParameterDecl(param_type, type_name_handle);
						return ParseResult::success(emplace_node<TypeSpecifierNode>(param_type));
					} else {
						// Template parameter not yet in getTypesByNameMap() - create a placeholder
						// This can happen when parsing the template parameter list itself
						FLASH_LOG_FORMAT(Templates, Trace,
										 "parse_type_specifier: '{}' is a template parameter (not yet registered), creating placeholder",
										 type_name);
						TypeInfo& type_info = add_empty_type_entry();
						type_info.fallback_size_bits_ = 0; // Unknown size for dependent type
						type_info.name_ = type_name_handle;
						type_info.is_incomplete_instantiation_ = true;
						type_info.placeholder_kind_ = DependentPlaceholderKind::DependentArgs;
						getTypesByNameMap()[type_name_handle] = &type_info;
						TypeSpecifierNode param_type(
							type_info.type_index_.withCategory(TypeCategory::UserDefined), 0, type_name_token, cv_qualifier, ReferenceQualifier::None);
						param_type.set_template_parameter_identity(type_name_handle);
						stampActiveTemplateParameterDecl(param_type, type_name_handle);
						return ParseResult::success(emplace_node<TypeSpecifierNode>(param_type));
					}
				}
			}
		}

		// Check if this is a registered struct type (considering current namespace context)
		// Before the global lookup, try struct-scoped type lookup in the enclosing class.
		// This covers both typedef/using aliases AND nested struct/union/class types.
		// It is needed because:
		//   1. Multiple template specializations (e.g., char_traits<char> and char_traits<wchar_t>)
		//      each define a member typedef with the same simple name (e.g., char_type). The first
		//      registration wins the unqualified key in getTypesByNameMap(); later specializations
		//      must be looked up by the qualified key "StructName::type_name".
		//   2. Nested struct/union/class types (e.g., a private `union _Arg { ... };`) are only
		//      registered under the qualified name "StructName::_Arg" and are invisible to the
		//      plain unqualified lookup performed by lookupTypeInCurrentContext.
		// Fix: a single pass over both context stacks resolves the qualified name for both cases.
		auto tryStructScopedType = [&]() -> const TypeInfo* {
			// Accept any non-placeholder qualified entry (typedefs and nested struct/union/class).
			auto tryName = [&](std::string_view struct_name) -> const TypeInfo* {
				if (struct_name.empty())
					return nullptr;
				StringBuilder sb;
				StringHandle qualified = StringTable::getOrInternStringHandle(
					sb.append(struct_name).append("::").append(type_name).commit());
				auto it = getTypesByNameMap().find(qualified);
				if (it == getTypesByNameMap().end())
					return nullptr;
				const TypeInfo* info = it->second;
				const bool is_active_dependent_alias =
					info->isTypeAlias() &&
					info->aliasTypeSpecifier() != nullptr &&
					(parsing_template_depth_ > 0 || hasActiveTemplateParameters());
				if (info->is_incomplete_instantiation_ &&
					!is_active_dependent_alias)
					return nullptr;
				return info;
			};
			// Innermost member function context takes priority
			for (auto it = member_function_context_stack_.rbegin();
				 it != member_function_context_stack_.rend(); ++it) {
				std::string_view sname = StringTable::getStringView(it->struct_name);
				if (const TypeInfo* found = tryName(sname))
					return found;
				// Also search base classes for inherited typedefs and nested types
				if (it->local_struct_info && !it->local_struct_info->base_classes.empty()) {
					const TypeInfo* inherited = lookup_inherited_type_alias(
						it->struct_name, type_name_handle);
					if (inherited)
						return inherited;
				}
			}
			// Then struct-parsing context stack
			for (auto it = struct_parsing_context_stack_.rbegin();
				 it != struct_parsing_context_stack_.rend(); ++it) {
				if (const TypeInfo* found = tryName(it->struct_name))
					return found;
				// Also search base classes for inherited typedefs and nested types
				if (it->local_struct_info && !it->local_struct_info->base_classes.empty()) {
					StringHandle struct_name_handle = it->local_struct_info->getName();
					const TypeInfo* inherited = lookup_inherited_type_alias(
						struct_name_handle, type_name_handle);
					if (inherited)
						return inherited;
				}
			}
			return nullptr;
		};

		const TypeInfo* struct_scoped = tryStructScopedType();
		const TypeInfo* type_info_ctx = struct_scoped ? struct_scoped : lookupTypeInCurrentContext(type_name_handle);

		// Resolve concrete `Alias::member` qualified names where `Alias` is itself a
		// typedef / type-alias for an instantiated type.  The direct lookup above can
		// only succeed when the literal key "Alias::member" is in the type map, but
		// member types of template instantiations are registered under the mangled
		// instantiation name (e.g. "S_char_::type"), NOT under the typedef name
		// ("X::type").
		//
		// Example that was broken:
		//   template<typename T> struct S { using type = T; };
		//   using X = S<char>;
		//   using T = X::type;   // was returning an empty/invalid type (size 0)
		//                        // should resolve to char
		//
		// Dependent qualified names (where `base_part` is a template parameter or a
		// dependent placeholder) are handled earlier in this function by the
		// template-parameter path (lines 1125–1228) and the dependent-placeholder
		// path (lines 1233–1308).  By the time we reach here, any remaining
		// `::` qualified name whose base is in the type map as a non-dependent
		// entry is safe to resolve via the alias-chain follower.
		constexpr size_t scope_resolution_len = std::string_view{"::"}.size();
		const size_t first_scope = type_name.find("::");
		bool failed_concrete_replay_member_lookup = false;
		if (first_scope != std::string_view::npos) {
			std::string_view base_part = type_name.substr(0, first_scope);
			std::string_view member_chain_str = type_name.substr(first_scope + scope_resolution_len);
			StringHandle base_handle = StringTable::getOrInternStringHandle(base_part);
			const TypeInfo* base_info = lookupTypeInCurrentContext(base_handle);
			if (base_info == nullptr) {
				base_info = findTypeByName(base_handle);
			}
			if (base_info != nullptr && !base_info->isDependentPlaceholder()) {
				const TypeInfo* lookup_owner_info = base_info;
				bool rebound_to_active_owner = false;
				if (const StructTypeInfo* base_struct_info =
						base_info->getStructInfo();
					base_struct_info != nullptr &&
					base_struct_info->declaration_node != nullptr) {
					const StructDeclarationNode* base_declaration =
						base_struct_info->declaration_node
								->injected_class_pattern_declaration() != nullptr
							? base_struct_info->declaration_node
								  ->injected_class_pattern_declaration()
							: base_struct_info->declaration_node;
					for (auto context_it =
							 struct_parsing_context_stack_.rbegin();
						 context_it != struct_parsing_context_stack_.rend();
						 ++context_it) {
						if (context_it->injected_class_pattern_node !=
								base_declaration ||
							context_it->local_struct_info == nullptr) {
							continue;
						}
						if (const TypeInfo* instantiated_owner_info =
								findTypeByName(
									context_it->local_struct_info->getName());
							instantiated_owner_info != nullptr) {
							lookup_owner_info = instantiated_owner_info;
						}
						rebound_to_active_owner = true;
						break;
					}
				}
				if (const TypeInfo* resolved_member = resolveBaseClassMemberTypeChain(
						StringTable::getStringView(lookup_owner_info->name()),
						buildQualifiedTypeMemberChain(member_chain_str))) {
					type_info_ctx = resolved_member;
				} else if (
					rebound_to_active_owner &&
					member_chain_str.find('<') == std::string_view::npos &&
					!lookup_owner_info->is_incomplete_instantiation_ &&
					!lookup_owner_info->isDependentPlaceholder()) {
					failed_concrete_replay_member_lookup = true;
				}
			}
		}

		if (failed_concrete_replay_member_lookup) {
			return ParseResult::error(
				std::string(
					StringBuilder()
						.append("Type member '")
						.append(type_name)
						.append("' was not found in the concrete replay owner")
						.commit()),
				type_name_token);
		}

		if (type_info_ctx && type_info_ctx->isStruct()) {
			// This is a struct type (or a typedef to a struct type)
			const TypeInfo* original_type_info = type_info_ctx; // Keep reference to original for checking ref qualifiers
			const TypeInfo* struct_type_info = type_info_ctx;
			const StructTypeInfo* struct_info = struct_type_info->getStructInfo();

			// If this is a typedef to a struct (no struct_info but has type_index pointing to the actual struct),
			// follow the type_index to get the actual struct TypeInfo
			if (!struct_info) {
				const TypeInfo& actual_struct = getTypeInfo(struct_type_info->type_index_);
				if (actual_struct.isStruct() && actual_struct.getStructInfo()) {
					struct_type_info = &actual_struct;
					struct_info = actual_struct.getStructInfo();
				}
			}

			if (struct_info) {
				type_size = static_cast<int>(struct_info->sizeInBits().value); // Convert bytes to bits
			} else {
				// Struct is being defined but not yet finalized (e.g., in member function parameters)
				// Use a placeholder size of 0 - it will be updated when the struct is finalized
				type_size = 0;
			}

			ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(
				original_type_info->registeredTypeIndex().withCategory(original_type_info->typeEnum()));
			diagnoseAmbiguousCallablePartialIfCompleteTypeRequired(resolved_alias);
			// Create the TypeSpecifierNode for the struct
			TypeIndex resolved_type_index = resolved_alias.type_index.is_valid()
												 ? resolved_alias.type_index
												 : struct_type_info->type_index_.withCategory(TypeCategory::Struct);
			auto type_spec_node = emplace_node<TypeSpecifierNode>(resolved_type_index, type_size, type_name_token,
				resolved_alias.cv_qualifier, ReferenceQualifier::None);
			bindInjectedClassIdentity(
				type_spec_node.as<TypeSpecifierNode>(),
				*original_type_info);
			if (resolved_alias.has_ordered_declarator) {
				type_spec_node.as<TypeSpecifierNode>().set_ordered_declarator(
					resolved_alias.ordered_declarator);
			} else {
				addAliasPointerLevels(resolved_alias, type_spec_node.as<TypeSpecifierNode>());
				if (resolved_alias.pointee_array_declarator) {
					type_spec_node.as<TypeSpecifierNode>().set_pointee_array_dimensions(
						resolved_alias.array_dimensions);
					type_spec_node.as<TypeSpecifierNode>().set_pointee_array_declarator(true);
				} else if (resolved_alias.isArray()) {
					type_spec_node.as<TypeSpecifierNode>().set_array_dimensions(
						resolved_alias.array_dimensions);
				}
				if (resolved_alias.has_unsized_outer_array_dimension) {
					type_spec_node.as<TypeSpecifierNode>().set_unsized_outer_array_dimension(true);
				}
			}
			if (resolved_alias.reference_qualifier != ReferenceQualifier::None) {
				type_spec_node.as<TypeSpecifierNode>().set_reference_qualifier(resolved_alias.reference_qualifier);
			}
			if (resolved_alias.function_signature.has_value()) {
				type_spec_node.as<TypeSpecifierNode>().set_function_signature(*resolved_alias.function_signature);
			}
			type_spec_node.as<TypeSpecifierNode>().addCvToDenotedType(cv_qualifier);
			return ParseResult::success(type_spec_node);
		}

		// Check if this is a registered enum type
		if (type_info_ctx && type_info_ctx->isEnum()) {
			// This is an enum type
			const TypeInfo* enum_type_info = type_info_ctx;
			const EnumTypeInfo* enum_info = enum_type_info->getEnumInfo();

			if (enum_info) {
				type_size = enum_info->sizeInBits().value;
			} else {
				// Enum is being defined but not yet finalized
				type_size = 32; // Default to int size
			}
			return ParseResult::success(emplace_node<TypeSpecifierNode>(
				enum_type_info->type_index_.withCategory(TypeCategory::Enum), type_size, type_name_token, cv_qualifier, ReferenceQualifier::None));
		}

		if (type_info_ctx == nullptr && qualifiedTypeNameDenotesNonType(type_name)) {
			return ParseResult::error("Qualified name denotes a non-type", last_qualified_token);
		}

		// Otherwise, treat as generic user-defined type or typedef
		// Look up the type_index if it's a registered type
		TypeIndex user_type_index{};
		TypeCategory resolved_type = TypeCategory::UserDefined;
		if (type_info_ctx) {
			user_type_index = type_info_ctx->registeredTypeIndex();
			ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(
				user_type_index.withCategory(type_info_ctx->typeEnum()));
			diagnoseAmbiguousCallablePartialIfCompleteTypeRequired(resolved_alias);
			// If this is a typedef (has a stored type and size, but is not a struct/enum), use the underlying type
			bool is_typedef = type_info_ctx->isTypeAlias() ||
							  (type_info_ctx->hasStoredSize() && !type_info_ctx->isStruct() && !type_info_ctx->isEnum());
			bool has_alias_type_shape = resolved_alias.pointer_depth != 0 ||
									resolved_alias.reference_qualifier != ReferenceQualifier::None ||
									resolved_alias.function_signature.has_value() ||
									resolved_alias.pointee_array_declarator ||
									resolved_alias.isArray();
			// Alias-applied pointer/reference/function metadata now comes from the alias chain.
			if (!is_typedef && has_alias_type_shape) {
				is_typedef = true;
			}
			if (is_typedef) {
				resolved_type = resolved_alias.typeEnum();
				type_size = static_cast<unsigned char>(type_info_ctx->sizeInBits().value);
				if (const int element_size_bits = resolvedAliasElementSizeBits(*type_info_ctx, resolved_alias); element_size_bits > 0) {
					type_size = element_size_bits;
				}
				TypeSpecifierNode alias_spec = makeTypeSpecifierFromResolvedAlias(resolved_alias, user_type_index.withCategory(resolved_type), type_size, type_name_token);
				alias_spec.addCvToDenotedType(cv_qualifier);
				return ParseResult::success(emplace_node<TypeSpecifierNode>(alias_spec));
			} else {
				// Not a typedef - might be a struct type without size set in TypeInfo
				// Look up actual size from struct info if available
				const TypeInfo& actual_type_info = getTypeInfo(user_type_index);
				if (actual_type_info.isStruct()) {
					const StructTypeInfo* struct_info = actual_type_info.getStructInfo();
					if (struct_info) {
						type_size = static_cast<int>(struct_info->sizeInBits().value);
					}
				}
			}
		}
		return ParseResult::success(emplace_node<TypeSpecifierNode>(
			user_type_index.withCategory(resolved_type), type_size, type_name_token, cv_qualifier, ReferenceQualifier::None));
	}

	std::string error_msg = "Unexpected token in type specifier";
	if (!peek().is_eof()) {
		error_msg += ": '";
		error_msg += peek_info().value();
		error_msg += "'";
	}
	return ParseResult::error(error_msg, peek().is_eof() ? Token() : peek_info());
}

ParseResult Parser::parse_decltype_specifier() {
	// Parse decltype(expr) or decltype(auto) or __typeof__(expr) type specifier
	// Example: decltype(x + y) result = x + y;
	// Example: decltype(auto) result = x + y;  // C++14 deduced return type
	// __typeof__ is a GCC extension that works like decltype

	ScopedTokenPosition saved_position(*this);

	// Consume 'decltype' or '__typeof__' keyword
	Token decltype_token = advance();
	std::string_view keyword = decltype_token.value();
	auto makeDependentDecltypeType = [&](const Token& source_token, const ASTNode* deferred_expr = nullptr) -> ASTNode {
		StringHandle dependent_name = StringTable::getOrInternStringHandle(
			StringBuilder()
				.append("__dependent_decltype_")
				.append(static_cast<int64_t>(getTypeInfoCount()))
				.commit());
		TypeInfo& type_info = add_empty_type_entry();
		type_info.fallback_size_bits_ = 0;
		type_info.name_ = dependent_name;
		type_info.is_incomplete_instantiation_ = true;
		type_info.placeholder_kind_ = DependentPlaceholderKind::DependentArgs;
		if (deferred_expr != nullptr) {
			type_info.setDeferredDecltypeExpression(*deferred_expr);
		}
		getTypesByNameMap()[dependent_name] = &type_info;
		return emplace_node<TypeSpecifierNode>(
			type_info.type_index_.withCategory(TypeCategory::UserDefined),
			0,
			source_token,
			CVQualifier::None,
			ReferenceQualifier::None);
	};
	auto tokenRangeMentionsActiveTemplateParam = [&](SaveHandle scan_start) {
		if (!isTemplateParameterTrackingActive()) {
			return false;
		}

		const auto& param_names = currentTemplateParamNames();
		auto isInParamNames = [&](StringHandle h) {
			return std::find(param_names.begin(), param_names.end(), h) != param_names.end();
		};

		auto typeSpecDependsOnActiveTemplateParam = [&](const TypeSpecifierNode& type_spec) {
			if (isInParamNames(type_spec.token().handle())) {
				return true;
			}
			const TypeInfo* type_info = tryGetTypeInfo(type_spec.type_index());
			if (!type_info) {
				return false;
			}
			if (type_info->isTemplatePlaceholder() ||
				type_info->isDependentPlaceholder() ||
				type_info->is_incomplete_instantiation_) {
				return true;
			}
			const TypeSpecifierNode* alias_type_spec = type_info->aliasTypeSpecifier();
			return alias_type_spec && isInParamNames(alias_type_spec->token().handle());
		};

		// Returns true if the token is, or depends on, an active template parameter.
		// Covers both direct template-param names (e.g. `T`) and local symbols whose
		// declared type traces back to one (e.g. a function parameter of type `_Refwrap`
		// where `_Refwrap` is a template parameter).
		auto tokenDependsOnActiveTemplateParam = [&](const Token& token) {
			if (token.type() != Token::Type::Identifier) {
				return false;
			}
			if (isInParamNames(token.handle())) {
				return true;
			}
			std::optional<ASTNode> symbol = lookup_symbol(token.handle());
			const DeclarationNode* decl = symbol.has_value() ? get_decl_from_symbol(*symbol) : nullptr;
			return decl && typeSpecDependsOnActiveTemplateParam(decl->type_specifier_node());
		};

		SaveHandle resume_pos = save_token_position();
		restore_token_position(scan_start);
		int paren_depth = 1;
		bool mentions_active_template_param = false;
		while (!peek().is_eof() && paren_depth > 0) {
			const Token token = peek_info();
			if (tokenDependsOnActiveTemplateParam(token)) {
				mentions_active_template_param = true;
				break;
			}
			if (peek() == "("_tok) {
				paren_depth++;
			} else if (peek() == ")"_tok) {
				paren_depth--;
				if (paren_depth == 0) {
					break;
				}
			}
			advance();
		}
		restore_token_position(resume_pos);
		return mentions_active_template_param;
	};
	// Expect '('
	if (!consume("("_tok)) {
		return ParseResult::error(std::string("Expected '(' after '") + std::string(keyword) + "'", current_token_);
	}

	// C++14: Check for decltype(auto) - special case for deduced return types
	// decltype(auto) deduces the type preserving references and cv-qualifiers
	if (keyword == "decltype" && peek() == "auto"_tok) {
		advance(); // consume 'auto'
		if (!consume(")"_tok)) {
			return ParseResult::error("Expected ')' after 'decltype(auto)'", current_token_);
		}
		TypeSpecifierNode decltype_auto_type(TypeCategory::DeclTypeAuto, TypeQualifier::None, 0, decltype_token, CVQualifier::None);
		return saved_position.success(emplace_node<TypeSpecifierNode>(decltype_auto_type));
	}

	// Phase 3: Parse the expression with Decltype context for proper template disambiguation
	// In decltype context, < after qualified-id should strongly prefer template arguments over comparison
	SaveHandle expr_start_pos = save_token_position();
	// Track the last comma-operator operand: [dcl.type.decltype] takes the
	// result type from that operand, so its parenthesization is the one that
	// decides the reference rule.
	SaveHandle last_expr_start = save_token_position();
	bool last_expr_starts_with_paren = (peek() == "("_tok);
	bool decltype_operand_is_comma = false;
	ParseResult expr_result = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Decltype);
	if (expr_result.is_error()) {
		// If we're in a template context and the expression parsing fails (e.g., due to
		// unresolved function calls with dependent arguments), create a dependent type
		// placeholder instead of propagating the error. The actual function lookup
		// will happen during template instantiation when the dependent types are known.
		// Also recover on recursion depth errors (e.g. __niter_base's mutually-recursive
		// trailing return type) even in SFINAE context so the error doesn't cascade.
		bool is_recursion_error = expr_result.error_message().find("recursion depth") != std::string::npos ||
								  expr_result.error_message().find("recursion") != std::string::npos;
		bool should_recover = tokenRangeMentionsActiveTemplateParam(expr_start_pos) &&
							  (template_instantiation_mode_ != TemplateInstantiationMode::SoftProbe || is_recursion_error);
		if (should_recover) {
			FLASH_LOG(Templates, Trace, "Creating dependent type for failed decltype expression in template context");
			// Restore position to start of expression for reliable paren counting
			restore_token_position(expr_start_pos);
			// Skip to closing ')' to recover parsing - depth 1 for the opening decltype(
			int paren_depth = 1;
			while (!peek().is_eof() && paren_depth > 0) {
				if (peek() == "("_tok) {
					paren_depth++;
				} else if (peek() == ")"_tok) {
					paren_depth--;
					if (paren_depth == 0)
						break; // Don't consume the final ')'
				}
				advance();
			}
			// Consume the final ')'
			if (!consume(")"_tok)) {
				return ParseResult::error("Expected ')' after decltype expression", current_token_);
			}
			return saved_position.success(makeDependentDecltypeType(decltype_token));
		}
		discard_saved_token(expr_start_pos);
		return expr_result;
	}
	// Handle comma operator inside decltype: decltype(expr1, expr2, expr3)
	// The comma here is the C++ comma operator, not an argument separator.
	// The result type of decltype is the type of the last expression.
	while (peek() == ","_tok) {
		decltype_operand_is_comma = true;
		advance(); // consume ','
		SaveHandle comma_expr_pos = save_token_position();
		discard_saved_token(last_expr_start);
		last_expr_start = save_token_position();
		last_expr_starts_with_paren = (peek() == "("_tok);
		auto next_expr = parse_expression(DEFAULT_PRECEDENCE, ExpressionContext::Decltype);
		if (next_expr.is_error()) {
			// In template context, create dependent type and skip to closing paren.
			// Restore to position before the failed parse_expression to ensure
			// reliable paren depth counting (mirrors the first-expression recovery above).
			if (tokenRangeMentionsActiveTemplateParam(comma_expr_pos) &&
				template_instantiation_mode_ != TemplateInstantiationMode::SoftProbe) {
				restore_token_position(comma_expr_pos);
				int paren_depth = 1;
				while (!peek().is_eof() && paren_depth > 0) {
					if (peek() == "("_tok)
						paren_depth++;
					else if (peek() == ")"_tok) {
						paren_depth--;
						if (paren_depth == 0)
							break;
					}
					advance();
				}
				if (consume(")"_tok)) {
					return saved_position.success(makeDependentDecltypeType(decltype_token));
				}
			}
			discard_saved_token(comma_expr_pos);
			return next_expr;
		}
		discard_saved_token(comma_expr_pos);
		// Update the expression result to the last expression in the comma chain
		expr_result = std::move(next_expr);
	}

	const bool decltype_source_mentions_active_template_param =
		tokenRangeMentionsActiveTemplateParam(expr_start_pos);
	discard_saved_token(expr_start_pos);
	auto expressionRequiresDeferredDecltype =
		[](const ASTNode& expr_node) -> bool {
		if (!expr_node.is<ExpressionNode>()) {
			return false;
		}
		const ExpressionNode& expr = expr_node.as<ExpressionNode>();
		return std::visit(
			[](const auto& inner) -> bool {
				using T = std::decay_t<decltype(inner)>;
				if constexpr (std::is_same_v<T, CallExprNode>) {
					return inner.has_dependent_unqualified_lookup_record() ||
						inner.has_dependent_qualified_lookup_record() ||
						inner.has_parser_return_type_hint() ||
						inner.has_template_arguments();
				} else if constexpr (std::is_same_v<T, QualifiedIdentifierNode>) {
					return inner.hasDependentQualifiedName() ||
						inner.has_template_arguments();
				} else {
					return false;
				}
			},
			expr);
	};

	// Expect ')'
	if (!consume(")"_tok)) {
		return ParseResult::error("Expected ')' after decltype expression", current_token_);
	}

	const std::optional<ASTNode> decltype_expr = expr_result.node();
	if (!decltype_expr.has_value()) {
		throw InternalError("decltype expression parse succeeded without an AST node");
	}

	// Deduce the type from the expression. A bare function designator keeps its
	// function type here because `decltype` does not apply the
	// function-to-pointer conversion.
	std::optional<TypeSpecifierNode> type_spec_opt =
		FlashCpp::ParserFunctionTypeHelpers::tryGetBareFunctionDesignatorType(
			*decltype_expr);
	if (!type_spec_opt.has_value()) {
		// [dcl.type.decltype]: an unparenthesized class member access names the
		// declared type of the member, not the value-category-adjusted type of
		// the access expression. Suppress the value-category reference for that
		// shape; a parenthesized operand keeps the reference rule below.
		const bool unparenthesized_member_access =
			!last_expr_starts_with_paren && decltype_expr->is<ExpressionNode>() &&
			std::holds_alternative<MemberAccessNode>(decltype_expr->as<ExpressionNode>());
		const bool previous_suppression = suppress_member_access_value_category_;
		suppress_member_access_value_category_ = unparenthesized_member_access;
		ScopeGuard suppression_guard([this, previous_suppression]() {
			suppress_member_access_value_category_ = previous_suppression;
		});
		type_spec_opt = get_expression_type(*decltype_expr);
	}
	if (!type_spec_opt.has_value()) {
		// If we're in a template body/declaration and the expression is dependent,
		// create a dependent type placeholder that will be resolved during instantiation.
		// Check both parsing_template_depth_ > 0 and current_template_param_names_ since
		// some template contexts (like member function templates in structs) might not
		// set parsing_template_depth_ > 0 but will have template parameter names.
		if (decltype_source_mentions_active_template_param ||
			expressionRequiresDeferredDecltype(*decltype_expr)) {
			FLASH_LOG(Templates, Trace, "Creating dependent type for decltype expression in template context");
			return saved_position.success(
				makeDependentDecltypeType(
					decltype_token,
					&*decltype_expr));
		}
		return ParseResult::error("Could not deduce type from decltype expression", decltype_token);
	}

	// [dcl.type.decltype]: an unparenthesized id-expression or class member
	// access names the declared type. Every other operand, including a call,
	// an xvalue, and a comma expression, uses that operand's value category:
	// an lvalue is T& and an xvalue is T&&.
	const bool names_declared_entity = !decltype_operand_is_comma && !last_expr_starts_with_paren &&
		decltype_expr->is<ExpressionNode>() &&
		(std::holds_alternative<IdentifierNode>(decltype_expr->as<ExpressionNode>()) ||
			std::holds_alternative<QualifiedIdentifierNode>(decltype_expr->as<ExpressionNode>()) ||
			std::holds_alternative<MemberAccessNode>(decltype_expr->as<ExpressionNode>()));
	if (!names_declared_entity) {
		// Boundary 4: semantic analysis owns the value category of every
		// expression operand. The parser marker is no longer read here.
		ReferenceQualifier category = ReferenceQualifier::None;
		if (decltype_expr->is<ExpressionNode>()) {
			switch (semantic_analysis_.parserSemanticServices().getExpressionValueCategory(*decltype_expr)) {
				case ValueCategory::LValue:
					category = ReferenceQualifier::LValueReference;
					break;
				case ValueCategory::XValue:
					category = ReferenceQualifier::RValueReference;
					break;
				case ValueCategory::PRValue:
					category = ReferenceQualifier::None;
					break;
				default:
					throw InternalError("Unexpected semantic value category in decltype");
			}
		} else {
			throw InternalError("decltype value category requires an expression operand");
		}
		if (category != ReferenceQualifier::None) {
			attachExpressionValueCategory(*type_spec_opt, category);
		}
	}
	discard_saved_token(last_expr_start);

	// Publish the nominal identity a deduced record or enum type already has, so
	// every consumer of this specifier - the canonical type table in particular -
	// reads the EntityId instead of a spelling-shaped type index. This is the one
	// place the deduced type is materialized; the copy emplaced below carries the
	// stamp. A class whose entity is not published yet simply leaves it unset, and
	// a later publication re-stamps on the consumer side.
	tryBindPublishedTypeEntity(*type_spec_opt);

	// Return the deduced type specifier
	return saved_position.success(emplace_node<TypeSpecifierNode>(*type_spec_opt));
}

void Parser::bindInjectedClassIdentity(
	TypeSpecifierNode& type_spec,
	const TypeInfo& looked_up_type) const {
	if (looked_up_type.isTypeAlias()) {
		return;
	}
	const StructTypeInfo* looked_up_struct = looked_up_type.getStructInfo();
	if (looked_up_struct == nullptr && looked_up_type.type_index_.is_valid()) {
		const TypeInfo* referred_type = tryGetTypeInfo(looked_up_type.type_index_);
		if (referred_type != nullptr && referred_type->isStruct() &&
			referred_type->getStructInfo() != nullptr) {
			looked_up_struct = referred_type->getStructInfo();
		}
	}
	if (looked_up_struct == nullptr ||
		looked_up_struct->declaration_node == nullptr) {
		return;
	}
	const StructDeclarationNode* looked_up_declaration =
		looked_up_struct->declaration_node->injected_class_pattern_declaration() != nullptr
			? looked_up_struct->declaration_node->injected_class_pattern_declaration()
			: looked_up_struct->declaration_node;
	for (auto it = member_function_context_stack_.rbegin();
		 it != member_function_context_stack_.rend(); ++it) {
		const StructDeclarationNode* context_declaration =
			it->struct_node != nullptr &&
					it->struct_node->injected_class_pattern_declaration() != nullptr
				? it->struct_node->injected_class_pattern_declaration()
				: it->struct_node;
		if (context_declaration == looked_up_declaration) {
			type_spec.set_injected_class_declaration(looked_up_declaration);
			return;
		}
	}
	for (auto it = struct_parsing_context_stack_.rbegin();
		 it != struct_parsing_context_stack_.rend(); ++it) {
		const StructDeclarationNode* context_pattern_declaration =
			it->injected_class_pattern_node != nullptr
				? it->injected_class_pattern_node
				: it->struct_node;
		const StructDeclarationNode* context_lookup_declaration =
			it->injected_class_lookup_declaration != nullptr
				? it->injected_class_lookup_declaration
				: context_pattern_declaration;
		if (context_lookup_declaration == looked_up_declaration) {
			type_spec.set_injected_class_declaration(context_pattern_declaration);
			return;
		}
	}
}

void Parser::tryStampTypeOnlyClassTemplateSpecialization(
	TypeSpecifierNode& type_spec,
	StringHandle primary_template_name,
	std::span<const TemplateTypeArg> filled_args,
	std::span<const ASTNode> argument_syntax_nodes) {
	auto collected = collectClassTemplateArgSpecs(
		findPrimaryClassTemplateForStamping(primary_template_name),
		filled_args,
		argument_syntax_nodes,
		type_spec.token(),
		active_template_decl_id_,
		std::span<const StringHandle>(
			current_template_params_.names.data(), current_template_params_.names.size()),
		std::span<const TemplateParameterKind>(
			current_template_params_.kinds.data(), current_template_params_.kinds.size()),
		std::span<const PublishedTemplateParameterBinding>(
			current_template_params_.published_bindings.data(),
			current_template_params_.published_bindings.size()));
	if (!collected.has_value()) {
		return;
	}
	applyCollectedClassTemplateArgSpecs(type_spec, std::move(*collected));
}

void Parser::stampDependentMemberChainFromQualifier(
	TypeSpecifierNode& type_spec,
	TypeId qualifier,
	OwnerId member_alias_owner,
	const TypeInfo::DependentQualifiedNameRecord& record,
	std::span<const TypeSpecifierNode> member_template_arg_syntax) {
	if (record.member_chain.empty()) {
		return;
	}
	for (const TypeInfo::DependentQualifiedNameRecord::Member& member : record.member_chain) {
		if (!member.name.isValid()) {
			throw InternalError("stamp dependent name: invalid member identifier");
		}
	}
	FrontendContext& front_end = requireFrontendContext();
	CanonicalTypeTable& table = front_end.canonicalTypes();
	size_t member_template_arg_offset = 0;
	for (size_t member_index = 0; member_index < record.member_chain.size(); ++member_index) {
		const TypeInfo::DependentQualifiedNameRecord::Member& member =
			record.member_chain[member_index];
		const std::string_view member_name = StringTable::getStringView(member.name);
		if (!member.has_template_arguments) {
			// ::template without <> is only a parse disambiguator.
			qualifier = table.dependentName(qualifier, member_name);
			continue;
		}
		const size_t member_template_arg_count = member.template_arguments.size();
		if (member_template_arg_offset > member_template_arg_syntax.size() ||
			member_template_arg_count >
			member_template_arg_syntax.size() - member_template_arg_offset) {
			return;
		}
		const std::span<const TypeSpecifierNode> arg_specs =
			member_template_arg_syntax.subspan(
				member_template_arg_offset, member_template_arg_count);
		member_template_arg_offset += member_template_arg_count;
		std::vector<TypeId> argument_ids;
		argument_ids.reserve(arg_specs.size());
		for (const TypeSpecifierNode& arg_spec : arg_specs) {
			if (arg_spec.is_pack_expansion()) {
				return;
			}
			const std::optional<TypeId> imported = tryImportSupportedCanonical(table, arg_spec);
			if (!imported.has_value()) {
				return;
			}
			argument_ids.push_back(*imported);
		}
		// Only the first member is a direct member of the qualifier's owner. A
		// published member alias there carries declaration identity so the
		// canonical resolver can auto-redirect the use; every later member (and
		// every type-parameter-owned chain) stays an unresolved template member.
		if (member_index == 0 && member_alias_owner) {
			const std::optional<TemplateDeclId> alias_decl =
				front_end.templateDecls().findPrimaryAliasTemplate(
					member_alias_owner, member.name);
			if (alias_decl.has_value()) {
				qualifier = table.dependentMemberAlias(qualifier, *alias_decl, argument_ids);
				continue;
			}
		}
		qualifier = table.dependentTemplateMember(qualifier, member_name, argument_ids);
	}
	if (member_template_arg_offset != member_template_arg_syntax.size()) {
		return;
	}
	type_spec.set_dependent_name_type(qualifier);
}

void Parser::stampPublishedFunctionTemplateParameters(TemplateFunctionDeclarationNode& template_decl) {
	stampFunctionTemplateOwnParameters(template_decl, template_decl.template_decl_id());
}

void Parser::tryStampDependentMemberChain(
	TypeSpecifierNode& type_spec,
	StringHandle owner_param_name,
	const TypeInfo::DependentQualifiedNameRecord& record,
	std::span<const TypeSpecifierNode> member_template_arg_syntax) {
	// No published primary class template yet (parameter-list parse, function
	// templates, or member templates under unpublished enclosing classes).
	// Stamping is a no-op there.
	if (!active_template_decl_id_) {
		return;
	}
	if (record.owner_kind !=
		TypeInfo::DependentQualifiedNameRecord::OwnerKind::TemplateParameter) {
		return;
	}
	if (!owner_param_name.isValid()) {
		throw InternalError("stamp dependent name: invalid owner parameter name");
	}
	const auto index = current_template_params_.indexOf(owner_param_name);
	if (!index.has_value()) {
		return;
	}
	// Names-only tracking leaves kinds empty and historically means Type.
	// When kinds are present, only type parameters root DependentName chains.
	const auto kind = currentTemplateParamKind(owner_param_name);
	if (kind.has_value() && *kind != TemplateParameterKind::Type) {
		return;
	}
	FrontendContext& front_end = requireFrontendContext();
	stampDependentMemberChainFromQualifier(
		type_spec,
		front_end.canonicalTypes().templateParameter(active_template_decl_id_, *index),
		OwnerId{},
		record,
		member_template_arg_syntax);
}

void Parser::tryStampDependentInstantiationMemberChain(
	TypeSpecifierNode& type_spec,
	StringHandle primary_template_name,
	std::span<const TemplateTypeArg> filled_args,
	std::span<const ASTNode> argument_syntax_nodes,
	const TypeInfo::DependentQualifiedNameRecord& record,
	std::span<const TypeSpecifierNode> member_template_arg_syntax) {
	if (record.owner_kind !=
			TypeInfo::DependentQualifiedNameRecord::OwnerKind::DependentInstantiation &&
		record.owner_kind !=
			TypeInfo::DependentQualifiedNameRecord::OwnerKind::CurrentInstantiation &&
		record.owner_kind !=
			TypeInfo::DependentQualifiedNameRecord::OwnerKind::UnknownSpecialization) {
		return;
	}
	auto collected = collectClassTemplateArgSpecs(
		findPrimaryClassTemplateForStamping(primary_template_name),
		filled_args,
		argument_syntax_nodes,
		type_spec.token(),
		active_template_decl_id_,
		std::span<const StringHandle>(
			current_template_params_.names.data(), current_template_params_.names.size()),
		std::span<const TemplateParameterKind>(
			current_template_params_.kinds.data(), current_template_params_.kinds.size()),
		std::span<const PublishedTemplateParameterBinding>(
			current_template_params_.published_bindings.data(),
			current_template_params_.published_bindings.size()));
	if (!collected.has_value()) {
		return;
	}
	FrontendContext& front_end = requireFrontendContext();
	CanonicalTypeTable& table = front_end.canonicalTypes();
	DependentExpressionTable& exprs = front_end.dependentExpressions();
	std::vector<CanonicalTemplateArgument> argument_ids;
	argument_ids.reserve(collected->args.size());
	size_t owner_index = 0;
	for (const auto& arg : collected->args) {
		if (const TypeSpecifierNode* type_arg = std::get_if<TypeSpecifierNode>(&arg)) {
			if (type_arg->is_pack_expansion()) {
				return;
			}
			const std::optional<TypeId> imported = tryImportSupportedCanonical(table, *type_arg);
			if (!imported.has_value()) {
				return;
			}
			argument_ids.push_back(CanonicalTemplateArgument::makeType(*imported));
			continue;
		}
		if (const TemplateDeclId* template_arg = std::get_if<TemplateDeclId>(&arg)) {
			const TypeId owner = owner_index < collected->template_arg_owners.size()
				? collected->template_arg_owners[owner_index] : TypeId{};
			++owner_index;
			argument_ids.push_back(CanonicalTemplateArgument::makeTemplate(*template_arg, owner));
			continue;
		}
		if (const SpecDependentTemplateArg* template_arg =
				std::get_if<SpecDependentTemplateArg>(&arg)) {
			argument_ids.push_back(CanonicalTemplateArgument::makeDependentTemplate(
				template_arg->template_decl,
				template_arg->parameter_index));
			continue;
		}
		if (const TypeId* value_id = std::get_if<TypeId>(&arg)) {
			argument_ids.push_back(CanonicalTemplateArgument::makeValue(*value_id));
			continue;
		}
		const ExprId expr_id = exprs.intern(std::get<ASTNode>(arg));
		if (!expr_id) {
			return;
		}
		argument_ids.push_back(CanonicalTemplateArgument::makeNonType(expr_id));
	}
	stampDependentMemberChainFromQualifier(
		type_spec,
		table.templateSpecialization(collected->primary, argument_ids),
		ownerIdFromTemplateDecl(collected->primary),
		record,
		member_template_arg_syntax);
}

void Parser::tryStampTypeParamOwnedMemberTemplateId(
	TypeSpecifierNode& type_spec,
	std::string_view qualified_name,
	std::span<const ASTNode> last_member_arg_nodes,
	const TypeInfo::DependentQualifiedNameRecord* trailing_members) {
	const size_t first_scope = qualified_name.find("::");
	if (first_scope == std::string_view::npos) {
		return;
	}
	StringHandle owner_param_name =
		StringTable::getOrInternStringHandle(qualified_name.substr(0, first_scope));
	const auto owner_index = current_template_params_.indexOf(owner_param_name);
	if (!owner_index.has_value()) {
		return;
	}
	const auto owner_kind = currentTemplateParamKind(owner_param_name);
	if (owner_kind.has_value() && *owner_kind != TemplateParameterKind::Type) {
		return;
	}
	auto last_args = collectTypeOnlyArgSpecifiers(last_member_arg_nodes);
	if (!last_args.has_value()) {
		return;
	}
	TemplateParamNameViewVector components =
		splitDependentMemberPathComponents(qualified_name.substr(first_scope + 2));
	if (components.empty()) {
		return;
	}
	if (trailing_members != nullptr) {
		for (const TypeInfo::DependentQualifiedNameRecord::Member& member :
			 trailing_members->member_chain) {
			if (member.has_template_arguments) {
				return;
			}
		}
	}
	TypeInfo::DependentQualifiedNameRecord stamp_record;
	stamp_record.owner_kind =
		TypeInfo::DependentQualifiedNameRecord::OwnerKind::TemplateParameter;
	stamp_record.owner_name = owner_param_name;
	std::vector<TypeSpecifierNode> member_template_arg_syntax;
	for (size_t index = 0; index < components.size(); ++index) {
		TypeInfo::DependentQualifiedNameRecord::Member member;
		member.name = StringTable::getOrInternStringHandle(components[index]);
		if (index + 1 == components.size()) {
			member.has_template_arguments = true;
			stamp_record.member_chain.push_back(std::move(member));
			member_template_arg_syntax.insert(
				member_template_arg_syntax.end(), last_args->begin(), last_args->end());
			continue;
		}
		stamp_record.member_chain.push_back(std::move(member));
	}
	if (trailing_members != nullptr) {
		for (const TypeInfo::DependentQualifiedNameRecord::Member& member :
			 trailing_members->member_chain) {
			stamp_record.member_chain.push_back(member);
		}
	}
	tryStampDependentMemberChain(
		type_spec, owner_param_name, stamp_record, member_template_arg_syntax);
}
