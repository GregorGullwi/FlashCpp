#pragma once

#include <deque>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "CanonicalTypeAdapter.h"
#include "InlineVector.h"
#include "NameMangling.h"
#include "TemplateEnvironment.h"
#include "TemplateRegistry_Types.h"

class Parser;

// The compact class-level deleted-special-member mask needs the owner's published
// canonical identity, not a source spelling. Fail closed (empty TypeId) when the
// struct has no own TypeInfo; callers must not guess identity from names.
inline TypeId canonicalOwnerTypeIdForStruct(CanonicalTypeTable& table, const StructTypeInfo& struct_info) {
	if (!struct_info.own_type_index_.has_value()) {
		return TypeId{};
	}
	const TypeInfo* owner_info = tryGetTypeInfo(*struct_info.own_type_index_);
	if (owner_info == nullptr) {
		return TypeId{};
	}
	const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, *owner_info);
	if (imported.status == CanonicalTypeImportStatus::Supported) {
		return imported.type;
	}
	// A template specialization's TypeInfo can still lack published arguments
	// while its pattern is parsed; the declaration carries the spelling-independent
	// template arguments, so use it as a second root before failing closed.
	if (struct_info.declaration_node != nullptr) {
		const CanonicalTypeImport from_declaration = importCanonicalClassSource(table, nullptr, struct_info.declaration_node);
		if (from_declaration.status == CanonicalTypeImportStatus::Supported) {
			return from_declaration.type;
		}
	}
	return TypeId{};
}

// A canonical decision is conclusive: either the grammar settled the arity, or
// the published owner and parameter identities reached the shape check. When
// canonical_decision is false the owner or the parameter has no published
// identity yet, so a caller may use a bounded legacy fallback but must not
// invent identity from spelling inside the canonical path.
struct DeletedSpecialClassification {
	DeletedConstructorFlags flags;
	bool canonical_decision;
};

// [class.copy.ctor] classifies a non-template constructor as a copy or move
// constructor only when its first parameter is a reference to the class itself;
// pointer and array declarators are ordinary constructors. Other deleted
// reference constructors stay in deleted_constructors so their parameter types
// participate in ranking instead of changing implicit special-member rules.
// The decision reads published canonical type identities only: an alias or
// qualified spelling of the owner imports to the same TypeId as the owner, and
// an alias to a different type stays an ordinary constructor. Names/tokens are
// never part of the decision. The extra-parameter rule lives in the shared
// canonical helper so no caller can forget it.
template <typename ParamContainer>
inline DeletedSpecialClassification classifyDeletedSpecialConstructor(
	CanonicalTypeTable& table, const ParamContainer& parameters, TypeId owner_type_id) {
	if (parameters.size() == 0) {
		return {DeletedConstructorFlags::Default, true};
	}
	const size_t minimum_parameter_count = computeMinRequiredArgs(parameters);
	if (minimum_parameter_count > 1) {
		return {DeletedConstructorFlags::None, true};
	}
	if (!owner_type_id) {
		return {DeletedConstructorFlags::None, false};
	}
	const ASTNode& parameter = parameters[0];
	if (!parameter.is<DeclarationNode>()) {
		return {DeletedConstructorFlags::None, true};
	}
	const TypeSpecifierNode& type_spec = parameter.as<DeclarationNode>().type_specifier_node();
	const std::optional<TypeId> imported =
		tryImportSupportedCanonicalWithClassFallback(table, type_spec, CanonicalTypeImportContext::FunctionParameter);
	if (!imported.has_value()) {
		return {DeletedConstructorFlags::None, false};
	}
	return {deletedSpecialKindFromCanonicalParameter(table, *imported, owner_type_id, minimum_parameter_count), true};
}

// Bounded fallback for template-pattern bodies whose canonical parameter shape is
// not published yet. Called only when classifyDeletedSpecialConstructor reported
// no canonical decision. The owner is recognized by its TypeInfo identity after
// alias resolution; spelling is only a legacy lookup key for patterns whose type
// index has not been registered. Never treat an alias to a different owner as a
// special constructor.
template <typename ParamContainer>
inline DeletedConstructorFlags legacyPatternDeletedSpecialKind(const ParamContainer& parameters,
	const TypeInfo* owner_info, std::string_view simple_name, std::string_view qualified_name) {
	if (parameters.empty() || !parameters[0].template is<DeclarationNode>() || computeMinRequiredArgs(parameters) != 1) {
		return DeletedConstructorFlags::None;
	}
	const TypeSpecifierNode& type_spec = parameters[0].template as<DeclarationNode>().type_specifier_node();
	if (type_spec.pointer_depth() != 0 || type_spec.is_array()) {
		return DeletedConstructorFlags::None;
	}
	const ResolvedAliasTypeInfo alias = resolveAliasTypeInfo(type_spec.type_index());
	const bool self_by_entity = owner_info != nullptr && alias.terminal_type_info == owner_info;
	const std::string_view spelling = type_spec.token().value();
	const bool self_by_lookup = !spelling.empty() && (spelling == simple_name || spelling == qualified_name);
	if (!self_by_entity && !self_by_lookup) {
		return DeletedConstructorFlags::None;
	}
	const bool is_rvalue = type_spec.is_rvalue_reference() || alias.reference_qualifier == ReferenceQualifier::RValueReference;
	const bool is_lvalue = type_spec.is_lvalue_reference() || alias.reference_qualifier == ReferenceQualifier::LValueReference;
	return is_rvalue ? DeletedConstructorFlags::Move : is_lvalue ? DeletedConstructorFlags::Copy : DeletedConstructorFlags::None;
}

struct SourceMemberStructInfoIndexMaps;

inline void copyConstructorDeclarationFlags(const ConstructorDeclarationNode& source, ConstructorDeclarationNode& target) {
	target.set_is_implicit(source.is_implicit());
	target.set_is_variadic(source.is_variadic());
	target.set_is_explicitly_defaulted(source.is_explicitly_defaulted());
	target.set_was_defaulted_on_first_declaration(source.was_defaulted_on_first_declaration());
	target.set_is_deleted(source.is_deleted());
	target.set_is_inline(source.is_inline());
	target.set_explicit(source.is_explicit());
	target.set_explicit_condition(source.explicit_condition());
	target.set_constexpr(source.is_constexpr());
}

void registerSourceMemberStructInfoIndex(
	SourceMemberStructInfoIndexMaps& index_maps,
	const ASTNode& source_member,
	size_t struct_info_index);

ASTNode rebindStaticMemberInitializerFunctionCalls(
	const ASTNode& node,
	const StructTypeInfo* struct_info,
	bool set_qualified_name);

// ---------------------------------------------------------------------------
// Structural-dependency helpers for TemplateTypeArg
// ---------------------------------------------------------------------------

/// Returns true when *any* argument in \p args is structurally dependent.
/// Accepts InlineVector via its implicit operator std::span<const TemplateTypeArg>.
inline bool anyTemplateArgIsStructurallyDependent(std::span<const TemplateTypeArg> args) {
	for (const TemplateTypeArg& arg : args) {
		if (templateArgIsStructurallyDependent(arg))
			return true;
	}
	return false;
}

inline TypeIndex canonicalizeConcreteTemplateArgumentTypeIndex(
	const TemplateTypeArg& arg) {
	if (templateArgIsStructurallyDependent(arg)) {
		return arg.type_index;
	}
	if (is_builtin_type(arg.category())) {
		return nativeTypeIndex(arg.category());
	}
	return FlashCpp::canonicalizeTemplateIdentityTypeIndex(arg.type_index);
}

namespace ParserExpressionDependency {

bool argsHaveDeferredTemplateDependency(
	const ChunkedVector<ASTNode>& args,
	const TemplateParamNameVector& current_template_param_names);

bool argTypesAreDeferredTemplateDependent(
	std::span<const TypeSpecifierNode> arg_types,
	const TemplateParamNameVector& current_template_param_names);

} // namespace ParserExpressionDependency

// ---------------------------------------------------------------------------

// Helper to build qualified name strings for template/member lookup
// Returns a StringHandle that can be passed to findTypeByName
inline StringHandle buildQualifiedName(std::string_view owner, std::string_view member) {
	return StringTable::getOrInternStringHandle(
		StringBuilder()
			.append(owner)
			.append("::")
			.append(member)
			.commit());
}

inline void normalizeSubstitutedTypeSpec(TypeSpecifierNode& type_spec) {
	const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(type_spec.type_index());
	if (resolved_alias.type_index.is_valid()) {
		type_spec.set_type_index(resolved_alias.type_index.withCategory(resolved_alias.typeEnum()));
	}
	type_spec.add_pointer_levels(static_cast<int>(resolved_alias.pointer_depth));
	if (type_spec.reference_qualifier() == ReferenceQualifier::None &&
		resolved_alias.reference_qualifier != ReferenceQualifier::None) {
		type_spec.set_reference_qualifier(resolved_alias.reference_qualifier);
	}
	if (!type_spec.has_function_signature() && resolved_alias.function_signature.has_value()) {
		type_spec.set_function_signature(*resolved_alias.function_signature);
	}
	if (!type_spec.has_member_class() && resolved_alias.has_member_class_owner()) {
		applyResolvedAliasMemberOwner(type_spec, resolved_alias);
	} else if (!type_spec.has_member_class() &&
		resolved_alias.member_class_name.has_value()) {
		type_spec.set_member_class_name(*resolved_alias.member_class_name);
	}
	if (!resolved_alias.array_dimensions.empty()) {
		const std::span<const size_t> type_dimensions = type_spec.array_dimensions();
		TemplateVector<size_t, 4> array_dimensions;
		array_dimensions.reserve(type_dimensions.size() + resolved_alias.array_dimensions.size());
		for (size_t dimension : type_dimensions) {
			array_dimensions.push_back(dimension);
		}
		for (size_t dimension : resolved_alias.array_dimensions) {
			array_dimensions.push_back(dimension);
		}
		type_spec.set_array_dimensions(array_dimensions);
	}
	if (const int resolved_size_bits = getTypeSpecSizeBits(type_spec); resolved_size_bits > 0) {
		type_spec.set_size_in_bits(resolved_size_bits);
	}
}

// Stamp already-materialized type arguments from their published primary and
// owned argument facts. Dependent pack syntax stays unpublished until expansion.
// Concrete non-type arguments are permitted only when the caller opts in: their
// identity is a canonical value, not a source spelling or a TypeIndex.
inline bool tryStampMaterializedClassTemplateType(TypeSpecifierNode& syntax, const TypeInfo& resolved, bool allow_value_arguments) {
	if (syntax.has_template_specialization() || !resolved.isTemplateInstantiation() || resolved.isDependentPlaceholder()) return false;
	const StructTypeInfo* record = resolved.getStructInfo();
	if (record == nullptr || record->declaration_node == nullptr) return false;
	const StructDeclarationNode* pattern = record->declaration_node->injected_class_pattern_declaration();
	if (pattern == nullptr || !pattern->has_template_decl_id()) return false;
	FrontendContext& context = requireFrontendContext();
	const auto owner = context.templateDecls().primaryClassTemplateOwner(pattern->template_decl_id());
	if (!owner.has_value()) return false;
	const bool template_owned_owner = isTemplateOwnedOwnerId(*owner);
	CanonicalTypeTransaction transaction(context.canonicalTypes());
	TypeId owner_specialization{};
	if (template_owned_owner) {
		const StructDeclarationNode* owner_declaration = record->declaration_node->enclosing_class();
		if (owner_declaration == nullptr) return false;
		const CanonicalTypeImport owner_import =
			importCanonicalClassDeclaration(context.canonicalTypes(), *owner_declaration);
		if (owner_import.status != CanonicalTypeImportStatus::Supported) return false;
		owner_specialization = owner_import.type;
	}
	std::vector<TypeSpecifierNode> arguments;
	std::vector<SpecTemplateArgKind> argument_kinds;
	std::vector<SpecNonTypeArgument> value_arguments;
	arguments.reserve(resolved.templateArgs().size());
	argument_kinds.reserve(resolved.templateArgs().size());
	for (const TypeInfo::TemplateArgInfo& argument : resolved.templateArgs()) {
		if (argument.is_pack || argument.is_template_template_arg || argument.dependent_name.isValid() || argument.dependent_expr().has_value()) return false;
		if (argument.is_value) {
			if (!allow_value_arguments) return false;
			const std::optional<TypeId> value_type = tryImportCanonicalTemplateArgInfoValue(context.canonicalTypes(), argument);
			if (!value_type.has_value()) return false;
			argument_kinds.push_back(SpecTemplateArgKind::Value);
			value_arguments.emplace_back(*value_type);
			continue;
		}
		auto type = makeTypeSpecifierFromTemplateArgInfo(argument, syntax.token());
		if (!type.has_value()) return false;
		tryBindPublishedTypeEntity(*type);
		if (!tryImportSupportedCanonical(context.canonicalTypes(), *type).has_value()) return false;
		argument_kinds.push_back(SpecTemplateArgKind::Type);
		arguments.push_back(std::move(*type));
	}
	if (value_arguments.empty()) {
		if (template_owned_owner) {
			syntax.set_member_template_specialization(pattern->template_decl_id(), owner_specialization, std::move(arguments));
		} else {
			syntax.set_template_specialization(pattern->template_decl_id(), std::move(arguments));
		}
	} else {
		syntax.set_template_specialization_mixed(pattern->template_decl_id(), std::move(argument_kinds),
			std::move(arguments), std::move(value_arguments), {}, {});
		if (template_owned_owner) {
			syntax.set_specialization_owner_type_id(owner_specialization);
		}
	}
	transaction.commit();
	return true;
}

// A dependent partial can keep the alias declaration's parameter spelling in an
// expression slot while its resolved TypeInfo already carries the concrete
// use-site value. Restamp only those slots from the published argument facts;
// every dependent or unpublished value makes the caller fail closed.
inline bool tryRestampPatternNonTypeArgsFromTypeInfo(TypeSpecifierNode& syntax, const TypeInfo& resolved) {
	if (!syntax.has_template_specialization() || syntax.is_alias_template_specialization()) return false;
	if (!resolved.isTemplateInstantiation()) return false;
	FrontendContext& context = requireFrontendContext();
	const auto primary_pattern = context.templateDecls().primaryClassTemplatePattern(syntax.specialization_template_decl());
	if (!primary_pattern.has_value() || !primary_pattern->is<TemplateClassDeclarationNode>()) return false;
	const auto registered = gTemplateRegistry.lookupTemplate(resolved.baseTemplateName());
	if (!registered.has_value() || !registered->is<TemplateClassDeclarationNode>()) return false;
	const TemplateClassDeclarationNode& primary = registered->as<TemplateClassDeclarationNode>();
	if (!primary.has_template_decl_id() || primary.template_decl_id() != syntax.specialization_template_decl()) return false;
	if (syntax.specialization_arg_count() != resolved.templateArgs().size()) return false;
	bool folded = false;
	std::vector<SpecTemplateArgKind> argument_kinds;
	std::vector<TypeSpecifierNode> arguments;
	std::vector<SpecNonTypeArgument> values;
	argument_kinds.reserve(syntax.specialization_arg_count());
	arguments.reserve(syntax.specialization_arg_count());
	values.reserve(syntax.specialization_arg_count());
	for (size_t index = 0; index < syntax.specialization_arg_count(); ++index) {
		if (syntax.specialization_arg_is_type(index)) {
			argument_kinds.push_back(SpecTemplateArgKind::Type);
			arguments.push_back(syntax.specialization_arg_type(index));
			continue;
		}
		if (syntax.specialization_arg_is_value(index)) {
			argument_kinds.push_back(SpecTemplateArgKind::Value);
			values.emplace_back(syntax.specialization_arg_value(index));
			continue;
		}
		if (syntax.specialization_arg_is_template(index) || syntax.specialization_arg_is_dependent_template(index)) return false;
		const TypeInfo::TemplateArgInfo& argument = resolved.templateArgs()[index];
		if (!argument.is_value || argument.dependent_name.isValid() || argument.dependent_expr().has_value()) return false;
		CanonicalTypeTransaction transaction(context.canonicalTypes());
		const auto value = tryImportCanonicalTemplateArgInfoValue(context.canonicalTypes(), argument);
		if (!value) {
			return false;
		}
		transaction.commit();
		argument_kinds.push_back(SpecTemplateArgKind::Value);
		values.emplace_back(*value);
		folded = true;
	}
	if (!folded) return false;
	const TemplateDeclId primary_id = syntax.specialization_template_decl();
	const std::optional<TypeId> owner = syntax.has_specialization_owner() ? syntax.specialization_owner_type_id() : std::optional<TypeId>{};
	syntax.set_template_specialization_mixed(primary_id, std::move(argument_kinds), std::move(arguments), std::move(values), {}, {});
	if (owner.has_value()) syntax.set_specialization_owner_type_id(*owner);
	return true;
}

inline int getSubstitutedTypeSizeBits(TypeIndex substituted_type_index) {
	const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(substituted_type_index);
	TypeIndex size_type_index = resolved_alias.type_index.is_valid()
		? resolved_alias.type_index.withCategory(resolved_alias.typeEnum())
		: substituted_type_index;
	if (resolved_alias.pointer_depth > 0 ||
		resolved_alias.reference_qualifier != ReferenceQualifier::None ||
		size_type_index.category() == TypeCategory::FunctionPointer ||
		size_type_index.category() == TypeCategory::MemberFunctionPointer ||
		size_type_index.category() == TypeCategory::MemberObjectPointer) {
		return 64;
	}

	if (size_type_index.is_valid()) {
		if (const StructTypeInfo* struct_info = tryGetStructTypeInfo(size_type_index)) {
			return static_cast<int>(toSizeT(struct_info->sizeInBytes()) * 8);
		}
		if (const TypeInfo* type_info = tryGetTypeInfo(size_type_index)) {
			if (type_info->hasStoredSize()) {
				return static_cast<int>(toSizeT(type_info->sizeInBytes()) * 8);
			}
		}
	}

	return get_type_size_bits(size_type_index.category());
}

template <typename ParamContainer, typename ArgContainer>
inline TypeIndex substituteTemplateParameterTypeIndex(
	TypeIndex original_type_index,
	const ParamContainer& template_params,
	const ArgContainer& template_args) {
	TypeIndex substituted_type_index = original_type_index;
	bool substituted = false;
	forEachNonPackTemplateParamArgBinding(
		template_params,
		template_args,
		[&](const TemplateParameterNode& param, const TemplateTypeArg& arg, size_t) {
			if (substituted ||
				param.kind() != TemplateParameterKind::Type ||
				!arg.isTypeArgument() ||
				original_type_index != param.registered_type_index() ||
				!FlashCpp::hasConcreteTemplateIdentity(arg.type_index)) {
				return;
			}
			substituted_type_index =
				canonicalizeConcreteTemplateArgumentTypeIndex(arg);
			substituted = true;
		});
	return substituted_type_index;
}

template <typename ParamContainer, typename ArgContainer>
inline const TemplateTypeArg* findTemplateArgByRegisteredTypeIndex(
	TypeIndex type_index,
	const ParamContainer& template_params,
	const ArgContainer& template_args) {
	const TemplateTypeArg* matched_arg = nullptr;
	forEachNonPackTemplateParamArgBinding(
		template_params,
		template_args,
		[&](const TemplateParameterNode& param, const TemplateTypeArg& arg, size_t) {
			if (matched_arg == nullptr &&
				param.kind() == TemplateParameterKind::Type &&
				type_index == param.registered_type_index()) {
				matched_arg = &arg;
			}
		});
	return matched_arg;
}

// The projection rebuilds every pointer level, including unannotated levels
// from resolved aliases. Extra annotations have no corresponding pointer.
// Exact type import preserves base cv, pointer levels and the outer reference.
// Template-template arguments import only the declaration, so reject modifiers.
inline bool templateTypeArgHasUnkeyableDeclarator(const TemplateTypeArg& argument) {
	const bool modified = argument.pointer_depth != 0 || argument.cv_qualifier != CVQualifier::None || argument.ref_qualifier != ReferenceQualifier::None;
	return argument.pointer_cv_qualifiers.size() > argument.pointer_depth || (modified && !argument.isTypeArgument()) ||
		argument.is_array || argument.has_unsized_outer_array_dimension || argument.pointee_array_declarator || !argument.ordered_declarator.empty() ||
		argument.member_pointer_kind != MemberPointerKind::None || argument.hasFunctionSignature();
}

inline std::optional<TypeId> tryImportCanonicalTemplateTypeArgument(CanonicalTypeTable& table, const TemplateTypeArg& argument) {
	if (!argument.isTypeArgument() || argument.is_pack) {
		return std::nullopt;
	}
	TypeSpecifierNode syntax = typeSpecifierFromTemplateTypeArgProjection(argument);
	syntax.set_type_index(canonicalizeConcreteTemplateArgumentTypeIndex(argument));
	tryBindPublishedTypeEntity(syntax);
	return tryImportSupportedCanonicalWithClassFallback(table, syntax, CanonicalTypeImportContext::Exact);
}

// Convert one integral argument to the declared destination of the resolved
// primary parameter. Substitution can hand an argument to a specialization
// whose destination differs from the source spelling; normalizing against the
// primary keeps source-expression identity separate from the converted value.
inline void normalizeClassIntegralArgument(TemplateTypeArg& argument, const TemplateParameterNode& parameter) {
	if (parameter.kind() != TemplateParameterKind::NonType || !parameter.has_type() ||
		!argument.is_value || argument.is_dependent ||
		argument.valueIdentity().kind != FlashCpp::NonTypeValueIdentityKind::Integral) {
		return;
	}
	const TypeSpecifierNode& target = parameter.type_specifier_node();
	if ((!is_integer_type(target.type()) && target.type() != TypeCategory::Bool) ||
		target.runtime_pointer_depth() != 0 || target.reference_qualifier() != ReferenceQualifier::None) {
		return;
	}
	const auto converted = normalizeIntegralImmediateValue(static_cast<uint64_t>(argument.value),
		target.type(), get_type_size_bits(target.type()));
	argument.setIntegralValue(static_cast<int64_t>(converted),
		target.type_index().is_valid() ? target.type_index() : nativeTypeIndex(target.type()));
}

// Instantiation-time normalization covers fixed parameters only. A pack's
// destination is its element type and its arguments were already converted by
// argument parsing; treating a flat index as the pack element would invalidate
// those published bindings.
inline void normalizeClassIntegralArguments(std::span<TemplateTypeArg> arguments,
	std::span<const TemplateParameterNode> parameters) {
	for (size_t index = 0; index < arguments.size() && index < parameters.size(); ++index) {
		if (parameters[index].is_variadic()) {
			break;
		}
		normalizeClassIntegralArgument(arguments[index], parameters[index]);
	}
}

// Verify that a published class-template primary is anchored to a matching
// primary pattern node. The table entry supplies identity; the anchored node
// must agree on its TemplateDeclId before any consumer treats it as usable.
inline std::optional<TemplateDeclId> verifyPublishedPrimaryClassTemplateDecl(TemplateDeclId published) {
	if (!published) {
		return std::nullopt;
	}
	const TemplateDeclTable& declarations = requireFrontendContext().templateDecls();
	if (!declarations.primaryClassTemplateOwner(published).has_value()) {
		return std::nullopt;
	}
	const std::optional<ASTNode> pattern = declarations.primaryClassTemplatePattern(published);
	if (!pattern.has_value() || !pattern->is<TemplateClassDeclarationNode>()) {
		return std::nullopt;
	}
	const TemplateClassDeclarationNode& declaration = pattern->as<TemplateClassDeclarationNode>();
	if (!declaration.has_template_decl_id() || declaration.template_decl_id() != published) {
		return std::nullopt;
	}
	return published;
}

// Verify that a published alias-template primary is anchored to a matching
// primary alias pattern node. The table entry supplies identity; the anchored
// node must agree on its TemplateDeclId before any consumer treats it as usable.
inline std::optional<TemplateDeclId> verifyPublishedPrimaryAliasTemplateDecl(TemplateDeclId published) {
	if (!published) {
		return std::nullopt;
	}
	const TemplateDeclTable& declarations = requireFrontendContext().templateDecls();
	if (!declarations.primaryAliasTemplateOwner(published).has_value()) {
		return std::nullopt;
	}
	const std::optional<ASTNode> pattern = declarations.primaryAliasPattern(published);
	if (!pattern.has_value() || !pattern->is<TemplateAliasNode>()) {
		return std::nullopt;
	}
	const TemplateAliasNode& declaration = pattern->as<TemplateAliasNode>();
	if (!declaration.has_template_decl_id() || declaration.template_decl_id() != published) {
		return std::nullopt;
	}
	return published;
}

// Derive a published OwnerId from a StructDeclarationNode identity. Class
// entities and class-template primary patterns use distinct tagged owners.
inline std::optional<OwnerId> tryGetPublishedOwnerIdFromClassDeclaration(const StructDeclarationNode& declaration) {
	if (declaration.has_entity_id()) {
		const EntityId entity = declaration.entity_id();
		const DeclarationBuilder& declarations = requireFrontendContext().declarationBuilder();
		if (!entity || entity.value > declarations.entityCount()) {
			return std::nullopt;
		}
		const EntityRecord& record = declarations.entity(entity);
		if (record.kind != static_cast<uint8_t>(DeclKind::Class)) {
			return std::nullopt;
		}
		return ownerIdFromClassEntity(entity);
	}
	if (declaration.has_template_decl_id()) {
		const TemplateDeclId template_id = declaration.template_decl_id();
		if (!requireFrontendContext().templateDecls().primaryClassTemplateOwner(template_id).has_value()) {
			return std::nullopt;
		}
		return ownerIdFromTemplateDecl(template_id);
	}
	return std::nullopt;
}

// Derive a class-owned owner from a published TypeInfo struct record.
inline std::optional<OwnerId> tryGetPublishedClassOwnerIdForTemplateArgument(const TypeInfo& owner_type_info) {
	if (!owner_type_info.isStruct() || owner_type_info.isTemplateInstantiation() || owner_type_info.isDependentPlaceholder() ||
		owner_type_info.is_incomplete_instantiation_) {
		return std::nullopt;
	}
	const StructTypeInfo* owner_struct = owner_type_info.getStructInfo();
	if (owner_struct == nullptr || owner_struct->declaration_node == nullptr) {
		return std::nullopt;
	}
	return tryGetPublishedOwnerIdFromClassDeclaration(*owner_struct->declaration_node);
}

// Resolve an owner path from the global namespace. Namespace components must
// be exact namespace identities; class components must match a registered
// fully-qualified TypeInfo spelling and declared context. No simple-name alias
// after `::` can satisfy this walk.
struct PublishedOwnerPathResolution {
	NamespaceHandle namespace_handle{};
	const StructDeclarationNode* class_declaration = nullptr;
	// Canonical enclosing specialization when the resolved owner is a class
	// template instantiation. It carries the concrete outer arguments that a
	// member template's published TemplateDeclId alone does not encode.
	TypeId owner_specialization{};
};

inline bool publishedNamespaceVisibleFrom(NamespaceHandle visible_namespace, NamespaceHandle declared_namespace) {
	for (NamespaceHandle current = declared_namespace; current.isValid(); current = gNamespaceRegistry.getParent(current)) {
		if (current == visible_namespace) {
			return true;
		}
		if (!gNamespaceRegistry.isInline(current)) {
			return false;
		}
	}
	return false;
}

inline std::optional<PublishedOwnerPathResolution> tryResolvePublishedOwnerPathFromGlobal(
	std::span<const std::string_view> owner_components) {
	NamespaceHandle current_namespace = NamespaceRegistry::GLOBAL_NAMESPACE;
	const StructDeclarationNode* current_class_declaration = nullptr;
	const StructTypeInfo* current_class_info = nullptr;
	TypeId current_owner_specialization{};
	for (size_t component_index = 0; component_index < owner_components.size(); ++component_index) {
		const std::string_view component = owner_components[component_index];
		if (component.empty()) {
			return std::nullopt;
		}
		StringBuilder qualified_builder;
		for (size_t prefix_index = 0; prefix_index <= component_index; ++prefix_index) {
			if (prefix_index > 0) {
				qualified_builder.append("::");
			}
			qualified_builder.append(owner_components[prefix_index]);
		}
		const StringHandle expected_name = StringTable::getOrInternStringHandle(qualified_builder.commit());
		const TypeInfo* type_info = findTypeByName(expected_name);
		const StructTypeInfo* struct_info = nullptr;
		// A concrete class-template instantiation found by its published spelling
		// is itself an identity anchor: its own namespace becomes the lookup scope
		// for the rest of the path. Namespace components still require an exact
		// visible namespace identity, so a same-spelled namespace alias cannot
		// substitute for a published class.
		const bool instantiation_anchor = type_info != nullptr && current_namespace.isGlobal() &&
			type_info->isTemplateInstantiation() && type_info->name() == expected_name;
		const bool namespace_visible = type_info != nullptr &&
			publishedNamespaceVisibleFrom(current_namespace, type_info->namespaceHandle());
		if (type_info != nullptr && type_info->name() == expected_name &&
			!type_info->isDependentPlaceholder() && !type_info->is_incomplete_instantiation_ &&
			(namespace_visible || instantiation_anchor)) {
			struct_info = type_info->getStructInfo();
			if (struct_info != nullptr &&
				((current_class_info == nullptr && struct_info->getEnclosingClass() == nullptr) ||
				(current_class_info != nullptr && struct_info->getEnclosingClass() == current_class_info))) {
				TypeId owner_specialization{};
				if (type_info->isTemplateInstantiation()) {
					CanonicalTypeTransaction transaction(requireFrontendContext().canonicalTypes());
					const CanonicalTypeImport imported =
						importCanonicalClassTypeInfo(requireFrontendContext().canonicalTypes(), *type_info);
					if (imported.status != CanonicalTypeImportStatus::Supported) {
						return std::nullopt;
					}
					owner_specialization = imported.type;
					transaction.commit();
				}
				current_class_declaration = struct_info->declaration_node;
				current_class_info = struct_info;
				current_owner_specialization = owner_specialization;
				if (instantiation_anchor && type_info->namespaceHandle().isValid()) {
					current_namespace = type_info->namespaceHandle();
				}
				continue;
			}
			struct_info = nullptr;
		}
		if (current_class_declaration != nullptr) {
			return std::nullopt;
		}
		// Phantom namespace entries can be created for class spellings by legacy
		// lookup helpers. Prefer the published class identity above and treat a
		// component as a namespace only when no class identity matched.
		const StringHandle component_handle = StringTable::getOrInternStringHandle(component);
		const NamespaceHandle next_namespace = gNamespaceRegistry.lookupNamespace(current_namespace, component_handle);
		if (!next_namespace.isValid() || !gNamespaceRegistry.isDeclared(next_namespace)) {
			return std::nullopt;
		}
		current_namespace = next_namespace;
	}
	if (current_class_declaration != nullptr) {
		return PublishedOwnerPathResolution{current_namespace, current_class_declaration, current_owner_specialization};
	}
	if (!current_namespace.isValid()) {
		return std::nullopt;
	}
	return PublishedOwnerPathResolution{current_namespace, nullptr};
}

// Resolve a base-class declaration through its recorded TypeIndex only. A
// dependent or unpublished base has no concrete StructTypeInfo and fails
// closed instead of falling through to an unrelated same-spelled class.
inline const StructDeclarationNode* tryResolvePublishedBaseDeclaration(const BaseClassSpecifier& base) {
	if (!base.type_index.is_valid()) {
		return nullptr;
	}
	const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
	if (base_type_info == nullptr || base_type_info->isDependentPlaceholder() || base_type_info->is_incomplete_instantiation_) {
		return nullptr;
	}
	const StructTypeInfo* base_struct_info = base_type_info->getStructInfo();
	if (base_struct_info == nullptr && base_type_info->isTypeAlias()) {
		const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(
			base.type_index.withCategory(base_type_info->typeEnum()));
		if (resolved_alias.type_index.is_valid() && resolved_alias.type_index.index() != base.type_index.index()) {
			if (const TypeInfo* resolved_type_info = tryGetTypeInfo(resolved_alias.type_index.withCategory(resolved_alias.typeEnum()));
				resolved_type_info != nullptr && !resolved_type_info->isDependentPlaceholder() &&
				!resolved_type_info->is_incomplete_instantiation_) {
				base_struct_info = resolved_type_info->getStructInfo();
			}
		}
	}
	if (base_struct_info == nullptr || base_struct_info->declaration_node == nullptr) {
		return nullptr;
	}
	return base_struct_info->declaration_node;
}

struct PublishedMemberTemplateMatch {
	TemplateDeclId primary{};
	const StructDeclarationNode* declaring_class = nullptr;
};
// Resolve an alias target template-id head that names one of the alias's
// template-template parameters. The bound argument supplies the concrete
// template spelling and published declaration hint; a still-dependent binding
// has no published id and keeps its parameter spelling.
struct AliasTargetTemplateHeadBinding {
	StringHandle spelling{};
	TemplateDeclId published_primary{};
	bool is_dependent = false;
};

inline std::optional<AliasTargetTemplateHeadBinding> tryResolveAliasTargetTemplateHeadBinding(
	StringHandle target_template_name,
	std::span<const TemplateParameterNode> template_params,
	std::span<const TemplateTypeArg> template_args) {
	if (!target_template_name.isValid()) {
		return std::nullopt;
	}
	const size_t count = std::min(template_params.size(), template_args.size());
	for (size_t index = 0; index < count; ++index) {
		const TemplateParameterNode& parameter = template_params[index];
		if (parameter.kind() != TemplateParameterKind::Template || parameter.nameHandle() != target_template_name) {
			continue;
		}
		const TemplateTypeArg& argument = template_args[index];
		if (!argument.is_template_template_arg) {
			return std::nullopt;
		}
		const StringHandle spelling = argument.template_name_handle.isValid()
			? argument.template_name_handle
			: argument.dependent_name;
		if (!spelling.isValid()) {
			return std::nullopt;
		}
		return AliasTargetTemplateHeadBinding{spelling, argument.template_decl_id, argument.is_dependent};
	}
	return std::nullopt;
}


// Search one class and its base hierarchy through published owner identities.
// The root override carries the active class-template primary while its own
// body is being parsed.
inline std::optional<PublishedMemberTemplateMatch> tryFindPublishedMemberTemplateInClassHierarchy(
	const StructDeclarationNode& root,
	StringHandle member_name,
	std::optional<OwnerId> root_owner_override) {
	const TemplateDeclTable& declarations = requireFrontendContext().templateDecls();
	std::vector<const StructDeclarationNode*> pending;
	std::vector<const StructDeclarationNode*> visited;
	pending.push_back(&root);
	while (!pending.empty()) {
		const StructDeclarationNode* current = pending.back();
		pending.pop_back();
		if (current == nullptr || std::ranges::find(visited, current) != visited.end()) {
			continue;
		}
		visited.push_back(current);
		const auto try_owner = [&](OwnerId owner) -> std::optional<PublishedMemberTemplateMatch> {
			if (!owner) {
				return std::nullopt;
			}
			if (const std::optional<TemplateDeclId> published = declarations.findPrimaryClassTemplate(owner, member_name);
				published.has_value()) {
				if (const std::optional<TemplateDeclId> verified = verifyPublishedPrimaryClassTemplateDecl(*published);
					verified.has_value()) {
					return PublishedMemberTemplateMatch{*verified, current};
				}
			}
			if (const std::optional<TemplateDeclId> published = declarations.findPrimaryAliasTemplate(owner, member_name);
				published.has_value()) {
				if (const std::optional<TemplateDeclId> verified = verifyPublishedPrimaryAliasTemplateDecl(*published);
					verified.has_value()) {
					return PublishedMemberTemplateMatch{*verified, current};
				}
			}
			return std::nullopt;
		};
		if (current->has_entity_id()) {
			if (const auto found = try_owner(ownerIdFromClassEntity(current->entity_id())); found.has_value()) {
				return found;
			}
		}
		if (current->has_template_decl_id()) {
			if (const auto found = try_owner(ownerIdFromTemplateDecl(current->template_decl_id())); found.has_value()) {
				return found;
			}
		}
		if (current == &root && root_owner_override.has_value()) {
			if (const auto found = try_owner(*root_owner_override); found.has_value()) {
				return found;
			}
		}
		const std::span<const BaseClassSpecifier> bases = current->base_classes();
		for (auto it = bases.rbegin(); it != bases.rend(); ++it) {
			if (const StructDeclarationNode* base_declaration = tryResolvePublishedBaseDeclaration(*it);
				base_declaration != nullptr) {
				pending.push_back(base_declaration);
			}
		}
	}
	return std::nullopt;
}

inline std::optional<TemplateDeclId> tryFindPublishedMemberTemplate(
	OwnerId owner,
	StringHandle member_name,
	const StructDeclarationNode* class_root) {
	const TemplateDeclTable& declarations = requireFrontendContext().templateDecls();
	if (class_root != nullptr) {
		if (const std::optional<PublishedMemberTemplateMatch> match =
				tryFindPublishedMemberTemplateInClassHierarchy(*class_root, member_name, std::nullopt);
			match.has_value()) {
			return match->primary;
		}
		return std::nullopt;
	}
	if (const std::optional<TemplateDeclId> published = declarations.findPrimaryClassTemplate(owner, member_name);
		published.has_value()) {
		return verifyPublishedPrimaryClassTemplateDecl(*published);
	}
	if (const std::optional<TemplateDeclId> published = declarations.findPrimaryAliasTemplate(owner, member_name);
		published.has_value()) {
		return verifyPublishedPrimaryAliasTemplateDecl(*published);
	}
	return std::nullopt;
}

// Resolve a template-template argument to its published class-template or
// alias-template declaration. The path is anchored at the global namespace;
// leading `::` is accepted and stripped. Namespace and class/owner components
// are resolved strictly from global identities, and qualified class members
// search the class base hierarchy. All unresolved shapes fail closed.
inline std::optional<PublishedTemplateArgumentIdentity> tryResolvePublishedTemplateArgumentIdentity(StringHandle name) {
	if (!name.isValid()) {
		return std::nullopt;
	}
	std::string_view qualified = StringTable::getStringView(name);
	while (qualified.starts_with("::")) {
		qualified.remove_prefix(2);
	}
	if (qualified.empty()) {
		return std::nullopt;
	}
	std::vector<std::string_view> components;
	size_t start = 0;
	while (true) {
		const size_t separator = qualified.find("::", start);
		const size_t end = separator == std::string_view::npos ? qualified.size() : separator;
		if (end == start) {
			return std::nullopt;
		}
		components.push_back(qualified.substr(start, end - start));
		if (separator == std::string_view::npos) {
			break;
		}
		start = separator + 2;
	}
	if (components.empty()) {
		return std::nullopt;
	}
	const std::span<const std::string_view> owner_components(components.data(), components.size() - 1);
	const std::optional<PublishedOwnerPathResolution> owner_path =
		tryResolvePublishedOwnerPathFromGlobal(owner_components);
	if (!owner_path.has_value()) {
		return std::nullopt;
	}
	const StringHandle member_name = StringTable::getOrInternStringHandle(components.back());
	OwnerId owner = owner_path->class_declaration != nullptr
		? tryGetPublishedOwnerIdFromClassDeclaration(*owner_path->class_declaration).value_or(OwnerId{})
		: ownerIdFromNamespaceHandle(owner_path->namespace_handle);
	const StructDeclarationNode* member_root = owner_path->class_declaration;
	if (owner_path->owner_specialization) {
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		const CanonicalTypeNode node = table.node(owner_path->owner_specialization);
		if (node.kind == CanonicalTypeKind::TemplateSpecialization) {
			const TemplateDeclId owner_primary = table.templateSpecializationDecl(owner_path->owner_specialization);
			if (owner_primary) {
				owner = ownerIdFromTemplateDecl(owner_primary);
				member_root = nullptr;
			}
		}
	}
	const std::optional<TemplateDeclId> primary = tryFindPublishedMemberTemplate(owner, member_name, member_root);
	if (!primary.has_value()) {
		return std::nullopt;
	}
	return PublishedTemplateArgumentIdentity{*primary, owner_path->owner_specialization};
}

inline std::optional<TemplateDeclId> tryResolvePublishedTemplateArgumentDecl(StringHandle name) {
	const std::optional<PublishedTemplateArgumentIdentity> identity = tryResolvePublishedTemplateArgumentIdentity(name);
	if (!identity.has_value()) {
		return std::nullopt;
	}
	return identity->primary;
}

// Derive the concrete enclosing specialization of a template-owned member
// primary from the class-template instantiation it was deduced from. Spelling
// alone would collapse the same member of two different specializations.
inline TypeId tryGetDeducedTemplateArgumentOwner(const TypeInfo& type_info, TemplateDeclId primary) {
	if (!primary) {
		return TypeId{};
	}
	const std::optional<OwnerId> owner = requireFrontendContext().templateDecls().primaryClassTemplateOwner(primary);
	if (!owner.has_value() || !isTemplateOwnedOwnerId(*owner)) {
		return TypeId{};
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, type_info);
	if (imported.status != CanonicalTypeImportStatus::Supported ||
		table.node(imported.type).kind != CanonicalTypeKind::TemplateSpecialization) {
		return TypeId{};
	}
	const TypeId enclosing = table.templateSpecializationOwner(imported.type);
	if (!enclosing) {
		return TypeId{};
	}
	transaction.commit();
	return enclosing;
}

// Stamp a concrete template-template argument with both its published primary
// and, for a template-owned primary, the canonical enclosing specialization.
inline void stampPublishedTemplateArgumentIdentity(TemplateTypeArg& argument, const PublishedTemplateArgumentIdentity& identity) {
	argument.template_decl_id = identity.primary;
	argument.template_owner_specialization = identity.owner_specialization;
}

inline void stampPublishedTemplateArgumentIdentity(TemplateTypeArg& argument, StringHandle name) {
	const std::optional<PublishedTemplateArgumentIdentity> identity = tryResolvePublishedTemplateArgumentIdentity(name);
	if (!identity.has_value()) {
		return;
	}
	stampPublishedTemplateArgumentIdentity(argument, *identity);
}

// Return the registered TypeInfo spelling of a concrete class-template
// instantiation. The legacy instantiation key stem already keeps the namespace
// prefix when same-named primaries conflict and strips it otherwise; this is a
// display/registry key and never the semantic identity of the argument.
inline std::optional<StringHandle> tryBuildPublishedInstantiatedOwnerHandle(const TypeInfo& owner_info) {
	if (!owner_info.isTemplateInstantiation() || owner_info.isDependentPlaceholder() ||
		owner_info.is_incomplete_instantiation_ || !owner_info.name().isValid()) {
		return std::nullopt;
	}
	return owner_info.name();
}

// Resolve a template-owned member template of a concrete class-template
// instantiation directly from its canonical specialization identity. Using the
// imported canonical TypeId avoids rebuilding a spelling chain from flat `$hash`
// labels or namespace-prefixed owner keys, so nested member-template
// instantiations keep their published enclosing specialization.
inline std::optional<PublishedTemplateArgumentIdentity> tryResolvePublishedTemplateOwnedArgumentIdentity(
	const TypeInfo& owner_info, StringHandle member_name) {
	if (!owner_info.isTemplateInstantiation() || owner_info.isDependentPlaceholder() ||
		owner_info.is_incomplete_instantiation_ || !member_name.isValid()) {
		return std::nullopt;
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, owner_info);
	if (imported.status != CanonicalTypeImportStatus::Supported ||
		table.node(imported.type).kind != CanonicalTypeKind::TemplateSpecialization) {
		return std::nullopt;
	}
	const TemplateDeclId owner_primary = table.templateSpecializationDecl(imported.type);
	const TypeId owner_specialization = imported.type;
	if (!owner_primary) {
		return std::nullopt;
	}
	const std::optional<TemplateDeclId> primary = tryFindPublishedMemberTemplate(ownerIdFromTemplateDecl(owner_primary), member_name, nullptr);
	if (!primary.has_value()) {
		return std::nullopt;
	}
	transaction.commit();
	return PublishedTemplateArgumentIdentity{*primary, owner_specialization};
}

// A nested owner specialization carries its enclosing specialization on the
// canonical owner link. Requiring that link keeps flat `$hash` rows that lost
// their outer binding from binding a terminal member to the wrong owner.
inline bool publishedTemplateOwnerHasEnclosingSpecialization(TypeId owner_specialization) {
	if (!owner_specialization) {
		return false;
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	return table.node(owner_specialization).kind == CanonicalTypeKind::TemplateSpecialization && table.templateSpecializationOwner(owner_specialization);
}

inline std::optional<PublishedTemplateArgumentIdentity> tryResolvePublishedChainedTemplateOwnedArgumentIdentity(
	const TypeInfo& owner_info, StringHandle member_name) {
	const std::optional<PublishedTemplateArgumentIdentity> identity = tryResolvePublishedTemplateOwnedArgumentIdentity(owner_info, member_name);
	if (!identity.has_value() || !publishedTemplateOwnerHasEnclosingSpecialization(identity->owner_specialization)) {
		return std::nullopt;
	}
	return identity;
}

// Fail-closed concrete template-template argument resolution shared by class
// specialization keys and class-template argument stamping. Dependent
// template-template parameters must not fall through to concrete lookup even
// when their spelling happens to match a published template name.
inline std::optional<TemplateDeclId> tryResolveConcreteTemplateTemplateArgument(const TemplateTypeArg& argument) {
	if (!argument.is_template_template_arg || argument.is_dependent) {
		return std::nullopt;
	}
	if (argument.template_decl_id) {
		if (const std::optional<TemplateDeclId> verified = verifyPublishedPrimaryClassTemplateDecl(argument.template_decl_id);
			verified.has_value()) {
			return verified;
		}
		return verifyPublishedPrimaryAliasTemplateDecl(argument.template_decl_id);
	}
	return tryResolvePublishedTemplateArgumentDecl(argument.template_name_handle);
}

// One canonical identity for a class-template specialization, built from
// converted values bound against the resolved primary parameters. Values use
// the published binding (never the raw integral projection), types use their
// published canonical import, dependent arguments keep their source ExprId as
// NonType, template arguments use a published TemplateDeclId, and a member
// specialization keeps its enclosing owner TypeId outside the argument list.
// The result is interned by structural content, so equality, hashing and cache
// keys agree. Generation numbers are lifetime checks and never enter the key.
// An argument that cannot be converted or published leaves the specialization
// unkeyed instead of inventing a concrete value.
inline std::optional<TypeId> tryBuildCanonicalClassSpecializationKey(CanonicalTypeTable& table,
	TemplateDeclId primary, std::span<const TemplateParameterNode> parameters,
	std::span<const TemplateTypeArg> arguments, TypeId member_owner_specialization) {
	if (!primary) {
		return std::nullopt;
	}
	std::vector<CanonicalTemplateArgument> canonical_arguments;
	canonical_arguments.reserve(arguments.size());
	for (size_t index = 0; index < arguments.size(); ++index) {
		const TemplateTypeArg& argument = arguments[index];
		if (argument.is_pack) {
			return std::nullopt;
		}
		if (argument.is_value) {
			if (argument.is_dependent || argument.dependent_name.isValid() || argument.dependent_expr.has_value()) {
				if (!argument.nttp_expr) {
					return std::nullopt;
				}
				canonical_arguments.push_back(CanonicalTemplateArgument::makeNonType(argument.nttp_expr));
				continue;
			}
			const std::optional<TypeId> value = tryImportClassScalarValue(table, {parameters, arguments, index});
			if (!value.has_value()) {
				return std::nullopt;
			}
			canonical_arguments.push_back(CanonicalTemplateArgument::makeValue(*value));
			continue;
		}
		if (argument.is_template_template_arg) {
			const std::optional<TemplateDeclId> template_decl = tryResolveConcreteTemplateTemplateArgument(argument);
			if (!template_decl.has_value()) {
				return std::nullopt;
			}
			canonical_arguments.push_back(CanonicalTemplateArgument::makeTemplate(*template_decl,
				argument.template_owner_specialization));
			continue;
		}
		if (argument.is_dependent) {
			return std::nullopt;
		}
		const std::optional<TypeId> type = tryImportCanonicalTemplateTypeArgument(table, argument);
		if (!type.has_value()) {
			return std::nullopt;
		}
		canonical_arguments.push_back(CanonicalTemplateArgument::makeType(*type));
	}
	if (member_owner_specialization) {
		return table.memberTemplateSpecialization(primary, member_owner_specialization, canonical_arguments);
	}
	return table.templateSpecialization(primary, canonical_arguments);
}

// Numeric identity for one specialization of a published template: the template
// declaration plus its interned canonical argument list. Neither component is a
// spelling or an AST address, and the result is interned, so two specializations
// cannot share the key unless both the declaration and every argument match. The
// canonical node is used only as this content key: it is never materialized as a
// class, substituted, or laid out. An argument without canonical identity leaves
// the specialization unkeyed instead of falling back to a lossy key. A direct
// member template also carries its declaring class's canonical specialization,
// because class instantiation clones the member pattern and keeps its published
// TemplateDeclId; the owner is not one of the member's argument links.
inline std::optional<TypeId> tryBuildCanonicalTemplateSpecializationKey(CanonicalTypeTable& table, TemplateDeclId primary,
	std::span<const TemplateTypeArg> arguments, TypeId member_owner_specialization) {
	if (!primary) {
		return std::nullopt;
	}
	std::vector<CanonicalTemplateArgument> canonical_arguments;
	canonical_arguments.reserve(arguments.size());
	for (const TemplateTypeArg& argument : arguments) {
		if (argument.is_pack || argument.is_dependent || argument.is_template_template_arg) {
			return std::nullopt;
		}
		if (argument.is_value) {
			const std::optional<TypeId> value = tryImportCanonicalValue(table, argument.valueIdentity());
			if (!value.has_value()) {
				return std::nullopt;
			}
			canonical_arguments.push_back(CanonicalTemplateArgument::makeValue(*value));
			continue;
		}
		const std::optional<TypeId> type = tryImportCanonicalTemplateTypeArgument(table, argument);
		if (!type.has_value()) {
			return std::nullopt;
		}
		canonical_arguments.push_back(CanonicalTemplateArgument::makeType(*type));
	}
	if (member_owner_specialization) {
		return table.memberTemplateSpecialization(primary, member_owner_specialization, canonical_arguments);
	}
	return table.templateSpecialization(primary, canonical_arguments);
}

// Build the request side of a selection gate in the current context. The flat
// registry key cannot hold a context-local TypeId, so the caller recomputes the
// request identity from the resolved primary and its converted arguments. An
// unpublishable argument leaves the request unkeyed instead of falling back to a
// projection. A member request passes its enclosing specialization as the owner
// so two owners cannot share one key.
inline std::optional<TypeId> tryBuildRequestClassSpecializationKeyWithOwner(CanonicalTypeTable& table, const TemplateClassDeclarationNode& primary,
	std::span<const TemplateTypeArg> arguments, TypeId member_owner_specialization) {
	if (!primary.has_template_decl_id()) {
		return std::nullopt;
	}
	// The declaration side fails closed when a concrete value has no published
	// binding. The request side must agree: a raw integral projection cannot
	// stand in for a converted value just because binding has not happened yet.
	for (const TemplateTypeArg& argument : arguments) {
		if (argument.is_value && !argument.is_dependent && !argument.dependent_name.isValid() &&
			!argument.dependent_expr.has_value() && argument.class_value_binding.isUnbound()) {
			return std::nullopt;
		}
	}
	CanonicalTypeTransaction transaction(table);
	const std::optional<TypeId> key = tryBuildCanonicalClassSpecializationKey(table, primary.template_decl_id(), primary.template_parameters(), arguments,
		member_owner_specialization);
	if (!key.has_value()) {
		return std::nullopt;
	}
	transaction.commit();
	return key;
}

inline std::optional<TypeId> tryBuildRequestClassSpecializationKey(CanonicalTypeTable& table, const TemplateClassDeclarationNode& primary,
	std::span<const TemplateTypeArg> arguments) {
	return tryBuildRequestClassSpecializationKeyWithOwner(table, primary, arguments, TypeId{});
}

inline std::optional<TypeId> tryGetPublishedSpecializationIdentity(CanonicalTypeTable& table, const StructDeclarationNode& declaration) {
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport imported = importCanonicalClassDeclaration(table, declaration);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	transaction.commit();
	return imported.type;
}

// A request chooses one cache. In particular a canonical miss cannot read
// an unrelated process-global entry left by a different primary or context.
struct ClassInstantiationCache {
	std::optional<TypeId> identity;
	FlashCpp::TemplateInstantiationKey flat;

	std::optional<ContextSpecializationRegistry::CachedInstantiation> find() const {
		if (identity) {
			return requireFrontendContext().specializationIdentities().findInstantiation(*identity);
		}
		TypeIndex type;
		const auto node = gTemplateRegistry.getInstantiation(flat, type);
		if (!node) {
			return std::nullopt;
		}
		return ContextSpecializationRegistry::CachedInstantiation{*node, type};
	}

	void publish(ASTNode node, TypeIndex type) const {
		if (identity) {
			requireFrontendContext().specializationIdentities().publishInstantiation(*identity, node, type);
			return;
		}
		gTemplateRegistry.registerClassInstantiation(flat, node, type);
	}

	bool matches(const TypeInfo& candidate) const {
		if (!identity) {
			return true;
		}
		if (const auto cached = find()) {
			return cached->class_type.is_valid() && cached->class_type == candidate.registeredTypeIndex();
		}
		auto& table = requireFrontendContext().canonicalTypes();
		// A row synthesized from a generated name can have no declaration and
		// therefore no published identity of its own. It cannot disagree with
		// this request's canonical identity; treating the missing identity as a
		// mismatch created a second row and left earlier type specifiers (and
		// their static members) on the stale one. Only a row that publishes an
		// identity can be rejected.
		if (!publishedClassTemplatePrimary(candidate)) {
			return true;
		}
		// Exact definitions own their converted arguments on the declaration.
		// A partial's declaration instead carries deduced pattern bindings.
		const auto* record = candidate.getStructInfo();
		const auto* declaration = record ? record->declaration_node : nullptr;
		if (declaration && declaration->has_canonical_specialization_owner() && !declaration->injected_class_pattern_declaration() &&
			!declaration->outer_template_args().empty()) {
			return tryGetPublishedSpecializationIdentity(table, *declaration) == identity;
		}
		return tryImportShallowSpecializationIdentity(table, candidate) == identity;
	}

	TypeInfo& typeForDefinition(StringHandle name, NamespaceHandle ns) const {
		// add_struct_type upgrades an existing row in place. A colliding
		// completed specialization must keep its own layout and declaration.
		if (const auto* existing = findTypeByName(name); identity && existing && !existing->needsClassTemplateLayoutCompletion() && !matches(*existing)) {
			TypeInfo& fresh = add_instantiated_type(name, TypeCategory::Struct, 0);
			fresh.setNamespaceHandle(ns);
			getTypesByNameMap()[name] = &fresh;
			return fresh;
		}
		return add_struct_type(name, ns);
	}
};

inline std::optional<TypeId> tryClassInstantiationIdentity(const TemplateClassDeclarationNode* primary, std::span<TemplateTypeArg> arguments,
	bool has_templated_owner) {
	if (!primary || has_templated_owner || arguments.size() != primary->template_parameters().size()) {
		return std::nullopt;
	}
	const bool canonical_args_keyable = std::none_of(arguments.begin(), arguments.end(), [](const TemplateTypeArg& arg) {
		return arg.is_dependent || arg.is_pack || (!arg.is_value && templateTypeArgHasUnkeyableDeclarator(arg));
	});
	if (!canonical_args_keyable || std::ranges::any_of(primary->template_parameters(), [](const auto& parameter) {
		return parameter.is_variadic();
	})) {
		return std::nullopt;
	}
	normalizeClassIntegralArguments(arguments, primary->template_parameters());
	bindClassTemplateValues(primary->template_parameters(), arguments);
	return tryBuildRequestClassSpecializationKeyWithOwner(requireFrontendContext().canonicalTypes(), *primary, arguments, TypeId{});
}

// Selection gates receive either a top-level specialization struct or a member
// template class node wrapping one. Both cases resolve to the same declaration
// unwrap so the exact and partial gates cannot drift apart.
inline const StructDeclarationNode* tryGetStructDeclarationForSelection(const ASTNode& selected) {
	if (selected.is<StructDeclarationNode>()) {
		return &selected.as<StructDeclarationNode>();
	}
	if (selected.is<TemplateClassDeclarationNode>()) {
		return &selected.as<TemplateClassDeclarationNode>().class_decl_node();
	}
	return nullptr;
}

// Recompute the canonical identity published by a selected declaration. An
// explicit specialization publishes the primary TemplateDeclId and its concrete
// outer arguments; the import is context-owned and never reads the flat registry
// key, a spelling, an AST address, or a flattened TypeIndex. A declaration that
// cannot publish leaves the flat match untouched.
inline std::optional<TypeId> tryGetPublishedSpecializationIdentity(CanonicalTypeTable& table, const ASTNode& selected) {
	const StructDeclarationNode* declaration = tryGetStructDeclarationForSelection(selected);
	return declaration ? tryGetPublishedSpecializationIdentity(table, *declaration) : std::nullopt;
}

// Gate a flat exact-specialization selection. Only two plain specializations or
// two member specializations with the same published owner are comparable; a
// member declaration against a request that could not publish its owner keeps
// the legacy flat match rather than borrowing a sibling specialization's key.
inline bool specializationSelectionAllowedByCanonicalIdentity(CanonicalTypeTable& table, TypeId request_key, const ASTNode& selected) {
	const std::optional<TypeId> declaration_key = tryGetPublishedSpecializationIdentity(table, selected);
	if (!declaration_key.has_value() || !request_key) {
		return true;
	}
	return canonicalSpecializationOwnerShapeAllows(table, request_key, *declaration_key);
}

// Combined exact-selection gate: build the request identity from the resolved
// primary and check it against the flat match. The lookup helper applies it.
inline bool exactSpecializationSelectionAllowedByCanonicalIdentity(CanonicalTypeTable& table, const TemplateClassDeclarationNode* primary,
	std::span<const TemplateTypeArg> arguments, const ASTNode& selected) {
	if (primary == nullptr) {
		return true;
	}
	const std::optional<TypeId> request_key = tryBuildRequestClassSpecializationKey(table, *primary, arguments);
	return specializationSelectionAllowedByCanonicalIdentity(table, request_key.value_or(TypeId{}), selected);
}

// Publish a declaration in the context-owned identity registry. The key is the
// canonical specialization TypeId interned from the resolved primary's published
// TemplateDeclId and its converted arguments, never a spelling, a generated name,
// an AST address, or a flattened TypeIndex. An unpublishable shape stays unkeyed.
inline bool publishExactClassSpecializationIdentity(FrontendContext& context, const TemplateClassDeclarationNode* primary,
	std::span<const TemplateTypeArg> arguments, TypeId member_owner_specialization, ASTNode declaration) {
	if (primary == nullptr || !primary->has_template_decl_id()) {
		return false;
	}
	const std::optional<TypeId> key = tryBuildRequestClassSpecializationKeyWithOwner(context.canonicalTypes(), *primary, arguments,
		member_owner_specialization);
	if (!key.has_value()) {
		return false;
	}
	context.specializationIdentities().publish(*key, declaration);
	return true;
}

// One registration step for a full class specialization. A request that can
// publish identity is recorded only in the context-owned registry: a flat
// mirror would give a spelling/TypeIndex entry the same authority as the
// canonical declaration across contexts and speculative parses. The flat key
// stays authoritative only for the documented unkeyable shapes (unresolved
// primary, packs, dependent arguments, template-owned names, unbound concrete
// values, structurally modified declarators and omitted default arguments).
// Both a forward declaration and its full definition route through this step.
inline void registerExactClassSpecializationWithIdentity(FrontendContext& context, QualifiedIdentifier qualified_name,
	const TemplateClassDeclarationNode* primary, std::span<const TemplateTypeArg> arguments, ASTNode declaration) {
	if (!publishExactClassSpecializationIdentity(context, primary, arguments, TypeId{}, declaration)) {
		gTemplateRegistry.registerSpecialization(qualified_name, arguments, declaration);
	}
}

// Second lookup after the flat match failed the selection gate. The request
// identity is recomputed from the resolved primary and its converted arguments
// and used as the context-owned registry key, so no spelling or flat projection
// can select a replacement declaration here.
inline std::optional<ASTNode> lookupExactClassSpecializationByIdentity(FrontendContext& context,
	const TemplateClassDeclarationNode* primary, std::span<const TemplateTypeArg> arguments, TypeId member_owner_specialization) {
	if (primary == nullptr) {
		return std::nullopt;
	}
	const std::optional<TypeId> key = tryBuildRequestClassSpecializationKeyWithOwner(context.canonicalTypes(), *primary, arguments,
		member_owner_specialization);
	if (!key.has_value()) {
		return std::nullopt;
	}
	return context.specializationIdentities().find(*key);
}

// Look up an exact specialization for a class-instantiation request and reject
// flat matches whose published canonical identity disagrees with the request. A
// rejected flat match is replaced by the context-owned identity-keyed lookup;
// keeping the gate and its fallback with the lookup prevents a call site from
// forgetting either step.
inline std::optional<ASTNode> lookupGatedExactClassSpecialization(FrontendContext& context, std::string_view template_name,
	std::span<const TemplateTypeArg> arguments, const TemplateClassDeclarationNode* primary, std::optional<TypeId> identity) {
	if (identity) {
		if (const auto exact = context.specializationIdentities().find(*identity)) {
			return exact;
		}
	}
	CanonicalTypeTable& table = context.canonicalTypes();
	// A request that can publish identity is answered from the context-owned
	// registry first. A flat spelling/TypeIndex entry can no longer override the
	// declaration published under the resolved primary and converted arguments;
	// the flat map stays authoritative only for requests that cannot publish one.
	if (primary != nullptr) {
		const std::optional<ASTNode> identity_declaration =
			lookupExactClassSpecializationByIdentity(context, primary, arguments, identity.value_or(TypeId{}));
		if (identity_declaration.has_value()) {
			return identity_declaration;
		}
	}
	std::optional<ASTNode> exact_spec = gTemplateRegistry.lookupExactSpecialization(template_name, arguments);
	if (exact_spec && !exactSpecializationSelectionAllowedByCanonicalIdentity(table, primary, arguments, *exact_spec)) {
		exact_spec = lookupExactClassSpecializationByIdentity(context, primary, arguments, TypeId{});
	}
	return exact_spec;
}

// Spelling-only readers (constant evaluation, protocol lookup, parser
// static-member lookup) cannot start from a request primary. Resolve it from the
// same declared name first, then rebuild the context-owned key from the
// published primary and converted arguments. A shape that cannot publish keeps
// the flat compatibility map authoritative; no spelling or flat projection
// becomes identity here.
std::optional<ASTNode> lookupExactClassSpecializationForReader(Parser& parser, std::string_view template_name, std::span<const TemplateTypeArg> arguments);

// Gate a flat partial-specialization selection on the primary published by the
// matched pattern. A source partial publishes its primary through a context-owned
// class-partial environment; only an instantiated node carries an injected class
// pattern. The environment's owner is the primary's template-owned owner, so the
// primary is recovered from published declaration identity, never from spelling.
// A same-named pattern from a different primary cannot match this request.
inline bool specializationPatternMatchesCanonicalPrimary(const ASTNode& selected, const TemplateClassDeclarationNode* request_primary) {
	if (request_primary == nullptr || !request_primary->has_template_decl_id()) {
		return true;
	}
	const StructDeclarationNode* declaration = tryGetStructDeclarationForSelection(selected);
	if (declaration == nullptr) {
		return true;
	}
	TemplateDeclId pattern_primary{};
	if (const StructDeclarationNode* pattern = declaration->injected_class_pattern_declaration();
		pattern != nullptr && pattern->has_template_decl_id()) {
		pattern_primary = pattern->template_decl_id();
	} else if (const TemplateDeclId environment = declaration->partial_specialization_environment()) {
		pattern_primary = requireFrontendContext().templateDecls().classPartialEnvironmentPrimary(environment).value_or(TemplateDeclId{});
	}
	if (!pattern_primary) {
		return true;
	}
	return pattern_primary == request_primary->template_decl_id();
}

// Recover the declaring class's canonical specialization for a member template
// key. A plain class declares each member template once, so the member's own
// TemplateDeclId already identifies it and an empty owner keeps that key. A
// class-template instance clones the member pattern into every specialization,
// so its canonical owner must join the key. An owner that cannot be published
// leaves the member unkeyed instead of borrowing a sibling specialization's key.
// The owner is resolved from its published declaration and arguments, never from
// its spelling.
inline std::optional<TypeId> tryResolveCanonicalMemberTemplateOwner(CanonicalTypeTable& table, const TypeInfo& owner) {
	const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, owner);
	if (imported.status == CanonicalTypeImportStatus::Supported) {
		if (table.node(imported.type).kind == CanonicalTypeKind::Record) {
			return TypeId{};
		}
		return imported.type;
	}
	if (owner.isTemplateInstantiation() || owner.getStructInfo() == nullptr) {
		return std::nullopt;
	}
	return TypeId{};
}

// A bare function type argument (`R(int)`) keeps the return type on the
// specifier and its parameter list in the cold signature; function pointers and
// member pointers carry a declarator shape mapping to another path. A reference
// qualifier or an array shape on the specifier makes the callable ambiguous
// with a function reference or array, so those stay unsupported here.
inline bool isBareFunctionPartialPatternSyntax(const TypeSpecifierNode& syntax) {
	if (!syntax.has_function_signature() || syntax.has_ordered_declarator() || syntax.has_member_class()) {
		return false;
	}
	if (syntax.reference_qualifier() != ReferenceQualifier::None || syntax.is_array() || syntax.has_pointee_array_declarator() ||
		syntax.has_unsized_outer_array_dimension()) {
		return false;
	}
	return syntax.category() != TypeCategory::FunctionPointer && syntax.category() != TypeCategory::MemberFunctionPointer &&
		syntax.category() != TypeCategory::MemberObjectPointer;
}

inline size_t partialPatternCallableParameterCount(const TypeSpecifierNode& syntax) {
	const FunctionSignature& signature = syntax.function_signature();
	return signature.hasStructuredTypes() ? signature.parameter_types().size() : 0;
}

// A callable whose signature is carried on the specifier but whose declarator is
// not the bare function type: function pointers and function references
// (including pointer-qualified variants). [dcl.declarators]/1 permits the
// pointer stack of `T (**)(T)` to be recorded as an ordered spine of pointer
// components instead of flat pointer levels; that shape is the same canonical
// wrapper stack. A Function or member-pointer component owns another signature
// or an owner identity ([dcl.fct]/1, [class.mfct]) and keeps the name-keyed
// fallback.
inline bool isCallablePartialPatternSyntax(const TypeSpecifierNode& syntax) {
	if (!syntax.has_function_signature() || syntax.has_member_class()) {
		return false;
	}
	if (syntax.has_ordered_declarator() && !hasPointerOnlyOrderedDeclarator(syntax)) {
		return false;
	}
	if (isBareFunctionPartialPatternSyntax(syntax)) {
		return false;
	}
	return syntax.category() != TypeCategory::MemberFunctionPointer && syntax.category() != TypeCategory::MemberObjectPointer;
}

// [except.spec]/13: a retained noexcept(expr) whose operand is template
// dependent is not evaluated while the pattern is registered. The parser
// interns the operand into an ExprId, clears the plain noexcept bit, and keeps
// the AST expression for later substitution. That ExprId is the canonical
// identity of the exception specification: the importer carries it into the
// Function node instead of projecting a spelling. A raw retained expression
// without a published identity, or a plain noexcept bit paired with a
// dependent identity, is malformed and must fail closed.
inline bool partialPatternNoexceptIsSupported(const FunctionSignature& signature) {
	if (!signature.noexcept_expression.has_value()) {
		return !static_cast<bool>(signature.dependent_noexcept);
	}
	return static_cast<bool>(signature.dependent_noexcept) && !signature.is_noexcept;
}

// Compose the canonical function identity from imported return and parameter
// types. C++20 [dcl.fct]/5 adjusts function and array parameters to pointers
// and removes top-level parameter cv when forming the function type.
// The parameter slots belong to the caller's scratch frame, so adjustment
// rewrites them in place instead of allocating a second list.
inline TypeId canonicalCallableFromPartialPattern(CanonicalTypeTable& table, const FunctionSignature& signature, TypeId return_type,
	std::span<CanonicalTemplateArgument> parameters) {
	std::vector<TypeId> adjusted_parameters;
	adjusted_parameters.reserve(parameters.size());
	for (CanonicalTemplateArgument& argument : parameters) {
		TypeId parameter = table.withoutTopLevelQualifiers(argument.type);
		const CanonicalTypeNode parameter_node = table.node(parameter);
		if (parameter_node.kind == CanonicalTypeKind::Array) {
			parameter = table.pointer(parameter_node.child);
		} else if (parameter_node.kind == CanonicalTypeKind::Function) {
			parameter = table.pointer(parameter);
		}
		argument.type = parameter;
		adjusted_parameters.push_back(parameter);
	}
	return table.function(return_type, adjusted_parameters, signature.is_variadic, functionSignatureCV(signature),
		signature.function_reference_qualifier, signature.is_noexcept, toCanonicalCallingConvention(signature.calling_convention),
		toCanonicalDllLinkage(signature.linkage), signature.dependent_noexcept);
}

// Normalize captured pattern argument syntax without copying nested specifier
// trees or mapping logical template depth to native calls. Concrete non-type
// arguments keep their published value identity. Frame syntax pointers remain
// stable while nodes are interned. The caller owns the canonical transaction;
// scratch frames are reclaimed before returning.
inline std::optional<TypeId> tryImportCanonicalPartialTypePattern(CanonicalTypeTable& table, MonotonicScratchArena& scratch,
	TemplateDeclId primary, std::span<const TemplateParameterNode> parameters, const TypeSpecifierNode& root, bool root_dependent) {
	struct Frame {
		const TypeSpecifierNode* syntax;
		Frame* parent;
		size_t next_argument;
		CanonicalTemplateArgument* arguments() { return reinterpret_cast<CanonicalTemplateArgument*>(this + 1); }
	};
	static_assert(sizeof(Frame) == 24);
	static_assert(std::is_trivially_destructible_v<Frame> && std::is_trivially_destructible_v<CanonicalTemplateArgument>);
	const ScratchArenaState scratch_mark = scratch.mark();
	auto scratch_scope = ScopeGuard([&scratch, scratch_mark]() { scratch.rollbackTo(scratch_mark); });
	const auto child_count = [](const TypeSpecifierNode& syntax) -> size_t {
		if (isBareFunctionPartialPatternSyntax(syntax) || isCallablePartialPatternSyntax(syntax)) {
			// Slot 0 is the return type; the remaining slots are parameters.
			return partialPatternCallableParameterCount(syntax) + 1;
		}
		return syntax.has_template_specialization() ? syntax.specialization_arg_count() : 0;
	};
	// One allocation holds the frame header followed by its known-arity arguments.
	const auto make_frame = [&scratch, &child_count](const TypeSpecifierNode& syntax, Frame* parent) {
		const size_t count = child_count(syntax);
		if (count > (std::numeric_limits<size_t>::max() - sizeof(Frame)) / sizeof(CanonicalTemplateArgument)) {
			throw InternalError("partial pattern argument storage overflow");
		}
		void* storage = scratch.allocate(sizeof(Frame) + count * sizeof(CanonicalTemplateArgument), alignof(Frame));
		Frame* frame = new (storage) Frame{&syntax, parent, 0};
		if (count != 0) new (frame->arguments()) CanonicalTemplateArgument[count]{};
		return frame;
	};
	// A pattern base is either an alpha-normalized parameter placeholder or a
	// concrete supported type. Both are canonical identity; no spelling or
	// declaration ordinal participates.
	const auto import_base = [&](const TypeSpecifierNode& syntax, bool conversion_from_root) -> std::optional<TypeId> {
		// A callable specifier carries its own signature. Matching its return
		// TypeIndex against a partial parameter and shaping only the outer
		// declarator would drop that signature, so callables use the concrete
		// callable importer and fail closed while dependent.
		if (!syntax.has_function_signature()) {
			for (size_t index = 0; index < parameters.size(); ++index) {
				const TypeIndex parameter = parameters[index].registered_type_index();
				if (parameter.is_valid() && parameter == syntax.type_index() && parameter.category() == syntax.type_index().category()) {
					const TypeId base = table.templateParameter(primary, static_cast<uint32_t>(index));
					const CanonicalTypeImport shaped = importCanonicalShapedBase(table, syntax, CanonicalTypeImportContext::Exact, base);
					if (shaped.status != CanonicalTypeImportStatus::Supported) return std::nullopt;
					return shaped.type;
				}
			}
		}
		if ((conversion_from_root && root_dependent) || syntax.has_template_parameter_identity() || syntax.has_template_parameter_decl()) {
			return std::nullopt;
		}
		TypeSpecifierNode bound = syntax;
		tryBindPublishedTypeEntity(bound);
		std::optional<TypeId> result = tryImportSupportedCanonical(table, bound);
		if (!result.has_value()) return std::nullopt;
		TypeId base = *result;
		while (true) {
			const CanonicalTypeNode node = table.node(base);
			if (node.kind == CanonicalTypeKind::Qualified || node.kind == CanonicalTypeKind::Pointer || node.kind == CanonicalTypeKind::LValueReference ||
				node.kind == CanonicalTypeKind::RValueReference || node.kind == CanonicalTypeKind::Array) {
				base = node.child;
				continue;
			}
			if (node.kind != CanonicalTypeKind::Builtin && node.kind != CanonicalTypeKind::Record && node.kind != CanonicalTypeKind::Enum) {
				return std::nullopt;
			}
			break;
		}
		return base;
	};
	// Materialized parameter specifiers must stay address-stable while a child
	// frame is pending, so they live in a deque rather than scratch storage whose
	// value type owns inline vectors.
	std::deque<TypeSpecifierNode> function_parameters;
	Frame* pending = make_frame(root, nullptr);
	while (pending != nullptr) {
		Frame& frame = *pending;
		const TypeSpecifierNode& syntax = *frame.syntax;
		if (syntax.is_pack_expansion() || syntax.has_concept_constraint() || syntax.has_member_class() ||
			syntax.has_dependent_name_type() || syntax.is_alias_template_specialization()) {
			return std::nullopt;
		}
		for (const DeclaratorComponent& component : syntax.declarator_components()) {
			if (component.kind == DeclaratorComponentKind::Function || component.kind == DeclaratorComponentKind::MemberObjectPointer ||
				component.kind == DeclaratorComponentKind::MemberFunctionPointer) {
				return std::nullopt;
			}
		}
		const bool bare_function = isBareFunctionPartialPatternSyntax(syntax);
		const bool callable = isCallablePartialPatternSyntax(syntax);
		if ((bare_function || callable) && !syntax.function_signature().hasStructuredTypes()) return std::nullopt;
		const size_t count = child_count(syntax);
		std::optional<TypeId> result;
		if (syntax.has_template_specialization() && !bare_function && !callable) {
			if (frame.next_argument < count) {
				const size_t index = frame.next_argument++;
				if (syntax.specialization_arg_is_value(index)) {
					frame.arguments()[index] = CanonicalTemplateArgument::makeValue(syntax.specialization_arg_value(index));
					continue;
				}
				if (!syntax.specialization_arg_is_type(index))
					return std::nullopt;
				pending = make_frame(syntax.specialization_arg_type(index), &frame);
				continue;
			}
			const TypeId base = table.templateSpecialization(syntax.specialization_template_decl(),
				std::span<const CanonicalTemplateArgument>(frame.arguments(), count));
			const CanonicalTypeImport shaped = importCanonicalShapedBase(table, syntax, CanonicalTypeImportContext::Exact, base);
			if (shaped.status != CanonicalTypeImportStatus::Supported)
				return std::nullopt;
			result = shaped.type;
		} else if (bare_function || callable) {
			const FunctionSignature& signature = syntax.function_signature();
			if (signature.class_name.isValid() || !partialPatternNoexceptIsSupported(signature)) {
				return std::nullopt;
			}
			if (frame.next_argument < count) {
				const size_t index = frame.next_argument++;
				if (index == 0) {
					// A function-type alias names the whole function. Its return type lives in the signature.
					function_parameters.push_back(typeSpecifierFromFunctionType(signature.return_type()));
				} else {
					const FunctionType& parameter = signature.parameter_types()[index - 1];
					TypeSpecifierNode parameter_syntax = typeSpecifierFromFunctionType(parameter);
					if (parameter.is_pack_expansion) {
						// [temp.variadic]/1: the pack is a single placeholder in the
						// pattern shape; the environment key records its identity
						// through the declaration-identity pack marker.
						parameter_syntax.set_pack_expansion(false);
					}
					function_parameters.push_back(std::move(parameter_syntax));
				}
				pending = make_frame(function_parameters.back(), &frame);
				continue;
			}
			const TypeId return_type = frame.arguments()[0].type;
			const TypeId function = canonicalCallableFromPartialPattern(table, signature, return_type,
				std::span<CanonicalTemplateArgument>(frame.arguments() + 1, count - 1));
			// A bare function type already is the complete pattern shape. A
			// function pointer or reference carries additional pointer, cv,
			// reference, or array wrappers on the specifier.
			result = bare_function ? function : shapeCanonicalCallableType(table, function, syntax, CanonicalTypeImportContext::Exact);
		} else {
			result = import_base(syntax, frame.syntax == &root);
			if (!result.has_value()) return std::nullopt;
		}
		pending = frame.parent;
		if (pending == nullptr)
			return result;
		pending->arguments()[pending->next_argument - 1] = CanonicalTemplateArgument::makeType(*result);
	}
	throw InternalError("partial pattern normalization ended without a result");
}

// [temp.alias]/2: an alias-template-id denotes its aliased type, so a partial
// pattern argument written through an alias must reach both the structural
// matcher and the canonical pattern importer as the alias target. Resolve the
// argument's alias declaration identity, substitute the alias declaration's own
// parameter list with the use-site argument syntax, and compose the alias use's
// outer declarator shape onto the substituted target. The expansion is
// fail-closed: an alias component the substitution cannot rewrite stays an
// alias specialization and keeps the name-keyed fallback.
inline constexpr size_t kMaxPartialPatternAliasExpansionDepth = 32;

// An aliased callable signature is still opaque: its return and parameter
// aliases would project through a lossy TemplateTypeArg representation. A
// nested alias-template-id is not opaque because the target syntax retains the
// nested specialization's declaration identity for the same substitution path.
// Both target walks use a small inline worklist. The traversal budget matches
// the alias-expansion depth bound; exceeding it stays opaque/fail-closed rather
// than silently reporting that no callable signature was found.
inline bool partialPatternAliasTargetHasCallableSignature(const TypeSpecifierNode& syntax) {
	TemplateVector<const TypeSpecifierNode*, 8> pending{&syntax};
	size_t visited = 0;
	while (!pending.empty()) {
		if (visited >= kMaxPartialPatternAliasExpansionDepth) {
			return true;
		}
		++visited;
		const TypeSpecifierNode& current = *pending.back();
		pending.pop_back();
		if (current.has_function_signature()) {
			return true;
		}
		if (!current.has_template_specialization()) {
			continue;
		}
		for (size_t index = 0; index < current.specialization_arg_count(); ++index) {
			if (current.specialization_arg_is_type(index)) {
				pending.push_back(&current.specialization_arg_type(index));
			}
		}
	}
	return false;
}

// An alias target that is an ordered template specialization can contain a
// nested alias-template-id below one of its type arguments. Such a use must
// keep its alias declaration identity so the partial-pattern expander can
// substitute the use-site arguments before expanding the nested alias; the
// identity lives on the nested specialization's published TemplateDeclId.
// An exhausted traversal budget routes through the dependent alias-identity
// path conservatively instead of silently claiming there was no nested alias.
inline bool partialPatternAliasTargetHasNestedAliasTemplateId(const TypeSpecifierNode& syntax) {
	TemplateVector<const TypeSpecifierNode*, 8> pending{&syntax};
	size_t visited = 0;
	while (!pending.empty()) {
		if (visited >= kMaxPartialPatternAliasExpansionDepth) {
			return true;
		}
		++visited;
		const TypeSpecifierNode& current = *pending.back();
		pending.pop_back();
		if (!current.has_template_specialization()) {
			continue;
		}
		for (size_t index = 0; index < current.specialization_arg_count(); ++index) {
			if (current.specialization_arg_is_type(index)) {
				const TypeSpecifierNode& argument = current.specialization_arg_type(index);
				if (argument.is_alias_template_specialization()) {
					return true;
				}
				pending.push_back(&argument);
			}
		}
	}
	return false;
}

// Expand alias-template-ids that occur inside the ordered type arguments of an
// alias target. Defined below after the component expander it delegates to.
inline void expandPartialPatternAliasTargetArgs(Parser& parser, TypeSpecifierNode& syntax, size_t depth);

inline bool expandPartialPatternAliasComponent(Parser& parser, TypeSpecifierNode& syntax, size_t depth) {
	if (!syntax.is_alias_template_specialization() || depth >= kMaxPartialPatternAliasExpansionDepth) {
		return false;
	}
	const TemplateDeclId alias_declaration = syntax.specialization_template_decl();
	if (!alias_declaration) {
		throw InternalError("partial-pattern alias specialization lost its declaration identity");
	}
	FrontendContext& context = requireFrontendContext();
	const std::optional<ASTNode> alias_pattern = context.templateDecls().primaryAliasPattern(alias_declaration);
	if (!alias_pattern.has_value() || !alias_pattern->is<TemplateAliasNode>()) {
		throw InternalError("partial-pattern alias specialization has no published alias declaration");
	}
	const TemplateAliasNode& alias_node = alias_pattern->as<TemplateAliasNode>();
	if (partialPatternAliasTargetHasCallableSignature(alias_node.target_type_node())) {
		return false;
	}
	const size_t argument_count = syntax.specialization_arg_count();
	if (argument_count != alias_node.template_parameters().size()) {
		return false;
	}
	std::vector<TemplateTypeArg> alias_arguments;
	alias_arguments.reserve(argument_count);
	for (size_t index = 0; index < argument_count; ++index) {
		if (!syntax.specialization_arg_is_type(index)) {
			return false;
		}
		TypeSpecifierNode argument_syntax = syntax.specialization_arg_type(index);
		while (expandPartialPatternAliasComponent(parser, argument_syntax, depth + 1)) {
		}
		alias_arguments.emplace_back(argument_syntax);
	}
	// Substitute before expanding nested aliases. Expanding first would consume
	// the nested alias's arguments in the alias declaration's own parameter
	// environment, leaving the use-site arguments unbound in the result.
	TypeSpecifierNode alias_target = alias_node.target_type_node();
	ASTNode substituted = parser.substituteTemplateParameters(ASTNode::emplace_node<TypeSpecifierNode>(alias_target),
		alias_node.template_parameters(), alias_arguments);
	if (!substituted.is<TypeSpecifierNode>()) {
		return false;
	}
	TypeSpecifierNode expanded = substituted.as<TypeSpecifierNode>();
	if (typeSpecifierPreservesSurfaceModifiers(syntax)) {
		applyOuterDeclaratorShapeForSubstitution(expanded, syntax);
	}
	while (expandPartialPatternAliasComponent(parser, expanded, depth + 1)) {
	}
	expandPartialPatternAliasTargetArgs(parser, expanded, depth + 1);
	syntax = std::move(expanded);
	return true;
}

// Expand alias-template-ids nested in the ordered type arguments of an alias
// target. The target syntax keeps each nested specialization's published
// TemplateDeclId, so a nested alias reaches the same substitution path as a
// top-level alias use rather than a spelling projection.
inline void expandPartialPatternAliasTargetArgs(Parser& parser, TypeSpecifierNode& syntax, size_t depth) {
	if (depth >= kMaxPartialPatternAliasExpansionDepth || !syntax.has_template_specialization()) {
		return;
	}
	for (size_t index = 0; index < syntax.specialization_arg_count(); ++index) {
		if (!syntax.specialization_arg_is_type(index)) {
			continue;
		}
		TypeSpecifierNode argument = syntax.specialization_arg_type(index);
		if (expandPartialPatternAliasComponent(parser, argument, depth + 1)) {
			syntax.specialization_arg_type(index) = std::move(argument);
		} else {
			expandPartialPatternAliasTargetArgs(parser, syntax.specialization_arg_type(index), depth + 1);
		}
	}
}

// Replace each expanded pattern argument with the structural shape the matcher
// and the canonical importer must agree on. The syntax nodes are the source of
// truth for both consumers, so one expansion serves both.
inline size_t expandPartialPatternAliasArguments(Parser& parser, TemplateArgumentVector& arguments, std::vector<ASTNode>& argument_syntax) {
	const size_t count = std::min(arguments.size(), argument_syntax.size());
	size_t expanded_count = 0;
	for (size_t index = 0; index < count; ++index) {
		if (!argument_syntax[index].is<TypeSpecifierNode>() || arguments[index].is_pack) {
			continue;
		}
		TypeSpecifierNode syntax = argument_syntax[index].as<TypeSpecifierNode>();
		if (!expandPartialPatternAliasComponent(parser, syntax, 0)) {
			// A materialized alias use is stamped from its published primary and
			// argument facts before canonical import. A dependent alias use can keep
			// the declaration's parameter spelling in a non-type slot while its
			// TypeInfo already carries the concrete use-site value; that slot is
			// restamped from the same facts instead of a spelling.
			if (!arguments[index].isTypeArgument()) continue;
			const TypeInfo* resolved = tryGetTypeInfo(syntax.type_index());
			if (resolved == nullptr && arguments[index].type_index.is_valid()) {
				resolved = tryGetTypeInfo(arguments[index].type_index);
			}
			if (resolved != nullptr &&
				tryRestampPatternNonTypeArgsFromTypeInfo(syntax, *resolved)) {
				argument_syntax[index] = ASTNode::emplace_node<TypeSpecifierNode>(std::move(syntax));
				continue;
			}
			// A concrete alias use can keep the alias token while its TypeInfo
			// carries the expanded template identity. Restamp that identity,
			// including non-type value arguments, so canonical import reads the
			// same shape as the matcher.
			if (arguments[index].is_dependent || resolved == nullptr ||
				!tryStampMaterializedClassTemplateType(syntax, *resolved, true)) {
				continue;
			}
			argument_syntax[index] = ASTNode::emplace_node<TypeSpecifierNode>(std::move(syntax));
			continue;
		}
		TemplateTypeArg expanded(syntax);
		expanded.is_pack = arguments[index].is_pack;
		arguments[index] = std::move(expanded);
		argument_syntax[index] = ASTNode::emplace_node<TypeSpecifierNode>(std::move(syntax));
		++expanded_count;
	}
	return expanded_count;
}

struct CanonicalPartialPatternOptions {
	bool allow_concept_constrained_parameters;
	bool allow_non_type_literal_arguments;
	bool allow_pack_parameters;
};

inline constexpr CanonicalPartialPatternOptions kCanonicalPartialPatternComplete{
	.allow_concept_constrained_parameters = true,
	.allow_non_type_literal_arguments = true,
	.allow_pack_parameters = true,
};

// The primary is only the alpha-normalization anchor; it does not bind the
// partial's body parameters. Captured syntax retains nested published primaries.
inline std::optional<TypeId> tryImportCanonicalPartialClassPattern(FrontendContext& context, TemplateDeclId primary,
	std::span<const TemplateParameterNode> parameters, std::span<const TemplateTypeArg> arguments,
	std::span<const ASTNode> argument_syntax, CanonicalPartialPatternOptions options) {
	if (!primary || parameters.empty() || arguments.empty() || (!argument_syntax.empty() && argument_syntax.size() != arguments.size())) {
		return std::nullopt;
	}
	for (const TemplateParameterNode& parameter : parameters) {
		// A concept constraint affects partial-specialization selection, not the
		// type identity of the parameter it constrains. Non-type *parameters* still
		// need dedicated canonical placeholder shapes.
		if (parameter.kind() != TemplateParameterKind::Type ||
			(parameter.is_variadic() && !options.allow_pack_parameters) ||
			(parameter.has_concept_constraint() && !options.allow_concept_constrained_parameters)) return std::nullopt;
	}
	CanonicalTypeTable& table = context.canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	MonotonicScratchArena& scratch = context.scratchArena();
	const ScratchArenaState scratch_mark = scratch.mark();
	auto scratch_scope = ScopeGuard([&scratch, scratch_mark]() { scratch.rollbackTo(scratch_mark); });
	if (arguments.size() > std::numeric_limits<size_t>::max() / sizeof(CanonicalTemplateArgument)) {
		throw InternalError("partial pattern argument count overflow");
	}
	void* argument_storage = scratch.allocate(arguments.size() * sizeof(CanonicalTemplateArgument), alignof(CanonicalTemplateArgument));
	CanonicalTemplateArgument* pattern_arguments = new (argument_storage) CanonicalTemplateArgument[arguments.size()]{};
	for (size_t index = 0; index < arguments.size(); ++index) {
		const TemplateTypeArg& argument = arguments[index];
		if (argument.member_pointer_kind != MemberPointerKind::None) return std::nullopt;
		if (argument.is_pack) {
			if (!options.allow_pack_parameters || !argument.isTypeArgument() || !argument.dependent_name.isValid()) {
				return std::nullopt;
			}
			size_t parameter_index = parameters.size();
			for (size_t candidate = 0; candidate < parameters.size(); ++candidate) {
				if (parameters[candidate].nameHandle() == argument.dependent_name) {
					parameter_index = candidate;
					break;
				}
			}
			if (parameter_index == parameters.size() || !parameters[parameter_index].is_variadic()) return std::nullopt;
			pattern_arguments[index] = CanonicalTemplateArgument::makeType(table.templateParameter(primary, static_cast<uint32_t>(parameter_index)));
			continue;
		}
		if (!argument.isTypeArgument()) {
			if (!options.allow_non_type_literal_arguments || !argument.is_value || argument.is_dependent ||
				argument.is_template_template_arg) return std::nullopt;
			const std::optional<TypeId> value = tryImportCanonicalValue(table, argument.valueIdentity());
			if (!value.has_value()) return std::nullopt;
			pattern_arguments[index] = CanonicalTemplateArgument::makeValue(*value);
			continue;
		}
		std::optional<TypeId> imported;
		if (argument_syntax.empty()) {
			const TypeSpecifierNode syntax = typeSpecifierFromTemplateTypeArgProjection(argument);
			imported = tryImportCanonicalPartialTypePattern(table, scratch, primary, parameters, syntax, argument.is_dependent);
		} else {
			if (!argument_syntax[index].is<TypeSpecifierNode>())
				return std::nullopt;
			imported = tryImportCanonicalPartialTypePattern(table, scratch, primary, parameters, argument_syntax[index].as<TypeSpecifierNode>(),
				argument.is_dependent);
		}
		if (!imported.has_value() || !table.dependsOnlyOnTemplateParameters(*imported, primary))
			return std::nullopt;
		pattern_arguments[index] = CanonicalTemplateArgument::makeType(*imported);
	}
	const TypeId pattern = table.templateSpecialization(primary, std::span<const CanonicalTemplateArgument>(pattern_arguments, arguments.size()));
	transaction.commit();
	return pattern;
}

// A concrete field must not retain dependent declarator components from its pattern.
// Unsupported argument environments leave the field unpublished rather than inventing identity.
inline TypeId substituteCanonicalStructMemberType(CanonicalTypeTable& table, TypeId pattern, TemplateDeclId environment,
	std::span<const TemplateTypeArg> arguments) {
	if (!pattern)
		return {};
	const bool needs_substitution = table.hasDependentTypeComponents(pattern);
	if (needs_substitution && !environment)
		return {};
	// Field publication supports structural declarators and class template
	// specializations. Lookup-dependent tips require a later producer boundary.
	std::vector<TypeId> pending{pattern};
	std::unordered_set<uint32_t> visited;
	while (!pending.empty()) {
		const TypeId current = pending.back();
		pending.pop_back();
		if (!visited.insert(current.value).second) continue;
		const CanonicalTypeNode node = table.node(current);
		switch (node.kind) {
		case CanonicalTypeKind::Builtin:
		case CanonicalTypeKind::Record:
		case CanonicalTypeKind::Enum:
			break;
		case CanonicalTypeKind::TemplateParameter:
			if (table.templateParameterDecl(current) != environment || table.templateParameterIndex(current) >= arguments.size()) return {};
			if (!arguments[table.templateParameterIndex(current)].isTypeArgument()) return {};
			break;
		case CanonicalTypeKind::NestedRecord:
		case CanonicalTypeKind::Qualified:
		case CanonicalTypeKind::Pointer:
		case CanonicalTypeKind::LValueReference:
		case CanonicalTypeKind::RValueReference:
		case CanonicalTypeKind::Array:
			pending.push_back(node.child);
			break;
		case CanonicalTypeKind::Function:
			pending.push_back(node.child);
			for (TypeId link = table.functionParameters(current); link; link = table.functionParameterNext(link)) {
				pending.push_back(table.functionParameterType(link));
			}
			break;
		case CanonicalTypeKind::MemberObjectPointer:
		case CanonicalTypeKind::MemberFunctionPointer:
			pending.push_back(table.memberPointerOwner(current));
			pending.push_back(node.child);
			break;
		case CanonicalTypeKind::TemplateSpecialization: {
			if (const TypeId owner = table.templateSpecializationOwner(current)) {
				pending.push_back(owner);
			}
			for (TypeId link = table.templateSpecializationArguments(current); link; link = table.templateArgumentNext(link)) {
				if (table.templateArgumentKind(link) == CanonicalTemplateArgKind::Type) {
					pending.push_back(table.templateArgumentType(link));
				} else if (table.templateArgumentKind(link) == CanonicalTemplateArgKind::NonType ||
					table.templateArgumentKind(link) == CanonicalTemplateArgKind::DependentTemplate) {
					// Opaque expressions do not expose parameter dependencies to the
					// canonical substitutor. Do not publish a pattern expression as concrete.
					return {};
				}
			}
			break;
		}
		default:
			return {};
		}
	}
	if (!needs_substitution) return pattern;
	CanonicalTypeTransaction transaction(table);
	std::vector<CanonicalTemplateArgument> canonical_arguments;
	canonical_arguments.reserve(arguments.size());
	for (const TemplateTypeArg& argument : arguments) {
		if (argument.is_pack || argument.is_dependent || argument.is_template_template_arg)
			return {};
		if (argument.is_value) {
			const std::optional<TypeId> value = tryImportCanonicalValue(table, argument.valueIdentity());
			if (!value.has_value())
				return {};
			canonical_arguments.push_back(CanonicalTemplateArgument::makeValue(*value));
		} else {
			const std::optional<TypeId> type = tryImportCanonicalTemplateTypeArgument(table, argument);
			if (!type.has_value())
				return {};
			canonical_arguments.push_back(CanonicalTemplateArgument::makeType(*type));
		}
	}
	const TypeId concrete = table.substitute(pattern, environment, canonical_arguments);
	if (table.hasDependentTypeComponents(concrete))
		return {};
	transaction.commit();
	return concrete;
}

inline std::span<CanonicalTemplateArgument> allocateCanonicalArgumentScratch(MonotonicScratchArena& scratch, size_t count) {
	if (count == 0) return {};
	if (count > std::numeric_limits<size_t>::max() / sizeof(CanonicalTemplateArgument)) {
		throw InternalError("canonical argument count overflow");
	}
	void* storage = scratch.allocate(count * sizeof(CanonicalTemplateArgument), alignof(CanonicalTemplateArgument));
	return {new (storage) CanonicalTemplateArgument[count], count};
}

inline TypeId substituteCanonicalFunctionTypeComponent(CanonicalTypeTable& table, MonotonicScratchArena& scratch, const FunctionType& pattern,
	const TemplateTypeArg& argument) {
	if (!pattern.template_parameter_decl || !argument.isTypeArgument() || argument.is_pack || pattern.is_pack_expansion) {
		return {};
	}
	CanonicalTypeTransaction transaction(table);
	TypeSpecifierNode pattern_type = typeSpecifierFromFunctionType(pattern);
	const std::optional<TypeId> imported_pattern = tryImportSupportedCanonical(table, pattern_type);
	if (!imported_pattern.has_value()) {
		return {};
	}
	const std::optional<TypeId> imported_argument = tryImportCanonicalTemplateTypeArgument(table, argument);
	if (!imported_argument.has_value()) {
		return {};
	}
	const size_t parameter_index = pattern.template_parameter_index;
	if (parameter_index == std::numeric_limits<size_t>::max()) {
		throw InternalError("callable component argument count overflow");
	}
	const size_t argument_count = parameter_index + 1;
	const ScratchArenaState scratch_mark = scratch.mark();
	auto scratch_scope = ScopeGuard([&scratch, scratch_mark]() { scratch.rollbackTo(scratch_mark); });
	std::span<CanonicalTemplateArgument> arguments = allocateCanonicalArgumentScratch(scratch, argument_count);
	for (uint32_t index = 0; index < pattern.template_parameter_index; ++index) {
		arguments[index] = CanonicalTemplateArgument::makeType(table.templateParameter(pattern.template_parameter_decl, index));
	}
	arguments[parameter_index] = CanonicalTemplateArgument::makeType(*imported_argument);
	const TypeId substituted = table.substitute(*imported_pattern, pattern.template_parameter_decl, arguments);
	transaction.commit();
	return substituted;
}

// Signature substitution mutates nested callable signatures in place. Copy every
// reachable nested signature first so a failed candidate never rewrites storage
// still owned by the caller. The worklist keeps deeply nested callables off the
// native stack.
inline void cloneCallableSignatureTree(FunctionSignature& signature) {
	const auto has_direct_nested = [](const FunctionSignature& current) {
		if (current.return_type().callable_signature) {
			return true;
		}
		return std::ranges::any_of(current.parameter_types(), [](const FunctionType& parameter) {
			return static_cast<bool>(parameter.callable_signature);
		});
	};
	if (!has_direct_nested(signature)) {
		return;
	}
	TemplateVector<FunctionSignature*, 4> pending;
	const auto own_types = [&pending](FunctionSignature& current) {
		if (current.return_type().callable_signature) {
			current.updateReturnType([&pending](FunctionType& type) {
				type.callable_signature = allocatePersistentFunctionSignature(*type.callable_signature);
				pending.push_back(type.callable_signature);
			});
		}
		const bool has_nested_parameter = std::ranges::any_of(current.parameter_types(), [](const FunctionType& parameter) {
			return static_cast<bool>(parameter.callable_signature);
		});
		if (!has_nested_parameter) {
			return;
		}
		current.updateParameterTypes([&pending](OverloadVector<FunctionType, 4>& parameters) {
			for (FunctionType& parameter : parameters) {
				if (!parameter.callable_signature) {
					continue;
				}
				parameter.callable_signature = allocatePersistentFunctionSignature(*parameter.callable_signature);
				pending.push_back(parameter.callable_signature);
			}
		});
	};
	own_types(signature);
	while (!pending.empty()) {
		FunctionSignature* current = pending.back();
		pending.pop_back();
		own_types(*current);
	}
}

template <typename ParamContainer, typename ArgContainer>
inline FunctionSignature substituteTemplateFunctionSignatureTypesImpl(FunctionSignature signature, const ParamContainer& template_params,
	const ArgContainer& template_args, CanonicalTypeTable* canonical_types, TemplateDeclId canonical_environment) {
	cloneCallableSignatureTree(signature);
	std::optional<CanonicalTypeTransaction> signature_transaction;
	if (canonical_types != nullptr) {
		signature_transaction.emplace(*canonical_types);
	}
	std::vector<CanonicalTemplateArgument> canonical_arguments;
	if (canonical_types != nullptr && canonical_environment) {
		// Import the entire environment before publishing its canonical identities.
		// A failed environment keeps the outer signature transaction open for the
		// legacy walk, but discards this local import prefix.
		CanonicalTypeTransaction transaction(*canonical_types);
		canonical_arguments.reserve(template_args.size());
		// Keep every argument position, including opaque non-type expression IDs.
		// Unsupported packs and unpublished argument identities remain deferred.
		for (const TemplateTypeArg& argument : template_args) {
			if (!argument.is_pack && argument.is_value && !argument.is_dependent) {
				const auto value_id = tryImportCanonicalValue(*canonical_types, argument.valueIdentity());
				if (value_id.has_value()) {
					canonical_arguments.push_back(CanonicalTemplateArgument::makeValue(*value_id));
					continue;
				}
			}
			if (!argument.is_pack && argument.is_value && argument.nttp_expr) {
				canonical_arguments.push_back(CanonicalTemplateArgument::makeNonType(argument.nttp_expr));
				continue;
			}
			const auto imported = tryImportCanonicalTemplateTypeArgument(*canonical_types, argument);
			if (!imported.has_value()) {
				canonical_environment = {};
				break;
			}
			canonical_arguments.push_back(CanonicalTemplateArgument::makeType(*imported));
		}
		if (canonical_environment)
			transaction.commit();
		else
			canonical_arguments.clear();
	}
	auto apply_template_argument = [&](FunctionType& type, const TemplateTypeArg& arg) {
		const TypeId canonical_substitution = canonical_types ? substituteCanonicalFunctionTypeComponent(*canonical_types, requireFrontendContext().scratchArena(), type, arg) : TypeId{};
		TypeSpecifierNode substituted_type = typeSpecifierFromTemplateTypeArgProjection(arg);
		substituted_type.set_type_index(canonicalizeConcreteTemplateArgumentTypeIndex(arg));
		tryBindPublishedTypeEntity(substituted_type);
		const TypeSpecifierNode pattern_type = typeSpecifierFromFunctionType(type);
		applyOuterDeclaratorShapeForSubstitution(substituted_type, pattern_type);
		FunctionType substituted = makeFunctionTypeFromSpecifier(substituted_type);
		substituted.canonical_type_id = canonical_substitution;
		if (canonical_substitution) {
			const CanonicalDeclaratorExport exported = exportCanonicalDeclarator(*canonical_types, canonical_substitution);
			const bool has_non_projectable_component = std::ranges::any_of(
				exported.components,
				[](const DeclaratorComponent& component) {
					return component.kind == DeclaratorComponentKind::Function || component.kind == DeclaratorComponentKind::MemberObjectPointer ||
						component.kind == DeclaratorComponentKind::MemberFunctionPointer;
				});
			if (exported.status == CanonicalTypeImportStatus::Supported && !has_non_projectable_component) {
				substituted.ordered_declarator_components.clear();
			}
		}
		substituted.is_pack_expansion = type.is_pack_expansion;
		if (arg.member_class_name.isValid()) {
			substituted.member_class_name = arg.member_class_name;
		} else if (type.member_class_name.isValid()) {
			substituted.member_class_name = type.member_class_name;
		}
		type = std::move(substituted);
	};
	std::vector<FunctionSignature*> pending_signatures;
	std::unordered_set<FunctionSignature*> visited_signatures;
	visited_signatures.insert(&signature);
	auto enqueue_callable_signature = [&](const FunctionType& type) {
		if (type.callable_signature && visited_signatures.insert(type.callable_signature).second) {
			pending_signatures.push_back(type.callable_signature);
		}
	};
	auto substitute_function_type = [&](FunctionType& type) {
		if (canonical_environment && type.canonical_type_id) {
			const TypeId substituted = canonical_types->resolveAliasTemplateSpecializations(canonical_types->substitute(type.canonical_type_id, canonical_environment, canonical_arguments));
			const CanonicalDeclaratorExport exported = exportCanonicalDeclarator(*canonical_types, substituted);
			TypeId base = exported.base;
			while (canonical_types->node(base).kind == CanonicalTypeKind::Qualified) {
				base = canonical_types->node(base).child;
			}
			const CanonicalTypeKind base_kind = canonical_types->node(base).kind;
			const bool has_callable_wrapper = std::ranges::any_of(exported.components, [](const DeclaratorComponent& component) {
				return component.kind == DeclaratorComponentKind::Function || component.kind == DeclaratorComponentKind::MemberFunctionPointer ||
					component.kind == DeclaratorComponentKind::MemberObjectPointer;
			});
			if (exported.status == CanonicalTypeImportStatus::Supported && !has_callable_wrapper &&
				(base_kind == CanonicalTypeKind::Builtin || base_kind == CanonicalTypeKind::Record || base_kind == CanonicalTypeKind::Enum)) {
				TypeSpecifierNode concrete = typeSpecifierFromFunctionType(type);
				concrete.clear_template_parameter_identity();
				concrete.clear_declarator_shape();
				applyCanonicalDeclaratorBase(concrete, *canonical_types, exported.base);
				concrete.set_ordered_declarator(exported.components);
				const bool is_pack_expansion = type.is_pack_expansion;
				type = makeFunctionTypeFromSpecifier(concrete);
				type.is_pack_expansion = is_pack_expansion;
			}
			type.canonical_type_id = substituted;
		}
		if (type.template_parameter_name.isValid()) {
			bool substituted = false;
			forEachNonPackTemplateParamArgBinding(template_params, template_args, [&](const TemplateParameterNode& param,
				const TemplateTypeArg& arg, size_t) {
					if (substituted || param.nameHandle() != type.template_parameter_name) {
						return;
					}
					if (!arg.isTypeArgument()) {
						throw InternalError("Function type component was bound to a non-type template argument");
					}
					apply_template_argument(type, arg);
					substituted = true;
				});
			if (!substituted) {
				enqueue_callable_signature(type);
				return;
			}
		} else {
			type.type_index = substituteTemplateParameterTypeIndex(type.type_index, template_params, template_args);
			// A substituted nominal component only carries a TypeIndex; bind its
			// published entity here so the canonical adapter never has to reach
			// into the compiler's type table during import.
			TypeSpecifierNode bound_component = typeSpecifierFromFunctionType(type);
			tryBindPublishedTypeEntity(bound_component);
			type.type_entity = bound_component.type_entity();
			if (bound_component.has_injected_class_declaration()) {
				type.injected_class_declaration = bound_component.injected_class_declaration();
			}
		}
		enqueue_callable_signature(type);
	};
	auto process_signature = [&](FunctionSignature& current) {
		if (current.hasStructuredTypes()) {
			current.updateReturnType(substitute_function_type);
		}
		if (!current.parameter_types().empty()) {
			current.updateParameterTypes([&](OverloadVector<FunctionType, 4>& parameter_types) {
				OverloadVector<FunctionType, 4> substituted_parameter_types;
				substituted_parameter_types.reserve(parameter_types.size());
				for (FunctionType& parameter_type : parameter_types) {
					bool expanded_pack = false;
					if (parameter_type.is_pack_expansion && parameter_type.template_parameter_name.isValid()) {
						size_t arg_index = 0;
						for (size_t param_index = 0; param_index < template_params.size(); ++param_index) {
							const TemplateParameterNode* template_param = tryGetTemplateParameterNode(template_params[param_index]);
							if (template_param == nullptr) {
								continue;
							}
							if (!template_param->is_variadic()) {
								++arg_index;
								continue;
							}
							const size_t remaining_args = arg_index < template_args.size() ? template_args.size() - arg_index : 0;
							const size_t required_after = countRequiredTemplateArgsAfter<ParamContainer, ArgContainer>(template_params, param_index + 1);
							const size_t pack_size = remaining_args > required_after ? remaining_args - required_after : 0;
							if (template_param->nameHandle() == parameter_type.template_parameter_name) {
								for (size_t pack_index = 0; pack_index < pack_size; ++pack_index) {
									FunctionType expanded_type = parameter_type;
									expanded_type.is_pack_expansion = false;
									apply_template_argument(expanded_type, template_args[arg_index + pack_index]);
									enqueue_callable_signature(expanded_type);
									substituted_parameter_types.push_back(std::move(expanded_type));
								}
								expanded_pack = true;
								break;
							}
							arg_index += pack_size;
						}
					}
					if (!expanded_pack) {
						substitute_function_type(parameter_type);
						substituted_parameter_types.push_back(std::move(parameter_type));
					}
				}
				parameter_types = std::move(substituted_parameter_types);
			});
		}
		current.return_type_index = substituteTemplateParameterTypeIndex(current.return_type_index, template_params, template_args);
		for (TypeIndex& parameter_type_index : current.parameter_type_indices) {
			parameter_type_index = substituteTemplateParameterTypeIndex(parameter_type_index, template_params, template_args);
		}
	};
	process_signature(signature);
	while (!pending_signatures.empty()) {
		FunctionSignature* pending = pending_signatures.back();
		pending_signatures.pop_back();
		process_signature(*pending);
	}
	if (signature_transaction) {
		signature_transaction->commit();
	}
	return signature;
}

template <typename ParamContainer, typename ArgContainer>
inline FunctionSignature substituteTemplateFunctionSignatureTypes(FunctionSignature signature, const ParamContainer& template_params,
	const ArgContainer& template_args) {
	return substituteTemplateFunctionSignatureTypesImpl(std::move(signature), template_params, template_args, nullptr, TemplateDeclId{});
}

template <typename ParamContainer, typename ArgContainer>
inline FunctionSignature substituteTemplateFunctionSignatureTypes(FunctionSignature signature, const ParamContainer& template_params,
	const ArgContainer& template_args, CanonicalTypeTable& canonical_types) {
	return substituteTemplateFunctionSignatureTypesImpl(std::move(signature), template_params, template_args, &canonical_types, TemplateDeclId{});
}

template <typename ParamContainer, typename ArgContainer>
inline FunctionSignature substituteTemplateFunctionSignatureTypes(FunctionSignature signature, const ParamContainer& template_params,
	const ArgContainer& template_args, CanonicalTypeTable& canonical_types, TemplateDeclId canonical_environment) {
	return substituteTemplateFunctionSignatureTypesImpl(std::move(signature), template_params, template_args, &canonical_types, canonical_environment);
}

template <typename ParamContainer, typename ArgContainer>
inline StringHandle substituteTemplateMemberFunctionOwner(
	StringHandle original_owner,
	const ParamContainer& template_params,
	const ArgContainer& template_args) {
	StringHandle substituted_owner = original_owner;
	// The declarator stores the scoped template-parameter handle as its owner.
	// Resolve that exact binding here while both the declaration and argument are
	// available; consumers must not rediscover an owner through symbol/name scans.
	forEachNonPackTemplateParamArgBinding(
		template_params,
		template_args,
		[&](const TemplateParameterNode& param, const TemplateTypeArg& arg, size_t) {
			if (param.kind() != TemplateParameterKind::Type ||
				param.nameHandle() != original_owner ||
				templateArgIsStructurallyDependent(arg)) {
				return;
			}
			if (!arg.isTypeArgument()) {
				throw InternalError(
					"Member-function-pointer owner was bound to a non-type template argument");
			}

			const TypeIndex owner_type_index =
				FlashCpp::canonicalizeTemplateIdentityTypeIndex(arg.type_index);
			const TypeInfo* owner_type_info = tryGetTypeInfo(owner_type_index);
			if (owner_type_info == nullptr) {
				throw InternalError(
					"Concrete member-function-pointer owner is missing canonical class type metadata");
			}
			if (!owner_type_info->isStruct()) {
				throw CompileError(
					"Member-function-pointer owner must be a class or union type");
			}
			substituted_owner = owner_type_info->name();
		});
	return substituted_owner;
}

template <typename MaterializeOwnerFn>
inline void substituteCanonicalMemberFunctionPointerOwner(
	TypeSpecifierNode& substituted_type,
	const TypeSpecifierNode& original_type,
	TemplateDeclId template_decl,
	std::span<const TemplateParameterNode> template_params,
	std::span<const TemplateTypeArg> template_args,
	MaterializeOwnerFn&& materialize_owner) {
	const bool has_member_function_owner = substituted_type.has_member_class() ||
		(substituted_type.has_function_signature() &&
		 substituted_type.function_signature().class_name.isValid());
	if (!substituted_type.has_function_signature() || !has_member_function_owner || !template_decl || template_params.empty() ||
		template_params.size() != template_args.size()) {
		return;
	}
	bool has_only_type_parameters = true;
	for (const TemplateParameterNode& param : template_params) {
		if (param.is_variadic()) {
			return;
		}
		has_only_type_parameters &= param.kind() == TemplateParameterKind::Type;
	}
	const TypeId original_owner = original_type.has_member_class_type_id()
		? original_type.member_class_type_id()
		: (substituted_type.has_member_class_type_id()
			? substituted_type.member_class_type_id()
			: TypeId{});
	if (original_owner && has_only_type_parameters) {
		FrontendContext& context = requireFrontendContext();
		CanonicalTypeTable& table = context.canonicalTypes();
		CanonicalTypeTransaction transaction(table);
		MonotonicScratchArena& scratch = context.scratchArena();
		const ScratchArenaState scratch_mark = scratch.mark();
		auto scratch_scope = ScopeGuard([&scratch, scratch_mark]() { scratch.rollbackTo(scratch_mark); });
		std::span<CanonicalTemplateArgument> canonical_args = allocateCanonicalArgumentScratch(scratch, template_args.size());
		for (size_t index = 0; index < template_args.size(); ++index) {
			const TemplateTypeArg& arg = template_args[index];
			if (!arg.isTypeArgument() || arg.is_pack ||
				templateArgIsStructurallyDependent(arg)) {
				return;
			}
			TypeSpecifierNode argument_type = typeSpecifierFromTemplateTypeArgProjection(arg);
			argument_type.set_type_index(canonicalizeConcreteTemplateArgumentTypeIndex(arg));
			const std::optional<TypeId> imported_argument = tryImportSupportedCanonical(table, argument_type);
			if (!imported_argument.has_value()) {
				return;
			}
			canonical_args[index] = CanonicalTemplateArgument::makeType(*imported_argument);
		}

		const TypeId substituted_owner = table.substitute(original_owner, template_decl, canonical_args);
		if (substituted_owner != original_owner) {
			substituted_type.set_member_class_type_id(substituted_owner);
			transaction.commit();
			return;
		}
	}

	const StringHandle original_owner_name = original_type.has_member_class()
		? original_type.member_class_name()
		: (original_type.has_function_signature()
			? original_type.function_signature().class_name
			: StringHandle{});
	const StringHandle substituted_owner_name = substituted_type.has_member_class()
		? substituted_type.member_class_name()
		: substituted_type.function_signature().class_name;
	const StringHandle owner_name = original_owner_name.isValid()
		? original_owner_name
		: substituted_owner_name;
	if (!owner_name.isValid()) {
		return;
	}
	const TypeInfo* owner_pattern = findTypeByName(owner_name);
	if (owner_pattern == nullptr || !owner_pattern->isTemplateInstantiation()) {
		return;
	}
	std::vector<TemplateTypeArg> concrete_owner_args = materializeTemplateArgs(
		*owner_pattern, template_params, template_args);
	for (const TemplateTypeArg& arg : concrete_owner_args) {
		if (templateArgIsStructurallyDependent(arg) || arg.is_pack) {
			return;
		}
	}
	const auto materialized_owner = materialize_owner(
		*owner_pattern,
		std::span<const TemplateTypeArg>(
			concrete_owner_args.data(), concrete_owner_args.size()));
	const TypeInfo* concrete_owner = materialized_owner.resolved_type_info;
	const StringHandle concrete_owner_name = materialized_owner.canonicalNameHandle();
	if (concrete_owner == nullptr || !concrete_owner_name.isValid()) {
		return;
	}
	substituted_type.set_member_class_name(concrete_owner_name);
	if (substituted_type.has_function_signature()) {
		FunctionSignature substituted_signature = substituted_type.function_signature();
		substituted_signature.class_name = concrete_owner_name;
		substituted_type.set_function_signature(std::move(substituted_signature));
	}
	// Replace a template-pattern owner TypeId before binding the concrete owner.
	substituted_type.set_member_class_type_id(TypeId{});
	tryBindPublishedMemberClassEntity(
		substituted_type,
		concrete_owner->registeredTypeIndex().withCategory(concrete_owner->typeEnum()));
}

template <typename ParamContainer, typename ArgContainer>
inline void materializeSubstitutedFunctionTypeMetadata(
	Parser& parser,
	TypeSpecifierNode& substituted_type,
	const TypeSpecifierNode& original_type,
	const ParamContainer& template_params,
	const ArgContainer& template_args) {
	normalizeSubstitutedTypeSpec(substituted_type);
	const ResolvedAliasTypeInfo substituted_alias =
		resolveAliasTypeInfo(substituted_type.type_index());
	const TypeCategory substituted_category = substituted_alias.type_index.is_valid()
		? substituted_alias.typeEnum()
		: substituted_type.type_index().category();
	if (substituted_category != TypeCategory::FunctionPointer &&
		substituted_category != TypeCategory::MemberFunctionPointer &&
		!substituted_type.has_function_signature() &&
		!(original_type.has_ordered_declarator() && original_type.has_function_signature())) {
		return;
	}
	TemplateParameterVector semantic_template_params;
	semantic_template_params.reserve(template_params.size());
	for (const auto& template_param_node : template_params) {
		const TemplateParameterNode* template_param =
			tryGetTemplateParameterNode(template_param_node);
		if (template_param != nullptr) {
			semantic_template_params.push_back(*template_param);
		}
	}

	std::optional<FunctionSignature> signature;
	std::optional<TypeSpecifierNode> resolved_decltype_type;
	if (substituted_type.has_function_signature()) {
		signature = substituted_type.function_signature();
	} else if (substituted_alias.function_signature.has_value()) {
		signature = substituted_alias.function_signature;
	} else if (original_type.has_function_signature()) {
		signature = original_type.function_signature();
	} else {
		const ResolvedAliasTypeInfo original_alias =
			resolveAliasTypeInfo(original_type.type_index());
		if (original_alias.function_signature.has_value()) {
			signature = original_alias.function_signature;
		} else {
			const TypeIndex binding_type_index = original_alias.type_index.is_valid()
				? original_alias.type_index
				: original_type.type_index();
			if (const auto* arg = findTemplateArgByRegisteredTypeIndex(
					binding_type_index, template_params, template_args)) {
				signature = arg->copyFunctionSignature();
			}
		}
	}
	if (!signature.has_value()) {
		const ResolvedAliasTypeInfo original_alias =
			resolveAliasTypeInfo(original_type.type_index());
		const TypeInfo* decltype_type_info = original_alias.terminal_type_info;
		if (decltype_type_info == nullptr) {
			decltype_type_info = tryGetTypeInfo(original_type.type_index());
		}
		const ASTNode* deferred_decltype_expression = decltype_type_info != nullptr
			? decltype_type_info->deferredDecltypeExpression()
			: nullptr;
		if (deferred_decltype_expression != nullptr) {
			// A dependent decltype alias keeps its callable metadata on the
			// deferred expression's resolved type, not on the alias placeholder.
			ASTNode substituted_expression = parser.substituteTemplateParameters(
				*deferred_decltype_expression,
				std::span<const TemplateParameterNode>(
					semantic_template_params.data(), semantic_template_params.size()),
				std::span<const TemplateTypeArg>(template_args.data(), template_args.size()));
			std::optional<TypeSpecifierNode> decltype_type =
				parser.get_expression_type(substituted_expression);
			if (decltype_type.has_value() &&
				decltype_type->category() == substituted_category &&
				decltype_type->has_function_signature()) {
				resolved_decltype_type = *decltype_type;
				signature = decltype_type->function_signature();
			}
		}
	}
	if (!signature.has_value()) {
		throw InternalError(
			"Concrete function pointer type is missing canonical FunctionSignature metadata");
	}
	FunctionSignature substituted_signature = parser.substituteTemplateFunctionSignature(
		*signature,
		std::span<const TemplateParameterNode>(
			semantic_template_params.data(), semantic_template_params.size()),
		std::span<const TemplateTypeArg>(template_args.data(), template_args.size()));
	if (substituted_category == TypeCategory::MemberFunctionPointer) {
		StringHandle original_owner = resolved_decltype_type.has_value() &&
			resolved_decltype_type->has_member_class()
			? resolved_decltype_type->member_class_name()
			: (substituted_type.has_member_class()
				? substituted_type.member_class_name()
				: substituted_signature.class_name);
		if (!original_owner.isValid()) {
			throw InternalError(
				"Concrete member function pointer is missing canonical owner metadata");
		}
		const StringHandle substituted_owner = resolved_decltype_type.has_value()
			? original_owner
			: substituteTemplateMemberFunctionOwner(
				original_owner, template_params, template_args);
		substituted_type.set_member_class_name(substituted_owner);
		if (resolved_decltype_type.has_value()) {
			applyMemberClassIdentityForSubstitution(substituted_type, *resolved_decltype_type);
		}
		substituted_signature.class_name = substituted_owner;
	}
	if (original_type.has_ordered_declarator() && !substituted_type.has_ordered_declarator()) {
		substituted_type.set_ordered_declarator(std::vector<DeclaratorComponent>(
			original_type.declarator_components().begin(), original_type.declarator_components().end()));
	}
	substituted_type.set_function_signature(substituted_signature);
}

inline std::optional<FunctionSignature> getCanonicalFunctionPointerSignature(
	const TypeSpecifierNode& type_spec) {
	const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(type_spec.type_index());
	const TypeCategory resolved_category = resolved_alias.type_index.is_valid()
		? resolved_alias.typeEnum()
		: type_spec.type_index().category();
	if (resolved_category != TypeCategory::FunctionPointer &&
		resolved_category != TypeCategory::MemberFunctionPointer) {
		return std::nullopt;
	}
	if (!type_spec.has_function_signature()) {
		throw InternalError(
			"Concrete function pointer type is missing canonical FunctionSignature metadata");
	}
	return type_spec.function_signature();
}

template <typename ParamContainer, typename ArgContainer>
inline void applyBoundTemplateArgMetadata(
	TypeSpecifierNode& substituted_type,
	const TypeSpecifierNode& original_type,
	const ParamContainer& template_params,
	const ArgContainer& template_args) {

	StringHandle type_name_handle = getStructuredTypeName(original_type);
	if (!type_name_handle.isValid())
		return;

	const auto* arg = findTemplateArgByName(type_name_handle.view(), template_params, template_args);
	if (arg == nullptr || arg->is_value) {
		return;
	}

	for (size_t i = 0; i < arg->pointer_depth; ++i) {
		CVQualifier cv = i < arg->pointer_cv_qualifiers.size()
			? arg->pointer_cv_qualifiers[i]
			: CVQualifier::None;
		substituted_type.add_pointer_level(cv);
	}
	substituted_type.set_reference_qualifier(collapseReferenceQualifiers(
		arg->ref_qualifier,
		substituted_type.reference_qualifier()));
	if (!substituted_type.has_member_class() && arg->member_class_name.isValid()) {
		substituted_type.set_member_class_name(arg->member_class_name);
	}
	if (!substituted_type.has_function_signature() && arg->hasFunctionSignature()) {
		substituted_type.set_function_signature(arg->functionSignature());
	}
	if (!substituted_type.is_array()) {
		const int resolved_size_bits = getTypeSpecSizeBits(substituted_type);
		if (resolved_size_bits > 0) {
			substituted_type.set_size_in_bits(resolved_size_bits);
		}
	}
}

template <typename TSubstituteFn, typename TOwnerDecl, typename TParams, typename TArgs>
TypeIndex resolveOwnerAliasTypeIndex(
	TSubstituteFn&& substitute_fn,
	const TOwnerDecl& owner_decl,
	const TypeSpecifierNode& original_type_spec,
	const TParams& tmpl_params,
	const TArgs& tmpl_args,
	TypeIndex current_type_index,
	TypeIndex instantiated_owner_type_index) {
	if (original_type_spec.type() != TypeCategory::UserDefined &&
		original_type_spec.type() != TypeCategory::TypeAlias &&
		original_type_spec.type() != TypeCategory::Template) {
		return current_type_index;
	}
	StringHandle type_name_handle = original_type_spec.token().handle();
	if (!type_name_handle.isValid()) {
		return current_type_index;
	}
	if (instantiated_owner_type_index.is_valid()) {
		if (const TypeInfo* owner_type_info = tryGetTypeInfo(instantiated_owner_type_index)) {
			StringHandle qualified_alias_name = StringTable::getOrInternStringHandle(
				StringBuilder()
					.append(StringTable::getStringView(owner_type_info->name()))
					.append("::")
					.append(StringTable::getStringView(type_name_handle))
					.commit());
			if (const TypeInfo* instantiated_alias = findTypeByName(qualified_alias_name);
				instantiated_alias != nullptr && instantiated_alias->isTypeAlias()) {
				const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(
					instantiated_alias->registeredTypeIndex().withCategory(
						instantiated_alias->typeEnum()));
				if (resolved_alias.type_index.is_valid() &&
					!typeIndexContainsDependentPlaceholder(resolved_alias.type_index)) {
					return resolved_alias.type_index.withCategory(resolved_alias.typeEnum());
				}
			}
		}
	}
	for (const auto& type_alias : owner_decl.type_aliases()) {
		if (type_alias.alias_name != type_name_handle ||
			!type_alias.type_node.template is<TypeSpecifierNode>()) {
			continue;
		}
		TypeIndex substituted_alias = substitute_fn(
			type_alias.type_node.template as<TypeSpecifierNode>(),
			tmpl_params,
			tmpl_args);
		if (substituted_alias.category() != TypeCategory::UserDefined || substituted_alias.is_valid()) {
			return substituted_alias.withCategory(substituted_alias.category());
		}
		break;
	}
	return current_type_index;
}

template <typename ParamContainer, typename ArgContainer, typename InstantiateFn>
inline TypeIndex resolveDependentMemberTemplatePlaceholderFromConcreteOwner(
	const TypeSpecifierNode& original_type_spec,
	const ParamContainer& template_params,
	const ArgContainer& template_args,
	InstantiateFn&& instantiate_class_template,
	TypeIndex substituted_type_index);

template <typename ParamContainer, typename ArgContainer, typename InstantiateFn>
inline const TypeInfo* materializeDependentQualifiedRecordOwner(
	const TypeInfo::DependentQualifiedNameRecord& dependent_record,
	const ParamContainer& template_params,
	const ArgContainer& template_args,
	InstantiateFn&& instantiate_class_template) {
	if (dependent_record.owner_name.isValid() &&
		!dependent_record.owner_template_arguments.empty()) {
		TemplateArgumentVector concrete_owner_args;
		concrete_owner_args.reserve(
			dependent_record.owner_template_arguments.size());
		bool owner_arguments_are_concrete = true;
		for (const TypeInfo::TemplateArgInfo& owner_arg :
			 dependent_record.owner_template_arguments) {
			TemplateTypeArg concrete_arg = materializeTemplateArg(
				owner_arg,
				template_params,
				template_args);
			if (concrete_arg.is_dependent ||
				concrete_arg.dependent_name.isValid() ||
				concrete_arg.dependent_expr.has_value()) {
				owner_arguments_are_concrete = false;
				break;
			}
			concrete_owner_args.push_back(std::move(concrete_arg));
		}

		if (owner_arguments_are_concrete) {
			if (std::optional<ASTNode> instantiated_owner =
					instantiate_class_template(
						StringTable::getStringView(dependent_record.owner_name),
						std::span<const TemplateTypeArg>(
							concrete_owner_args.data(),
							concrete_owner_args.size()),
						false);
				instantiated_owner.has_value() &&
				instantiated_owner->is<StructDeclarationNode>()) {
				if (const TypeInfo* owner_type_info = findTypeByName(
						instantiated_owner->as<StructDeclarationNode>().name())) {
					return owner_type_info;
				}
			}
		}
	}

	if (dependent_record.owner_type.is_valid()) {
		if (const TypeInfo* owner_type_info =
				tryGetTypeInfo(dependent_record.owner_type);
			owner_type_info != nullptr &&
			is_struct_type(owner_type_info->typeEnum())) {
			return owner_type_info;
		}
	}
	return nullptr;
}

template <typename ParamContainer, typename ArgContainer, typename InstantiateFn>
inline TypeIndex resolveDependentMemberTemplatePlaceholderFromConcreteOwnerArtifact(
	const ASTNode* original_type_node,
	const TypeSpecifierNode& original_type_spec,
	const ParamContainer& template_params,
	const ArgContainer& template_args,
	InstantiateFn&& instantiate_class_template,
	TypeIndex substituted_type_index);

template <typename ParserLike, typename ParamContainer, typename ArgContainer>
inline TypeIndex resolveDependentMemberTemplateSubstitutionArtifacts(
	ParserLike& parser,
	const ASTNode* original_type_node,
	const TypeSpecifierNode& original_type_spec,
	const ParamContainer& template_params,
	const ArgContainer& template_args,
	TypeIndex substituted_type_index,
	bool resolve_concrete_owner,
	bool resolve_concrete_owner_artifact,
	bool resolve_materialized_member_alias);

template <
	typename ParamContainer,
	typename ArgContainer,
	typename InstantiateFn,
	typename MaterializeMemberAliasFn>
inline TypeIndex resolveDependentMemberTemplateSubstitutionArtifacts(
	const ASTNode* original_type_node,
	const TypeSpecifierNode& original_type_spec,
	const ParamContainer& template_params,
	const ArgContainer& template_args,
	InstantiateFn&& instantiate_class_template,
	MaterializeMemberAliasFn&& materialize_member_alias,
	TypeIndex substituted_type_index,
	bool resolve_concrete_owner,
	bool resolve_concrete_owner_artifact,
	bool resolve_materialized_member_alias) {
	if (resolve_concrete_owner) {
		substituted_type_index =
			resolveDependentMemberTemplatePlaceholderFromConcreteOwner(
				original_type_spec,
				template_params,
				template_args,
				instantiate_class_template,
				substituted_type_index);
	}
	if (resolve_concrete_owner_artifact) {
		substituted_type_index =
			resolveDependentMemberTemplatePlaceholderFromConcreteOwnerArtifact(
				original_type_node,
				original_type_spec,
				template_params,
				template_args,
				instantiate_class_template,
				substituted_type_index);
	}
	if (resolve_materialized_member_alias) {
		if (const TypeInfo* materialized_member_alias =
				materialize_member_alias(
					original_type_spec,
					template_params,
					template_args)) {
			substituted_type_index =
				materialized_member_alias->registeredTypeIndex().withCategory(
					materialized_member_alias->typeEnum());
		}
	}
	return substituted_type_index;
}

template <typename ParserLike, typename ParamContainer, typename ArgContainer>
inline TypeIndex resolveDependentMemberTemplateSubstitutionArtifacts(
	ParserLike& parser,
	const ASTNode* original_type_node,
	const TypeSpecifierNode& original_type_spec,
	const ParamContainer& template_params,
	const ArgContainer& template_args,
	TypeIndex substituted_type_index,
	bool resolve_concrete_owner,
	bool resolve_concrete_owner_artifact,
	bool resolve_materialized_member_alias) {
	return resolveDependentMemberTemplateSubstitutionArtifacts(
		original_type_node,
		original_type_spec,
		template_params,
		template_args,
		[&parser](
			std::string_view template_name,
			std::span<const TemplateTypeArg> instantiation_args,
			bool force_eager) {
			return parser.try_instantiate_class_template(template_name, instantiation_args, force_eager).declaration;
		},
		[&parser](
			const TypeSpecifierNode& type_spec,
			const auto& params,
			const auto& args) {
			return parser.materializeInstantiatedMemberAliasTarget(
				type_spec,
				std::span<const TemplateParameterNode>(params.data(), params.size()),
				std::span<const TemplateTypeArg>(args.data(), args.size()));
		},
		substituted_type_index,
		resolve_concrete_owner,
		resolve_concrete_owner_artifact,
		resolve_materialized_member_alias);
}

inline TypeIndex resolveDependentMemberPlaceholderFromOwnerArtifact(
	const TypeSpecifierNode& original_type_spec,
	TypeIndex substituted_type_index) {
	if (!substituted_type_index.is_valid()) {
		return substituted_type_index;
	}
	const TypeInfo* owner_type_info = tryGetTypeInfo(substituted_type_index);
	if (owner_type_info == nullptr ||
		!is_struct_type(owner_type_info->typeEnum())) {
		return substituted_type_index;
	}

	const TypeInfo* original_type_info = nullptr;
	if (original_type_spec.type_index().is_valid()) {
		original_type_info = tryGetTypeInfo(original_type_spec.type_index());
	}
	const TypeInfo::DependentQualifiedNameRecord* dependent_record =
		original_type_info != nullptr && original_type_info->hasDependentQualifiedName()
			? original_type_info->dependentQualifiedName()
			: nullptr;

	StringBuilder qualified_member_name_builder;
	qualified_member_name_builder.append(
		StringTable::getStringView(owner_type_info->name()));
	bool appended_member = false;
	if (dependent_record != nullptr && !dependent_record->member_chain.empty()) {
		for (const auto& member : dependent_record->member_chain) {
			if (!member.name.isValid()) {
				qualified_member_name_builder.reset();
				return substituted_type_index;
			}
			if (member.has_template_arguments) {
				// Cannot instantiate a member template alias here (no template params/args
				// available in the non-template overload). Reset the in-progress builder
				// and return the best available type - the original dependent placeholder
				// if one exists, so downstream template-aware callers can finish resolution.
				qualified_member_name_builder.reset();
				return original_type_spec.type_index().is_valid()
					? original_type_spec.type_index()
					: substituted_type_index;
			}
			qualified_member_name_builder.append("::");
			qualified_member_name_builder.append(StringTable::getStringView(member.name));
			appended_member = true;
		}
	} else {
		std::string_view member_suffix;
		if (original_type_info != nullptr && original_type_info->name().isValid()) {
			std::string_view original_type_name =
				StringTable::getStringView(original_type_info->name());
			if (size_t scope_pos = original_type_name.find("::");
				scope_pos != std::string_view::npos) {
				member_suffix = original_type_name.substr(scope_pos + 2);
			}
		}
		const std::string_view token_name = original_type_spec.token().value();
		if (member_suffix.empty()) {
			member_suffix = token_name;
		}
		if (member_suffix.empty()) {
			qualified_member_name_builder.reset();
			return substituted_type_index;
		}
		if (member_suffix.find("::") == std::string_view::npos) {
			qualified_member_name_builder.append("::");
			qualified_member_name_builder.append(member_suffix);
			appended_member = true;
		} else {
			size_t start = 0;
			while (start < member_suffix.size()) {
				size_t sep = member_suffix.find("::", start);
				std::string_view component = sep == std::string_view::npos
					? member_suffix.substr(start)
					: member_suffix.substr(start, sep - start);
				if (!component.empty()) {
					qualified_member_name_builder.append("::");
					qualified_member_name_builder.append(component);
					appended_member = true;
				}
				if (sep == std::string_view::npos) {
					break;
				}
				start = sep + 2;
			}
		}
	}

	if (!appended_member) {
		qualified_member_name_builder.reset();
		return substituted_type_index;
	}

	const std::string_view qualified_member_name = qualified_member_name_builder.commit();
	if (qualified_member_name.empty()) {
		return substituted_type_index;
	}

	const TypeInfo* resolved_member_type_info = findTypeByName(
		StringTable::getOrInternStringHandle(qualified_member_name));
	if (resolved_member_type_info == nullptr) {
		return substituted_type_index;
	}

	const TypeIndex resolved_type_index = resolved_member_type_info->registeredTypeIndex().withCategory(
		resolved_member_type_info->typeEnum());
	if (!resolved_type_index.is_valid()) {
		return substituted_type_index;
	}

	const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(resolved_type_index);
	if (resolved_alias.type_index.is_valid()) {
		return resolved_alias.type_index.withCategory(resolved_alias.typeEnum());
	}
	return resolved_type_index;
}

inline TypeIndex resolveDependentMemberPlaceholderFromOwnerArtifact(
	const ASTNode& original_type_node,
	const TypeSpecifierNode& original_type_spec,
	TypeIndex substituted_type_index) {
	TypeIndex resolved_type_index = resolveDependentMemberPlaceholderFromOwnerArtifact(
		original_type_spec,
		substituted_type_index);
	if (!resolved_type_index.is_valid()) {
		return resolved_type_index;
	}

	const TypeInfo* owner_type_info = tryGetTypeInfo(resolved_type_index);
	if (owner_type_info == nullptr ||
		!is_struct_type(owner_type_info->typeEnum())) {
		return resolved_type_index;
	}

	StringHandle member_name{};
	if (original_type_node.is<QualifiedIdentifierNode>()) {
		member_name = original_type_node.as<QualifiedIdentifierNode>().nameHandle();
	} else if (original_type_node.is<ExpressionNode>()) {
		const ExpressionNode& expr = original_type_node.as<ExpressionNode>();
		if (const auto* qualified = std::get_if<QualifiedIdentifierNode>(&expr)) {
			member_name = qualified->nameHandle();
		}
	}
	if (!member_name.isValid()) {
		member_name = original_type_spec.token().handle();
	}
	if (!member_name.isValid() || member_name == owner_type_info->name()) {
		return resolved_type_index;
	}

	StringBuilder qualified_member_name_builder;
	qualified_member_name_builder
		.append(StringTable::getStringView(owner_type_info->name()))
		.append("::")
		.append(StringTable::getStringView(member_name));
	const std::string_view qualified_member_name = qualified_member_name_builder.commit();
	const TypeInfo* resolved_member_type_info = findTypeByName(
		StringTable::getOrInternStringHandle(qualified_member_name));
	if (resolved_member_type_info == nullptr) {
		return resolved_type_index;
	}

	const TypeIndex resolved_member_type_index =
		resolved_member_type_info->registeredTypeIndex().withCategory(
			resolved_member_type_info->typeEnum());
	const ResolvedAliasTypeInfo resolved_alias =
		resolveAliasTypeInfo(resolved_member_type_index);
	return resolved_alias.type_index.is_valid()
		? resolved_alias.type_index.withCategory(resolved_alias.typeEnum())
		: resolved_member_type_index;
}

template <typename NameContainer, typename ArgInfoContainer>
inline std::optional<TypeIndex> resolveStampedOuterTemplateBindingType(
	const NameContainer& outer_param_names,
	const ArgInfoContainer& outer_arg_infos,
	StringHandle dependent_owner_name) {
	if (!dependent_owner_name.isValid()) {
		return std::nullopt;
	}
	for (size_t i = 0;
		 i < outer_param_names.size() && i < outer_arg_infos.size();
		 ++i) {
		if (outer_param_names[i] != dependent_owner_name ||
			outer_arg_infos[i].is_value) {
			continue;
		}
		return outer_arg_infos[i].type_index.withCategory(
			outer_arg_infos[i].typeEnum());
	}
	return std::nullopt;
}

template <typename NameContainer, typename ArgInfoContainer>
inline std::optional<TypeIndex> resolveDependentPlaceholderFromOuterBindings(
	const TypeInfo* type_info,
	const NameContainer& outer_param_names,
	const ArgInfoContainer& outer_arg_infos) {
	if (type_info == nullptr || !type_info->isDependentPlaceholder()) {
		return std::nullopt;
	}
	const auto* dependent_record = type_info->dependentQualifiedName();
	if (dependent_record == nullptr || !dependent_record->owner_name.isValid()) {
		return std::nullopt;
	}
	return resolveStampedOuterTemplateBindingType(
		outer_param_names,
		outer_arg_infos,
		dependent_record->owner_name);
}

template <typename ParamContainer, typename ArgContainer>
inline std::optional<TypeIndex> resolveDependentPlaceholderFromTemplateParams(
	const TypeInfo* type_info,
	const ParamContainer& tmpl_params,
	const ArgContainer& tmpl_args) {
	if (type_info == nullptr) {
		return std::nullopt;
	}
	const TypeInfo* dependent_type_info = type_info;
	if (!dependent_type_info->isDependentPlaceholder()) {
		const ResolvedAliasTypeInfo resolved_alias =
			resolveAliasTypeInfo(type_info->registeredTypeIndex().withCategory(type_info->typeEnum()));
		if (resolved_alias.terminal_type_info != nullptr &&
			resolved_alias.terminal_type_info->isDependentPlaceholder()) {
			dependent_type_info = resolved_alias.terminal_type_info;
		}
	}
	if (!dependent_type_info->isDependentPlaceholder()) {
		return std::nullopt;
	}
	const auto* dependent_record = dependent_type_info->dependentQualifiedName();
	if (dependent_record == nullptr || !dependent_record->owner_name.isValid()) {
		return std::nullopt;
	}
	for (size_t i = 0; i < tmpl_params.size() && i < tmpl_args.size(); ++i) {
		const TemplateParameterNode* template_param = tryGetTemplateParameterNode(tmpl_params[i]);
		if (template_param == nullptr ||
			template_param->nameHandle() != dependent_record->owner_name ||
			tmpl_args[i].is_value) {
			continue;
		}
		return tmpl_args[i].type_index.withCategory(tmpl_args[i].typeEnum());
	}
	return std::nullopt;
}

template <typename ArgContainer>
inline const TypeInfo* findUniqueStructOwnerTypeFromTemplateArgs(
	const ArgContainer& template_args) {
	const TypeInfo* unique_owner_type_info = nullptr;
	for (size_t i = 0; i < template_args.size(); ++i) {
		if (template_args[i].is_value) {
			continue;
		}
		const TypeInfo* candidate_owner_info =
			tryGetTypeInfo(template_args[i].type_index);
		if (candidate_owner_info == nullptr ||
			!is_struct_type(candidate_owner_info->typeEnum())) {
			continue;
		}
		if (unique_owner_type_info != nullptr) {
			return nullptr;
		}
		unique_owner_type_info = candidate_owner_info;
	}
	return unique_owner_type_info;
}

template <typename ParamContainer, typename ArgContainer, typename InstantiateFn>
inline TypeIndex resolveDependentMemberTemplatePlaceholderFromConcreteOwner(
	const TypeSpecifierNode& original_type_spec,
	const ParamContainer& template_params,
	const ArgContainer& template_args,
	InstantiateFn&& instantiate_class_template,
	TypeIndex substituted_type_index) {
	if (!substituted_type_index.is_valid()) {
		return substituted_type_index;
	}

	const TypeInfo* owner_type_info = tryGetTypeInfo(substituted_type_index);
	if (owner_type_info == nullptr || !is_struct_type(owner_type_info->typeEnum())) {
		return substituted_type_index;
	}

	const TypeInfo* original_type_info = nullptr;
	if (original_type_spec.type_index().is_valid()) {
		original_type_info = tryGetTypeInfo(original_type_spec.type_index());
	}
	const TypeInfo* template_source_type_info = original_type_info;
	if (template_source_type_info != nullptr &&
		!template_source_type_info->isTemplateInstantiation()) {
		const ResolvedAliasTypeInfo resolved_original_alias =
			resolveAliasTypeInfo(
				template_source_type_info->registeredTypeIndex().withCategory(
					template_source_type_info->typeEnum()));
		if (resolved_original_alias.terminal_type_info != nullptr) {
			template_source_type_info = resolved_original_alias.terminal_type_info;
		}
	}
	const TypeInfo::DependentQualifiedNameRecord* dependent_record =
		template_source_type_info != nullptr && template_source_type_info->isDependentPlaceholder()
			? template_source_type_info->dependentQualifiedName()
			: nullptr;
	if (dependent_record == nullptr || dependent_record->member_chain.empty()) {
		return substituted_type_index;
	}
	if (const TypeInfo* recorded_owner_type_info =
			materializeDependentQualifiedRecordOwner(
				*dependent_record,
				template_params,
				template_args,
				instantiate_class_template);
		recorded_owner_type_info != nullptr) {
		owner_type_info = recorded_owner_type_info;
	}

	const TypeInfo* current_type_info = owner_type_info;
	for (const auto& member : dependent_record->member_chain) {
		if (!member.name.isValid()) {
			return substituted_type_index;
		}

		if (member.has_template_arguments) {
			TemplateArgumentVector concrete_template_args;
			concrete_template_args.reserve(member.template_arguments.size());
			for (const auto& arg_info : member.template_arguments) {
				TemplateTypeArg concrete_arg =
					materializeTemplateArg(arg_info, template_params, template_args);
				if (!concrete_arg.is_value && concrete_arg.type_index.is_valid()) {
					if (const TypeInfo* concrete_type_info =
							tryGetTypeInfo(concrete_arg.type_index);
						concrete_type_info != nullptr) {
						concrete_arg.type_index =
							concrete_type_info->registeredTypeIndex().withCategory(
								concrete_type_info->typeEnum());
						concrete_arg.setCategory(concrete_type_info->typeEnum());
					}
				}
				concrete_template_args.push_back(std::move(concrete_arg));
			}

			const std::string_view current_name =
				StringTable::getStringView(current_type_info->name());
			if (current_name.empty()) {
				return substituted_type_index;
			}
			const std::string_view member_name = StringTable::getStringView(member.name);
			const StringHandle template_name = buildQualifiedName(current_name, member_name);
			std::optional<ASTNode> instantiated_member_template =
				instantiate_class_template(
					StringTable::getStringView(template_name),
					std::span<const TemplateTypeArg>(
						concrete_template_args.data(),
						concrete_template_args.size()),
					false);
			if (!instantiated_member_template.has_value() ||
				!instantiated_member_template->is<StructDeclarationNode>()) {
				return substituted_type_index;
			}

			const StringHandle instantiated_name =
				instantiated_member_template->as<StructDeclarationNode>().name();
			current_type_info = findTypeByName(instantiated_name);
		} else {
			const std::string_view current_name =
				StringTable::getStringView(current_type_info->name());
			if (current_name.empty()) {
				return substituted_type_index;
			}
			const std::string_view member_name = StringTable::getStringView(member.name);
			current_type_info = findTypeByName(buildQualifiedName(current_name, member_name));
		}

		if (current_type_info == nullptr) {
			return substituted_type_index;
		}
	}

	return current_type_info->registeredTypeIndex().withCategory(current_type_info->typeEnum());
}

template <typename ParamContainer, typename ArgContainer, typename InstantiateFn>
inline TypeIndex resolveDependentMemberTemplatePlaceholderFromConcreteOwnerArtifact(
	const ASTNode* original_type_node,
	const TypeSpecifierNode& original_type_spec,
	const ParamContainer& template_params,
	const ArgContainer& template_args,
	InstantiateFn&& instantiate_class_template,
	TypeIndex substituted_type_index) {
	if (!substituted_type_index.is_valid()) {
		return substituted_type_index;
	}

	const TypeInfo* original_type_info = nullptr;
	if (original_type_spec.type_index().is_valid()) {
		original_type_info = tryGetTypeInfo(original_type_spec.type_index());
	}
	const TypeInfo* template_source_type_info = original_type_info;
	if (template_source_type_info != nullptr &&
		!template_source_type_info->isTemplateInstantiation()) {
		const ResolvedAliasTypeInfo resolved_original_alias =
			resolveAliasTypeInfo(
				template_source_type_info->registeredTypeIndex().withCategory(
					template_source_type_info->typeEnum()));
		if (resolved_original_alias.terminal_type_info != nullptr) {
			template_source_type_info = resolved_original_alias.terminal_type_info;
		}
	}
	const TypeInfo::DependentQualifiedNameRecord* dependent_record =
		template_source_type_info != nullptr && template_source_type_info->isDependentPlaceholder()
			? template_source_type_info->dependentQualifiedName()
			: nullptr;
	if (dependent_record == nullptr && original_type_info != nullptr) {
		const ResolvedAliasTypeInfo resolved_alias =
			resolveAliasTypeInfo(original_type_info->registeredTypeIndex().withCategory(original_type_info->typeEnum()));
		if (resolved_alias.terminal_type_info != nullptr &&
			resolved_alias.terminal_type_info->hasDependentQualifiedName()) {
			dependent_record = resolved_alias.terminal_type_info->dependentQualifiedName();
		}
	}
	if (dependent_record == nullptr) {
		if (const TypeInfo* substituted_type_info = tryGetTypeInfo(substituted_type_index);
			substituted_type_info != nullptr && substituted_type_info->hasDependentQualifiedName()) {
			dependent_record = substituted_type_info->dependentQualifiedName();
		}
	}
	if (dependent_record == nullptr && original_type_node != nullptr) {
		if (original_type_node->is<QualifiedIdentifierNode>()) {
			dependent_record =
				original_type_node->as<QualifiedIdentifierNode>().dependentQualifiedName();
		} else if (original_type_node->is<ExpressionNode>()) {
			const ExpressionNode& expr = original_type_node->as<ExpressionNode>();
			if (const auto* qualified = std::get_if<QualifiedIdentifierNode>(&expr)) {
				dependent_record = qualified->dependentQualifiedName();
			}
		}
	}
	if (dependent_record != nullptr &&
		!dependent_record->member_chain.empty() &&
		dependent_record->member_chain.back().has_template_arguments) {
		if (const TypeInfo* resolved_member_type =
				tryGetTypeInfo(substituted_type_index);
			resolved_member_type != nullptr &&
			!resolved_member_type->isDependentMemberType() &&
			!resolved_member_type->hasDependentQualifiedName()) {
			return substituted_type_index;
		}
	}
	if (template_source_type_info != nullptr) {
		std::string_view base_template_name =
			template_source_type_info->isTemplateInstantiation()
				? StringTable::getStringView(template_source_type_info->baseTemplateName())
				: std::string_view{};
		std::string_view owner_name;
		std::string_view member_template_name;
		const size_t owner_sep = base_template_name.rfind("::");
		if (owner_sep != std::string_view::npos) {
			owner_name = base_template_name.substr(0, owner_sep);
			member_template_name = base_template_name.substr(owner_sep + 2);
		} else {
			std::string_view original_type_name =
				StringTable::getStringView(template_source_type_info->name());
			const size_t hash_pos = original_type_name.find('$');
			if (hash_pos != std::string_view::npos) {
				member_template_name = original_type_name.substr(0, hash_pos);
			}
		}
		if (owner_name.empty() &&
			dependent_record != nullptr &&
			dependent_record->owner_name.isValid()) {
			owner_name = StringTable::getStringView(dependent_record->owner_name);
		}
		if (dependent_record != nullptr &&
			dependent_record->owner_name.isValid()) {
			std::string_view dependent_owner_name =
				StringTable::getStringView(dependent_record->owner_name);
			if (size_t dependent_owner_sep = dependent_owner_name.rfind("::");
				dependent_owner_sep != std::string_view::npos) {
				if (member_template_name.empty()) {
					member_template_name =
						dependent_owner_name.substr(dependent_owner_sep + 2);
				}
				owner_name = dependent_owner_name.substr(0, dependent_owner_sep);
			}
		}
		if (!member_template_name.empty()) {
			auto try_resolve_for_owner = [&](const TypeInfo* owner_type_info) -> TypeIndex {
				if (owner_type_info != nullptr && is_struct_type(owner_type_info->typeEnum())) {
					TemplateArgumentVector concrete_template_args;
					std::span<const TypeInfo::TemplateArgInfo> owner_template_args =
						(dependent_record != nullptr &&
						 !dependent_record->owner_template_arguments.empty())
							? std::span<const TypeInfo::TemplateArgInfo>(
								  dependent_record->owner_template_arguments.data(),
								  dependent_record->owner_template_arguments.size())
							: std::span<const TypeInfo::TemplateArgInfo>(
								  template_source_type_info->templateArgs().data(),
								  template_source_type_info->templateArgs().size());
					concrete_template_args.reserve(owner_template_args.size());
					for (const auto& arg_info : owner_template_args) {
						TemplateTypeArg concrete_arg =
							materializeTemplateArg(arg_info, template_params, template_args);
						if (concrete_arg.is_dependent ||
							concrete_arg.dependent_name.isValid() ||
							concrete_arg.dependent_expr.has_value()) {
							return substituted_type_index;
						}
						concrete_template_args.push_back(std::move(concrete_arg));
					}
					const std::string_view owner_name_view =
						StringTable::getStringView(owner_type_info->name());
					const StringHandle concrete_template_name =
						buildQualifiedName(owner_name_view, member_template_name);
					std::optional<ASTNode> instantiated_member_template =
						instantiate_class_template(
							StringTable::getStringView(concrete_template_name),
							std::span<const TemplateTypeArg>(
								concrete_template_args.data(),
								concrete_template_args.size()),
							false);
					if (instantiated_member_template.has_value() &&
						instantiated_member_template->is<StructDeclarationNode>()) {
						std::string_view instantiated_name =
							StringTable::getStringView(
								instantiated_member_template->as<StructDeclarationNode>().name());
						StringHandle qualified_instantiated_name;
						if (instantiated_name.find("::") == std::string_view::npos) {
							qualified_instantiated_name =
								buildQualifiedName(owner_name_view, instantiated_name);
						}
						std::string_view original_type_name =
							StringTable::getStringView(original_type_info->name());
						const size_t member_sep = original_type_name.rfind("::");
						const std::string_view terminal_member =
							member_sep != std::string_view::npos
								? original_type_name.substr(member_sep + 2)
								: std::string_view{};
						if (!terminal_member.empty()) {
							auto lookup_member_type = [&](std::string_view instantiated_owner_name) -> const TypeInfo* {
								if (instantiated_owner_name.empty()) {
									return nullptr;
								}
								return findTypeByName(buildQualifiedName(instantiated_owner_name, terminal_member));
							};
							const TypeInfo* member_type_info =
								lookup_member_type(StringTable::getStringView(qualified_instantiated_name));
							if (member_type_info == nullptr) {
								member_type_info = lookup_member_type(instantiated_name);
							}
							if (member_type_info != nullptr) {
								return member_type_info->registeredTypeIndex().withCategory(
									member_type_info->typeEnum());
							}
						}
					}
				}
				return TypeIndex{};
			};
			if (!owner_name.empty()) {
				for (size_t i = 0; i < template_params.size() && i < template_args.size(); ++i) {
					const TemplateParameterNode* template_param =
						tryGetTemplateParameterNode(template_params[i]);
					if (template_param == nullptr ||
						StringTable::getStringView(template_param->nameHandle()) != owner_name ||
						template_args[i].is_value) {
						continue;
					}
					TypeIndex resolved = try_resolve_for_owner(tryGetTypeInfo(template_args[i].type_index));
					if (resolved.is_valid()) {
						return resolved;
					}
					break;
				}
			} else {
				const TypeInfo* unique_owner_type_info =
					findUniqueStructOwnerTypeFromTemplateArgs(template_args);
				if (unique_owner_type_info != nullptr) {
					TypeIndex resolved = try_resolve_for_owner(unique_owner_type_info);
					if (resolved.is_valid()) {
						return resolved;
					}
				}
			}
		}
	}
	if (dependent_record == nullptr || dependent_record->member_chain.empty()) {
		return substituted_type_index;
	}

	const TypeInfo* owner_type_info = tryGetTypeInfo(substituted_type_index);
	if (owner_type_info == nullptr || !is_struct_type(owner_type_info->typeEnum())) {
		owner_type_info = nullptr;
		if (dependent_record->owner_name.isValid()) {
			for (size_t i = 0; i < template_params.size() && i < template_args.size(); ++i) {
				const TemplateParameterNode* template_param =
					tryGetTemplateParameterNode(template_params[i]);
				if (template_param == nullptr ||
					template_param->nameHandle() != dependent_record->owner_name ||
					template_args[i].is_value) {
					continue;
				}
				owner_type_info = tryGetTypeInfo(template_args[i].type_index);
				break;
			}
		}
		if (owner_type_info == nullptr || !is_struct_type(owner_type_info->typeEnum())) {
			return substituted_type_index;
		}
	}
	if (const TypeInfo* recorded_owner_type_info =
			materializeDependentQualifiedRecordOwner(
				*dependent_record,
				template_params,
				template_args,
				instantiate_class_template);
		recorded_owner_type_info != nullptr) {
		owner_type_info = recorded_owner_type_info;
	}

	const TypeInfo* current_type_info = owner_type_info;
	std::string_view current_lookup_name = StringTable::getStringView(owner_type_info->name());
	for (const auto& member : dependent_record->member_chain) {
		if (!member.name.isValid()) {
			return substituted_type_index;
		}

		if (member.has_template_arguments) {
			TemplateArgumentVector concrete_template_args;
			concrete_template_args.reserve(member.template_arguments.size());
			for (const auto& arg_info : member.template_arguments) {
				TemplateTypeArg concrete_arg =
					materializeTemplateArg(arg_info, template_params, template_args);
				if (concrete_arg.is_dependent ||
					concrete_arg.dependent_name.isValid() ||
					concrete_arg.dependent_expr.has_value()) {
					return substituted_type_index;
				}
				if (!concrete_arg.is_value && concrete_arg.type_index.is_valid()) {
					if (const TypeInfo* concrete_type_info =
							tryGetTypeInfo(concrete_arg.type_index);
						concrete_type_info != nullptr) {
						concrete_arg.type_index =
							concrete_type_info->registeredTypeIndex().withCategory(
								concrete_type_info->typeEnum());
						concrete_arg.setCategory(concrete_type_info->typeEnum());
					}
				}
				concrete_template_args.push_back(std::move(concrete_arg));
			}

			const std::string_view current_name =
				StringTable::getStringView(current_type_info->name());
			if (current_name.empty()) {
				return substituted_type_index;
			}
			const std::string_view member_name = StringTable::getStringView(member.name);
			const StringHandle template_name = buildQualifiedName(current_name, member_name);
			std::optional<ASTNode> instantiated_member_template =
				instantiate_class_template(
					StringTable::getStringView(template_name),
					std::span<const TemplateTypeArg>(
						concrete_template_args.data(),
						concrete_template_args.size()),
					false);
			if (!instantiated_member_template.has_value() ||
				!instantiated_member_template->is<StructDeclarationNode>()) {
				return substituted_type_index;
			}

			const StringHandle instantiated_name =
				instantiated_member_template->as<StructDeclarationNode>().name();
			std::string_view instantiated_name_view =
				StringTable::getStringView(instantiated_name);
			StringHandle qualified_instantiated_name;
			const std::string_view template_name_view = StringTable::getStringView(template_name);
			if (instantiated_name_view.find("::") == std::string_view::npos) {
				const size_t owner_sep = template_name_view.rfind("::");
				if (owner_sep != std::string_view::npos) {
					qualified_instantiated_name = buildQualifiedName(
						template_name_view.substr(0, owner_sep),
						instantiated_name_view);
				}
			}
			const TypeInfo* instantiated_type_info = nullptr;
			if (qualified_instantiated_name.isValid()) {
				instantiated_type_info = findTypeByName(qualified_instantiated_name);
				if (instantiated_type_info != nullptr) {
					current_lookup_name = StringTable::getStringView(qualified_instantiated_name);
				}
			}
			if (instantiated_type_info == nullptr) {
				instantiated_type_info = findTypeByName(instantiated_name);
				current_lookup_name = instantiated_name_view;
			}
			current_type_info = instantiated_type_info;
		} else {
			if (current_lookup_name.empty()) {
				return substituted_type_index;
			}
			const std::string_view member_name = StringTable::getStringView(member.name);
			current_type_info = findTypeByName(buildQualifiedName(current_lookup_name, member_name));
		}

		if (current_type_info == nullptr) {
			return substituted_type_index;
		}
	}

	TypeIndex resolved_type_index =
		current_type_info->registeredTypeIndex().withCategory(current_type_info->typeEnum());
	return resolved_type_index;
}

// Keep an array type specifier's stored size at one element. Ordered array
// extents are multiplied by size queries, so carrying the aggregate size here
// would double-count in layout and use the whole array as a subscript stride.
inline void normalizeArrayTypeSpecifierElementSize(TypeSpecifierNode& type) {
	if (!type.is_array()) {
		return;
	}
	TypeSpecifierNode element_probe = type;
	if (element_probe.has_ordered_declarator()) {
		std::vector<DeclaratorComponent> element_components;
		for (const DeclaratorComponent& component : element_probe.declarator_components()) {
			if (component.kind != DeclaratorComponentKind::Array && component.kind != DeclaratorComponentKind::UnknownBoundArray) {
				element_components.push_back(component);
			}
		}
		element_probe.clear_declarator_shape();
		if (!element_components.empty()) {
			element_probe.set_ordered_declarator(std::move(element_components));
		}
	} else {
		element_probe.set_array_dimensions({});
	}
	if (const int element_size_bits = getTypeSpecSizeBits(element_probe); element_size_bits > 0) {
		type.set_size_in_bits(element_size_bits);
	}
}

// Replace the pattern alias shape at the innermost end of a use-site
// declarator with the instantiated owner alias shape. Outer pointer, reference,
// and array wrappers keep their original order around the concrete alias.
inline std::optional<TypeSpecifierNode> composeInstantiatedOwnerAliasShape(
	const TypeSpecifierNode& use_site,
	const TypeSpecifierNode& pattern_alias,
	const TypeSpecifierNode& instantiated_alias) {
	if (!instantiated_alias.has_ordered_declarator() && !instantiated_alias.is_array() && !instantiated_alias.has_pointee_array_declarator()) {
		return std::nullopt;
	}
	TypeSpecifierNode concrete_alias = instantiated_alias;
	normalizeArrayTypeSpecifierElementSize(concrete_alias);
	std::vector<DeclaratorComponent> alias_components;
	appendDeclaratorShapeForSubstitution(pattern_alias, alias_components);
	std::vector<DeclaratorComponent> use_site_components;
	appendDeclaratorShapeForSubstitution(use_site, use_site_components);
	size_t alias_shape_offset = 0;
	bool alias_shape_matches = true;
	if (!use_site_components.empty() && !alias_components.empty() && use_site_components.size() >= alias_components.size()) {
		alias_shape_offset = use_site_components.size() - alias_components.size();
		for (size_t index = 0; index < alias_components.size(); ++index) {
			if (use_site_components[alias_shape_offset + index].kind != alias_components[index].kind) {
				alias_shape_matches = false;
				break;
			}
		}
	} else if (!use_site_components.empty() && alias_components.empty()) {
		alias_shape_offset = use_site_components.size();
	} else if (!use_site_components.empty()) {
		alias_shape_matches = false;
	}
	if (!alias_shape_matches) {
		const bool use_site_has_array = std::ranges::any_of(
			use_site_components,
			[](const DeclaratorComponent& component) {
				return component.kind == DeclaratorComponentKind::Array || component.kind == DeclaratorComponentKind::UnknownBoundArray;
			});
		if (use_site_has_array) {
			return std::nullopt;
		}
		alias_shape_offset = 0;
	}
	use_site_components.resize(alias_shape_offset);
	if (use_site_components.empty()) {
		return concrete_alias;
	}
	TypeSpecifierNode outer_shape = use_site;
	outer_shape.clear_declarator_shape();
	outer_shape.set_ordered_declarator(std::move(use_site_components));
	applyOuterDeclaratorShapeForSubstitution(concrete_alias, outer_shape);
	return concrete_alias;
}

template <
	typename ParamContainer,
	typename ArgContainer,
	typename SubstituteAstFn,
	typename SubstituteTypeIndexFn>
TypeSpecifierNode buildSubstitutedTypeSpecifier(
	Parser& parser,
	const TypeSpecifierNode& original_type_spec,
	const ASTNode& original_type_node,
	const Token& fallback_token,
	const ParamContainer& template_params,
	const ArgContainer& template_args,
	SubstituteAstFn&& substitute_ast,
	SubstituteTypeIndexFn&& substitute_type_index,
	const StructDeclarationNode* owner_decl,
	TypeIndex instantiated_owner_type_index,
	TypeIndex override_type_index,
	bool apply_bound_metadata_to_full_substitution,
	bool apply_resolved_index_to_full_substitution) {
	ASTNode full_substituted_node = substitute_ast(original_type_node, template_params, template_args);
	TypeIndex substituted_type_index = override_type_index.is_valid()
		? override_type_index
		: substitute_type_index(original_type_spec, template_params, template_args);
	bool resolved_from_instantiated_owner_alias = false;
	const TypeSpecifierNode* pattern_owner_alias_spec = nullptr;
	const TypeSpecifierNode* instantiated_owner_alias_spec = nullptr;
	if (owner_decl != nullptr) {
		substituted_type_index = resolveOwnerAliasTypeIndex(
			substitute_type_index,
			*owner_decl,
			original_type_spec,
			template_params,
			template_args,
			substituted_type_index,
			instantiated_owner_type_index);
		if (instantiated_owner_type_index.is_valid()) {
			const StringHandle type_name_handle = original_type_spec.token().handle();
			if (type_name_handle.isValid()) {
				for (const auto& type_alias : owner_decl->type_aliases()) {
					if (type_alias.alias_name != type_name_handle) {
						continue;
					}
					if (type_alias.type_node.is<TypeSpecifierNode>()) {
						pattern_owner_alias_spec = &type_alias.type_node.as<TypeSpecifierNode>();
					}
					if (const TypeInfo* owner_type_info = tryGetTypeInfo(instantiated_owner_type_index)) {
						StringHandle qualified_alias_name = StringTable::getOrInternStringHandle(
							StringBuilder()
								.append(StringTable::getStringView(owner_type_info->name()))
								.append("::")
								.append(StringTable::getStringView(type_name_handle))
								.commit());
						if (const TypeInfo* instantiated_alias = findTypeByName(qualified_alias_name);
							instantiated_alias != nullptr && instantiated_alias->isTypeAlias()) {
							const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(
								instantiated_alias->registeredTypeIndex().withCategory(
									instantiated_alias->typeEnum()));
							resolved_from_instantiated_owner_alias =
								resolved_alias.type_index.is_valid() &&
								!typeIndexContainsDependentPlaceholder(resolved_alias.type_index);
							instantiated_owner_alias_spec = instantiated_alias->aliasTypeSpecifier();
						}
					}
					break;
				}
			}
		}
	}
	if (instantiated_owner_type_index.is_valid()) {
		substituted_type_index = resolveSelfRefParamIndex(
			substituted_type_index,
			instantiated_owner_type_index,
			original_type_spec.injected_class_declaration());
	}
	if (!resolved_from_instantiated_owner_alias) {
		substituted_type_index = resolveDependentMemberPlaceholderFromOwnerArtifact(
			original_type_node,
			original_type_spec,
			substituted_type_index);
	}

	TypeSpecifierNode substituted_type = full_substituted_node.is<TypeSpecifierNode>()
		? full_substituted_node.as<TypeSpecifierNode>()
		: TypeSpecifierNode(
			  substituted_type_index.category(),
			  original_type_spec.qualifier(),
			  getSubstitutedTypeSizeBits(substituted_type_index),
			  fallback_token,
			  original_type_spec.cv_qualifier());
	if (instantiated_owner_alias_spec != nullptr && pattern_owner_alias_spec != nullptr) {
		if (std::optional<TypeSpecifierNode> concrete_alias = composeInstantiatedOwnerAliasShape(
				original_type_spec, *pattern_owner_alias_spec, *instantiated_owner_alias_spec);
			concrete_alias.has_value()) {
			substituted_type = std::move(*concrete_alias);
		}
	}
	const bool full_substitution_is_type =
		full_substituted_node.is<TypeSpecifierNode>();
	const bool substituted_index_is_concrete =
		substituted_type_index.is_valid() &&
		!typeIndexContainsDependentPlaceholder(substituted_type_index);
	if (substituted_type_index.is_valid() &&
		(!full_substitution_is_type ||
		 (apply_resolved_index_to_full_substitution &&
		  substituted_index_is_concrete))) {
		substituted_type.set_type_index(substituted_type_index);
	}
	if (!full_substituted_node.is<TypeSpecifierNode>()) {
		for (const auto& ptr_level : original_type_spec.pointer_levels()) {
			substituted_type.add_pointer_level(ptr_level.cv_qualifier);
		}
		substituted_type.set_reference_qualifier(original_type_spec.reference_qualifier());
	}
	if (apply_bound_metadata_to_full_substitution ||
		!full_substituted_node.is<TypeSpecifierNode>()) {
		applyBoundTemplateArgMetadata(
			substituted_type,
			original_type_spec,
			template_params,
			template_args);
	}
	materializeSubstitutedFunctionTypeMetadata(
		parser,
		substituted_type,
		original_type_spec,
		template_params,
		template_args);
	normalizeArrayTypeSpecifierElementSize(substituted_type);
	return substituted_type;
}

template <typename TDest, typename TSource>
void appendLazyTemplateSequence(TDest& destination, const TSource& source) {
	for (const auto& value : source) {
		destination.push_back(value);
	}
}

inline void appendLazyTemplateSequence(
	TemplateAstNodeVector& destination,
	const TemplateParameterVector& source) {
	for (const auto& value : source) {
		destination.push_back(ASTNode::emplace_node<TemplateParameterNode>(value));
	}
}

inline void mergeMissingLazyOuterBindings(
	TemplateParameterVector& template_params,
	TemplateArgumentVector& template_args,
	const TemplateEnvironmentSnapshot& outer_snapshot) {
	if (!hasTemplateEnvironmentSnapshotBindings(outer_snapshot)) {
		return;
	}

	TemplateParamNameVector outer_param_names;
	TemplateArgInfoVector outer_arg_infos;
	populateTemplateEnvironmentLegacyViews(
		outer_snapshot,
		outer_param_names,
		outer_arg_infos);

	TemplateParameterVector merged_params;
	TemplateArgumentVector merged_args;
	merged_params.reserve(outer_param_names.size() + template_params.size());
	merged_args.reserve(outer_arg_infos.size() + template_args.size());

	for (size_t i = 0; i < outer_param_names.size() && i < outer_arg_infos.size(); ++i) {
		bool already_present = false;
		for (const TemplateParameterNode& template_param : template_params) {
			if (template_param.nameHandle() == outer_param_names[i]) {
				already_present = true;
				break;
			}
		}
		if (already_present) {
			continue;
		}
		const TemplateTypeArg outer_arg = toTemplateTypeArg(outer_arg_infos[i]);
		Token outer_token(
			Token::Type::Identifier,
			StringTable::getStringView(outer_param_names[i]),
			0,
			0,
			0);
		if (outer_arg.is_value) {
			TypeSpecifierNode nttp_type(
				outer_arg.type_index.withCategory(outer_arg.typeEnum()),
				TypeQualifier::None,
				get_type_size_bits(outer_arg.typeEnum()),
				outer_token,
				outer_arg.cv_qualifier);
			nttp_type.set_reference_qualifier(outer_arg.ref_qualifier);
			for (size_t ptr_i = 0; ptr_i < outer_arg.pointer_depth; ++ptr_i) {
				CVQualifier ptr_cv = CVQualifier::None;
				if (ptr_i < outer_arg.pointer_cv_qualifiers.size()) {
					ptr_cv = outer_arg.pointer_cv_qualifiers[ptr_i];
				}
				nttp_type.add_pointer_level(ptr_cv);
			}
			merged_params.push_back(
				TemplateParameterNode(
					outer_param_names[i],
					nttp_type,
					outer_token));
		} else {
			merged_params.push_back(TemplateParameterNode(outer_param_names[i], outer_token));
		}
		merged_args.push_back(outer_arg);
	}

	for (const TemplateParameterNode& template_param : template_params) {
		merged_params.push_back(template_param);
	}
	for (const TemplateTypeArg& template_arg : template_args) {
		merged_args.push_back(template_arg);
	}

	template_params = std::move(merged_params);
	template_args = std::move(merged_args);
}

template <typename TParams, typename TArgs>
LazyMemberFunctionInfo buildLazyNestedMemberFunctionInfo(
	const StructMemberFunctionDecl& mem_func,
	StringHandle class_template_name,
	StringHandle qualified_name,
	StringHandle member_function_name,
	bool is_constructor,
	bool is_destructor,
	const TParams& template_params,
	const TArgs& template_args,
	const TemplateEnvironmentSnapshot* outer_parent_snapshot) {
	LazyMemberFunctionInfo lazy_mem_info;
	auto& id = lazy_mem_info.identity;
	id.original_member_node = mem_func.function_declaration;
	id.template_owner_name = class_template_name;
	id.instantiated_owner_name = qualified_name;
	id.original_lookup_name = member_function_name;
	id.operator_kind = mem_func.operator_kind;
	id.is_operator = mem_func.operator_kind != OverloadableOperator::None;
	id.is_const_method = mem_func.is_const();
	id.cv_qualifier = mem_func.cv_qualifier;
	id.ref_qualifier = mem_func.ref_qualifier;
	if (is_constructor)
		id.kind = DeferredMemberIdentity::Kind::Constructor;
	else if (is_destructor)
		id.kind = DeferredMemberIdentity::Kind::Destructor;
	else
		id.kind = DeferredMemberIdentity::Kind::Function;
	appendLazyTemplateSequence(lazy_mem_info.template_params, template_params);
	if (mem_func.function_declaration.is<ConstructorDeclarationNode>()) {
		appendLazyTemplateSequence(
			lazy_mem_info.template_params,
			mem_func.function_declaration.as<ConstructorDeclarationNode>().template_parameters());
	}
	appendLazyTemplateSequence(lazy_mem_info.template_args, template_args);
	lazy_mem_info.outer_template_environment_snapshot = buildTemplateEnvironmentSnapshotFromBindings(
		template_params,
		template_args,
		outer_parent_snapshot);
	mergeMissingLazyOuterBindings(
		lazy_mem_info.template_params,
		lazy_mem_info.template_args,
		lazy_mem_info.outer_template_environment_snapshot);
	lazy_mem_info.access = mem_func.access;
	lazy_mem_info.is_virtual = mem_func.is_virtual;
	lazy_mem_info.is_pure_virtual = mem_func.is_pure_virtual;
	lazy_mem_info.is_override = mem_func.is_override;
	lazy_mem_info.is_final = mem_func.is_final;
	return lazy_mem_info;
}

template <typename MaterializeSpecialMemberFn>
inline void addNestedMemberFunctionsToStructInfo(const StructDeclarationNode& nested_struct, StructTypeInfo& nested_struct_info,
	SourceMemberStructInfoIndexMaps* struct_info_index_maps, MaterializeSpecialMemberFn&& materialize_special_member) {
	for (const StructMemberFunctionDecl& mem_func : nested_struct.member_functions()) {
		if (mem_func.is_constructor || mem_func.is_destructor) {
			if (mem_func.is_constructor) {
				nested_struct_info.addConstructor(materialize_special_member(mem_func), mem_func.access);
			} else {
				nested_struct_info.addDestructor(materialize_special_member(mem_func), mem_func.access, mem_func.is_virtual);
			}
			if (struct_info_index_maps != nullptr) {
				registerSourceMemberStructInfoIndex(
					*struct_info_index_maps,
					mem_func.function_declaration,
					nested_struct_info.member_functions.size() - 1);
			}
			continue;
		}

		const FunctionDeclarationNode* func_decl =
			get_function_decl_node(mem_func.function_declaration);
		if (func_decl == nullptr) {
			continue;
		}

		{
			ASTNode fn_node = mem_func.function_declaration;
			if (auto* fn = get_function_decl_node_mut(fn_node)) {
				fn->set_is_const_member_function(mem_func.is_const());
				fn->set_is_volatile_member_function(mem_func.is_volatile());
			}
		}

		const DeclarationNode& decl = func_decl->decl_node();
		if (mem_func.operator_kind != OverloadableOperator::None) {
			nested_struct_info.addOperatorOverload(
				mem_func.operator_kind,
				mem_func.function_declaration,
				mem_func.access,
				mem_func.is_virtual,
				mem_func.is_pure_virtual,
				mem_func.is_override,
				mem_func.is_final);
		} else {
			nested_struct_info.addMemberFunction(
				decl.identifier_token().handle(),
				mem_func.function_declaration,
				mem_func.access,
				mem_func.is_virtual,
				mem_func.is_pure_virtual,
				mem_func.is_override,
				mem_func.is_final);
		}
		if (struct_info_index_maps != nullptr) {
			registerSourceMemberStructInfoIndex(
				*struct_info_index_maps,
				mem_func.function_declaration,
				nested_struct_info.member_functions.size() - 1);
		}
	}
}

enum class NestedDestructorOwner : uint8_t { Pattern, Instantiation };

// Both class-template paths materialize a nested destructor with the concrete
// owner when Itanium can publish that identity. A declaration without a body
// or a deferred body position keeps the pattern declaration, and COFF keeps its
// existing pattern-owned spelling.
template <typename TParams, typename TArgs>
inline std::optional<ASTNode> tryMaterializeNestedTemplateDestructor(Parser& parser, const StructMemberFunctionDecl& member,
	const StructDeclarationNode& pattern_owner, const TypeInfo& owner, const TParams& params, const TArgs& args) {
	const auto* pattern = member.function_declaration.get_if<DestructorDeclarationNode>();
	if (pattern == nullptr || NameMangling::g_mangling_style != NameMangling::ManglingStyle::Itanium ||
		(!pattern->is_materialized() && !pattern->has_template_body_position())) {
		return std::nullopt;
	}
	return parser.instantiateClassTemplateDestructor(member, pattern_owner, owner,
		std::span<const TemplateParameterNode>(params.data(), params.size()),
		std::span<const TemplateTypeArg>(args.data(), args.size()));
}

template <typename TParams, typename TArgs>
inline void registerNestedMemberFunctionsLazyEntries(const StructDeclarationNode& nested_struct, StringHandle class_template_name, StringHandle qualified_name,
	const TParams& template_params, const TArgs& template_args, const TemplateEnvironmentSnapshot* outer_parent_snapshot, bool should_register_lazy_members,
	NestedDestructorOwner destructor_owner) {
	// Function templates stay in member-template lookup for deduction and specialization.
	for (const StructMemberFunctionDecl& mem_func : nested_struct.member_functions()) {
		// instantiateClassTemplateDestructor registers its own deferred body under the concrete owner.
		if (mem_func.is_destructor && destructor_owner == NestedDestructorOwner::Instantiation) {
			continue;
		}
		if (mem_func.is_constructor || mem_func.is_destructor) {
			StringHandle member_function_name{};
			if (mem_func.function_declaration.is<ConstructorDeclarationNode>()) {
				member_function_name = mem_func.function_declaration.as<ConstructorDeclarationNode>().name();
			} else if (mem_func.function_declaration.is<DestructorDeclarationNode>()) {
				member_function_name = mem_func.function_declaration.as<DestructorDeclarationNode>().name();
			}

			auto lazy_mem_info = buildLazyNestedMemberFunctionInfo(
				mem_func,
				class_template_name,
				qualified_name,
				member_function_name,
				mem_func.is_constructor,
				mem_func.is_destructor,
				template_params,
				template_args,
				outer_parent_snapshot);
			lazy_mem_info.identity.pattern_owner_struct_node = &nested_struct;
			if (should_register_lazy_members) {
				LazyMemberInstantiationRegistry::getInstance().registerLazyMember(std::move(lazy_mem_info));
			}
		} else if (const auto* func_decl = mem_func.function_declaration.get_if<FunctionDeclarationNode>()) {
			const DeclarationNode& decl = func_decl->decl_node();

			auto lazy_mem_info = buildLazyNestedMemberFunctionInfo(
				mem_func,
				class_template_name,
				qualified_name,
				decl.identifier_token().handle(),
				false,
				false,
				template_params,
				template_args,
				outer_parent_snapshot);
			lazy_mem_info.identity.pattern_owner_struct_node = &nested_struct;

			if (should_register_lazy_members) {
				LazyMemberInstantiationRegistry::getInstance().registerLazyMember(std::move(lazy_mem_info));
			}

			FLASH_LOG(Templates, Debug, "Registered lazy member function for nested type: ",
					  qualified_name, "::", decl.identifier_token().value());
		}
	}
}

template <typename TParams, typename TArgs, typename MaterializeSpecialMemberFn>
inline void registerNestedMemberFunctionsForLazy(const StructDeclarationNode& nested_struct, StructTypeInfo& nested_struct_info,
	StringHandle class_template_name, StringHandle qualified_name, const TParams& template_params, const TArgs& template_args,
	const TemplateEnvironmentSnapshot* outer_parent_snapshot, bool should_register_lazy_members, NestedDestructorOwner destructor_owner,
	MaterializeSpecialMemberFn&& materialize_special_member) {
	addNestedMemberFunctionsToStructInfo(nested_struct, nested_struct_info, nullptr,
		[&](const StructMemberFunctionDecl& mem_func) {
			return mem_func.is_destructor && destructor_owner == NestedDestructorOwner::Instantiation
				? materialize_special_member(mem_func)
				: mem_func.function_declaration;
		});
	registerNestedMemberFunctionsLazyEntries(nested_struct, class_template_name, qualified_name, template_params, template_args, outer_parent_snapshot,
		should_register_lazy_members, destructor_owner);
}

// ---------------------------------------------------------------------------
// Shared template instantiation helpers
// ---------------------------------------------------------------------------

inline ReferenceQualifier collapseTemplateArgumentReferenceQualifier(
	ReferenceQualifier original_ref_qualifier,
	ReferenceQualifier template_arg_ref_qualifier) {
	if (template_arg_ref_qualifier == ReferenceQualifier::None) {
		return original_ref_qualifier;
	}
	if (original_ref_qualifier == ReferenceQualifier::None) {
		return template_arg_ref_qualifier;
	}
	if (original_ref_qualifier == ReferenceQualifier::LValueReference ||
		template_arg_ref_qualifier == ReferenceQualifier::LValueReference) {
		return ReferenceQualifier::LValueReference;
	}
	return ReferenceQualifier::RValueReference;
}

template <typename ParamContainer, typename ArgContainer>
inline void applyTemplateArgIndirection(
	TypeSpecifierNode& substituted_type,
	const TypeSpecifierNode& orig_type,
	const ParamContainer& template_params,
	const ArgContainer& template_args,
	bool propagate_reference_qualifier) {
	std::string_view type_name = orig_type.token().value();
	if (type_name.empty()) {
		if (const TypeInfo* type_info = tryGetTypeInfo(orig_type.type_index())) {
			type_name = StringTable::getStringView(type_info->name());
		}
	}
	if (const auto* arg = findTemplateArgByName(type_name, template_params, template_args)) {
		for (size_t pd = 0; pd < arg->pointer_depth; ++pd) {
			CVQualifier cv = pd < arg->pointer_cv_qualifiers.size() ? arg->pointer_cv_qualifiers[pd] : CVQualifier::None;
			substituted_type.add_pointer_level(cv);
		}
		if (propagate_reference_qualifier && arg->ref_qualifier != ReferenceQualifier::None) {
			substituted_type.set_reference_qualifier(
				collapseTemplateArgumentReferenceQualifier(
					substituted_type.reference_qualifier(),
					arg->ref_qualifier));
		}
		if (!substituted_type.is_array() && arg->is_array) {
			if constexpr (requires(decltype(*arg) a) { a.array_size(); }) {
				substituted_type.set_array_dimensions(arg->array_dimensions);
			} else {
				substituted_type.set_array(true, arg->array_size);
			}
		}
	}
}

inline TemplateParameterNode rebuildOuterTemplateParameter(
	StringHandle param_name,
	const TypeInfo::TemplateArgInfo& arg_info) {
	Token outer_token(
		Token::Type::Identifier,
		StringTable::getStringView(param_name),
		0,
		0,
		0);
	if (arg_info.is_template_template_arg) {
		return TemplateParameterNode(
			param_name,
			std::vector<TemplateParameterNode>{},
			outer_token);
	}
	if (auto outer_type_spec = makeTypeSpecifierFromTemplateArgInfo(arg_info, outer_token);
		outer_type_spec.has_value()) {
		return TemplateParameterNode(param_name, *outer_type_spec, outer_token);
	}
	return TemplateParameterNode(param_name, outer_token);
}

inline TemplateParameterNode rebuildOuterTemplateParameter(
	StringHandle param_name,
	const TemplateTypeArg& arg) {
	Token outer_token(
		Token::Type::Identifier,
		StringTable::getStringView(param_name),
		0,
		0,
		0);
	if (arg.is_template_template_arg) {
		return TemplateParameterNode(
			param_name,
			std::vector<TemplateParameterNode>{},
			outer_token);
	}
	if (arg.is_value) {
		return TemplateParameterNode(
			param_name,
			makeTypeSpecifierFromTemplateTypeArg(arg, outer_token),
			outer_token);
	}
	TemplateParameterNode outer_param(param_name, outer_token);
	outer_param.set_registered_type_index(
		arg.type_index.withCategory(arg.typeEnum()));
	return outer_param;
}

// Nested instantiations receive their enclosing declarations after field production.
// Publish their completed facts once that owner chain exists, using scoped scratch frames.
inline void tryPublishCanonicalNestedClassSchemas(FrontendContext& context, const StructTypeInfo& root, TemplateDeclId environment,
	std::span<const TemplateTypeArg> arguments) {
	if (root.declaration_node == nullptr) return;
	const StructDeclarationNode* root_pattern = root.declaration_node->injected_class_pattern_declaration();
	if (root_pattern != nullptr && !root_pattern->has_template_decl_id()) return;
	CanonicalTypeTable& table = context.canonicalTypes();
	const CanonicalTypeImport imported_root = importCanonicalClassDeclaration(table, *root.declaration_node);
	if (imported_root.status != CanonicalTypeImportStatus::Supported || !isCanonicalClassTypeKind(table.node(imported_root.type).kind)) return;
	struct PendingNestedClass { StructTypeInfo* record; TypeId type; PendingNestedClass* next; };
	ScratchTransaction scratch_scope(context.scratchArena(), context.scratchRegistry());
	MonotonicScratchArena& scratch = scratch_scope.arena();
	PendingNestedClass* pending = nullptr;
	PendingNestedClass* completed = nullptr;
	size_t nested_count = 0;
	const auto enqueue_children = [&](const StructTypeInfo& record, TypeId owner) {
		for (StructTypeInfo* child : record.getNestedClasses()) {
			const StructDeclarationNode* declaration = child->declaration_node;
			if (declaration == nullptr || declaration->enclosing_class() != record.declaration_node) continue;
			const StructDeclarationNode* pattern = declaration->injected_class_pattern_declaration();
			if (pattern == nullptr || !pattern->has_entity_id() || pattern->has_template_decl_id()) continue;
			if (table.node(owner).kind != CanonicalTypeKind::TemplateSpecialization && table.node(owner).kind != CanonicalTypeKind::NestedRecord) continue;
			const TypeId type = table.nestedRecord(owner, pattern->entity_id());
			pending = scratch.allocateObject<PendingNestedClass>(PendingNestedClass{child, type, pending});
			++nested_count;
		}
	};
	enqueue_children(root, imported_root.type);
	while (pending != nullptr) {
		PendingNestedClass* current = pending;
		pending = current->next;
		enqueue_children(*current->record, current->type);
		current->next = completed;
		completed = current;
	}
	if (nested_count == 0) return;
	struct OwnerBinding { EntityId declaration; TypeId type; };
	static_assert(sizeof(OwnerBinding) == 8 && std::is_trivially_destructible_v<OwnerBinding>);
	auto* bindings = new (scratch.allocate(nested_count * sizeof(OwnerBinding), alignof(OwnerBinding))) OwnerBinding[nested_count];
	size_t binding_index = 0;
	for (const PendingNestedClass* current = completed; current != nullptr; current = current->next) {
		const StructDeclarationNode* pattern = current->record->declaration_node->injected_class_pattern_declaration();
		bindings[binding_index++] = OwnerBinding{pattern->entity_id(), current->type};
	}
	std::sort(bindings, bindings + nested_count, [](OwnerBinding lhs, OwnerBinding rhs) { return lhs.declaration.value < rhs.declaration.value; });
	const auto is_template_nested_owner = [&](EntityId declaration) {
		const DeclarationBuilder& builder = context.declarationBuilder();
		size_t remaining = builder.entityCount();
		while (declaration && declaration.value <= builder.entityCount()) {
			if (remaining-- == 0) throw InternalError("nested member owner publication contains a declaration cycle");
			const OwnerId owner = builder.entity(declaration).owner_id;
			if (isTemplateOwnedOwnerId(owner)) return true;
			if (!isClassOwnedOwnerId(owner)) return false;
			declaration = classEntityFromOwnerId(owner);
		}
		return false;
	};
	// Empty means an ordinary external owner. A present zero TypeId keeps an
	// ambiguous or unavailable nested owner deferred instead of using its pattern.
	const auto find_owner = [&](EntityId declaration) -> std::optional<TypeId> {
		if (!declaration) return std::nullopt;
		const OwnerBinding* found = std::lower_bound(bindings, bindings + nested_count, declaration,
			[](OwnerBinding binding, EntityId value) { return binding.declaration.value < value.value; });
		if (found == bindings + nested_count || found->declaration != declaration) {
			return is_template_nested_owner(declaration) ? std::optional<TypeId>{TypeId{}} : std::nullopt;
		}
		const TypeId type = found->type;
		for (++found; found != bindings + nested_count && found->declaration == declaration; ++found) {
			if (found->type != type) return TypeId{};
		}
		return type;
	};
	const auto owner_entity = [&](TypeId owner) {
		return owner && table.node(owner).kind == CanonicalTypeKind::Record ? table.recordEntity(owner) : EntityId{};
	};
	for (const PendingNestedClass* current = completed; current != nullptr; current = current->next) {
		const StructDeclarationNode& pattern = *current->record->declaration_node->injected_class_pattern_declaration();
		for (const StructMemberDecl& source_member : pattern.members()) {
			if (!source_member.declaration.is<DeclarationNode>()) continue;
			const DeclarationNode& source = source_member.declaration.as<DeclarationNode>();
			const TypeSpecifierNode& syntax = source.type_specifier_node();
			const auto components = syntax.declarator_components();
			const bool has_member_pointer = syntax.has_member_class() || syntax.category() == TypeCategory::MemberObjectPointer ||
				syntax.category() == TypeCategory::MemberFunctionPointer || std::any_of(components.begin(), components.end(), [](DeclaratorComponent component) {
					return component.kind == DeclaratorComponentKind::MemberObjectPointer || component.kind == DeclaratorComponentKind::MemberFunctionPointer;
				});
			if (!has_member_pointer) continue;
			const EntityId flat_entity = syntax.has_member_class_type_id() ? owner_entity(syntax.member_class_type_id()) :
				resolveMemberClassEntity(syntax);
			const std::optional<TypeId> flat_owner = find_owner(flat_entity);
			bool contextual = flat_owner.has_value();
			bool unresolved = flat_owner.has_value() && !*flat_owner;
			TypeId first_owner = flat_owner.value_or(TypeId{});
			for (const DeclaratorComponent& component : components) {
				const EntityId entity = component.memberOwnerEntity() ? component.memberOwnerEntity() : owner_entity(component.memberOwnerType());
				const std::optional<TypeId> owner = find_owner(entity);
				if (!owner.has_value()) continue;
				contextual = true;
				unresolved |= !*owner;
				if (!first_owner) first_owner = *owner;
			}
			if (!contextual) continue;
			const auto member = std::find_if(current->record->members.begin(), current->record->members.end(), [&](const StructMember& candidate) {
				return candidate.name == source.identifier_token().handle();
			});
			if (member == current->record->members.end()) continue;
			if (unresolved) {
				member->canonical_type_id = {};
				continue;
			}
			TypeSpecifierNode rebound = syntax;
			tryBindPublishedTypeEntity(rebound);
			if (flat_owner.has_value()) rebound.rebindOrderedMemberOwner(flat_entity, table.record(flat_entity), *flat_owner);
			for (const DeclaratorComponent& component : components) {
				const EntityId entity = component.memberOwnerEntity() ? component.memberOwnerEntity() : owner_entity(component.memberOwnerType());
				const std::optional<TypeId> owner = find_owner(entity);
				if (owner.has_value()) rebound.rebindOrderedMemberOwner(entity, table.record(entity), *owner);
			}
			if (flat_owner.has_value()) rebound.set_member_class_type_id(*flat_owner);
			else if (!flat_entity && !syntax.has_member_class_type_id()) rebound.set_member_class_type_id(first_owner);
			const TypeId imported = importCanonicalStructMemberShape(table, rebound, member->is_array, member->pointee_array_declarator,
				member->array_dimensions, [&table](const TypeSpecifierNode& base) -> TypeId {
					CanonicalTypeTransaction transaction(table);
					const CanonicalTypeImport imported_base = importCanonicalType(table, base);
					if (imported_base.status != CanonicalTypeImportStatus::Supported) return {};
					transaction.commit();
					return imported_base.type;
				});
			member->canonical_type_id = substituteCanonicalStructMemberType(table, imported, environment, arguments);
		}
	}
	for (const PendingNestedClass* current = completed; current != nullptr; current = current->next) {
		(void)tryPublishCanonicalClassBaseSchema(table, current->type, *current->record);
	}
}
