#pragma once

#include "AstNodeTypes.h"
#include "CanonicalDefaultFacts.h"
#include "CanonicalTypes.h"
#include "FrontendContext.h"
#include "StructHierarchyWalk.h"
#include "TemplateRegistry_Types.h"
#include "TypeVisitSets.h"

#include <limits>
#include <optional>
#include <string>
#include <unordered_set>

// A deferred alias materialization journals the partial import surface of its
// target as an alias of the complete canonical target. Later direct uses import
// an owner from that same partial row, so redirect the owner TypeId through the
// published fact instead of recomposing a chain from the stale surface. Shapes
// without a published target keep their imported identity and fail closed.
inline TypeId resolvePublishedCanonicalOwner(CanonicalTypeTable& table, TypeId imported) {
	if (!imported) {
		return imported;
	}
	FrontendContext* context = frontendContext();
	if (context == nullptr) {
		return imported;
	}
	const std::optional<TypeId> published = context->templateDecls().canonicalAliasTarget(imported);
	if (!published.has_value() || table.hasDependentTypeComponents(*published)) {
		return imported;
	}
	return *published;
}

inline std::optional<TypeCategory> canonicalBuiltinToTypeCategory(
	CanonicalBuiltinKind builtin) {
	switch (builtin) {
	case CanonicalBuiltinKind::Void: return TypeCategory::Void;
	case CanonicalBuiltinKind::Bool: return TypeCategory::Bool;
	case CanonicalBuiltinKind::Char:
	case CanonicalBuiltinKind::SignedChar: return TypeCategory::Char;
	case CanonicalBuiltinKind::UnsignedChar: return TypeCategory::UnsignedChar;
	case CanonicalBuiltinKind::WChar: return TypeCategory::WChar;
	case CanonicalBuiltinKind::Char8: return TypeCategory::Char8;
	case CanonicalBuiltinKind::Char16: return TypeCategory::Char16;
	case CanonicalBuiltinKind::Char32: return TypeCategory::Char32;
	case CanonicalBuiltinKind::Short: return TypeCategory::Short;
	case CanonicalBuiltinKind::UnsignedShort: return TypeCategory::UnsignedShort;
	case CanonicalBuiltinKind::Int: return TypeCategory::Int;
	case CanonicalBuiltinKind::UnsignedInt: return TypeCategory::UnsignedInt;
	case CanonicalBuiltinKind::Long: return TypeCategory::Long;
	case CanonicalBuiltinKind::UnsignedLong: return TypeCategory::UnsignedLong;
	case CanonicalBuiltinKind::LongLong: return TypeCategory::LongLong;
	case CanonicalBuiltinKind::UnsignedLongLong: return TypeCategory::UnsignedLongLong;
	case CanonicalBuiltinKind::Float: return TypeCategory::Float;
	case CanonicalBuiltinKind::Double: return TypeCategory::Double;
	case CanonicalBuiltinKind::LongDouble: return TypeCategory::LongDouble;
	case CanonicalBuiltinKind::Nullptr: return TypeCategory::Nullptr;
	case CanonicalBuiltinKind::Count: return std::nullopt;
	}
	return std::nullopt;
}

// The categories whose signedness is decided by the canonical classification map
// one-to-one onto a canonical builtin, so a flat compatibility predicate can
// defer to the canonical authority without carrying a category switch of its own.
// `signed char` shares the plain `char` category and is signed as well, so this
// projection loses nothing for the signedness question. It is deliberately not
// the inverse of canonicalBuiltinToTypeCategory: the signed/unsigned decision
// only needs the categories listed here.
inline std::optional<CanonicalBuiltinKind> canonicalBuiltinForSignedness(
	TypeCategory category) {
	switch (category) {
	case TypeCategory::Bool: return CanonicalBuiltinKind::Bool;
	case TypeCategory::Char: return CanonicalBuiltinKind::Char;
	case TypeCategory::WChar: return CanonicalBuiltinKind::WChar;
	case TypeCategory::Char8: return CanonicalBuiltinKind::Char8;
	case TypeCategory::Char16: return CanonicalBuiltinKind::Char16;
	case TypeCategory::Char32: return CanonicalBuiltinKind::Char32;
	case TypeCategory::Short: return CanonicalBuiltinKind::Short;
	case TypeCategory::UnsignedShort: return CanonicalBuiltinKind::UnsignedShort;
	case TypeCategory::Int: return CanonicalBuiltinKind::Int;
	case TypeCategory::UnsignedInt: return CanonicalBuiltinKind::UnsignedInt;
	case TypeCategory::Long: return CanonicalBuiltinKind::Long;
	case TypeCategory::UnsignedLong: return CanonicalBuiltinKind::UnsignedLong;
	case TypeCategory::LongLong: return CanonicalBuiltinKind::LongLong;
	case TypeCategory::UnsignedLongLong: return CanonicalBuiltinKind::UnsignedLongLong;
	case TypeCategory::Float: return CanonicalBuiltinKind::Float;
	case TypeCategory::Double: return CanonicalBuiltinKind::Double;
	case TypeCategory::LongDouble: return CanonicalBuiltinKind::LongDouble;
	default: return std::nullopt;
	}
}

// [meta.unary.prop] signedness is a property of the canonical builtin, so it is
// answered from the canonical identity and never from the category the builtin
// projects onto. Plain `char` is signed on this target and the wide character
// type follows the data model; the floating-point types are signed too, which an
// integer-only reading of the question would miss.
inline bool canonicalBuiltinIsSigned(CanonicalBuiltinKind builtin) {
	switch (builtin) {
	case CanonicalBuiltinKind::Char:
	case CanonicalBuiltinKind::SignedChar:
	case CanonicalBuiltinKind::Short:
	case CanonicalBuiltinKind::Int:
	case CanonicalBuiltinKind::Long:
	case CanonicalBuiltinKind::LongLong:
	case CanonicalBuiltinKind::Float:
	case CanonicalBuiltinKind::Double:
	case CanonicalBuiltinKind::LongDouble:
		return true;
	case CanonicalBuiltinKind::WChar:
		return g_target_data_model != TargetDataModel::LLP64;
	default:
		return false;
	}
}

inline bool canonicalBuiltinIsUnsigned(CanonicalBuiltinKind builtin) {
	switch (builtin) {
	case CanonicalBuiltinKind::Bool:
	case CanonicalBuiltinKind::UnsignedChar:
	case CanonicalBuiltinKind::UnsignedShort:
	case CanonicalBuiltinKind::UnsignedInt:
	case CanonicalBuiltinKind::UnsignedLong:
	case CanonicalBuiltinKind::UnsignedLongLong:
		return true;
	case CanonicalBuiltinKind::WChar:
		return g_target_data_model == TargetDataModel::LLP64;
	default:
		return false;
	}
}

enum class CanonicalTypeImportStatus : uint8_t {
	Supported, UnmigratedArray, UnmigratedCallable, UnmigratedNominal, Unresolved, Invalid,
};

struct CanonicalTypeImport {
	TypeId type;
	CanonicalTypeImportStatus status;
};

static_assert(sizeof(CanonicalTypeImport) == 8);

CanonicalRecordFacts computeCanonicalRecordFacts(CanonicalTypeTable& table, const StructTypeInfo& struct_info,
	std::span<const CanonicalRecordMemberFacts> member_facts);

CanonicalRecordFacts computeCanonicalRecordFacts(
	CanonicalTypeTable& table, const StructTypeInfo& struct_info);

std::vector<CanonicalRecordMemberFacts> computeCanonicalRecordMemberFacts(CanonicalTypeTable& table, const StructTypeInfo& struct_info);

struct CanonicalDeclaratorExport {
	TypeId base;
	std::vector<DeclaratorComponent> components;
	CanonicalTypeImportStatus status;
};

inline CanonicalDeclaratorExport exportCanonicalDeclarator(const CanonicalTypeTable& table, TypeId type);

enum class CanonicalTypeImportContext : uint8_t {
	Exact, FunctionParameter,
};

inline TypeId addCanonicalPointerLevels(CanonicalTypeTable& table, TypeId id,
	std::span<const PointerLevel> pointers) {
	for (const auto& pointer : pointers) {
		id = table.qualify(table.pointer(id), pointer.cv_qualifier);
	}
	return id;
}

inline TypeId addCanonicalArrayDimensions(CanonicalTypeTable& table, TypeId id,
	std::span<const size_t> dimensions, size_t first_dimension) {
	for (size_t index = dimensions.size(); index-- > first_dimension;) {
		id = table.array(id, dimensions[index]);
	}
	return id;
}

inline CanonicalTypeImport importCanonicalFunctionSignature(
	CanonicalTypeTable& table,
	const FunctionSignature& signature,
	TypeId return_type_override);

inline CanonicalTypeImport importCanonicalTemplateSpecialization(
	CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax,
	CanonicalTypeImportContext context);

inline CanonicalTypeImport importCanonicalClassDeclaration(
	CanonicalTypeTable& table,
	const StructDeclarationNode& declaration);

// Registry-backed import stays with the production TypeInfo storage.
CanonicalTypeImport importCanonicalClassTypeInfo(CanonicalTypeTable& table, const TypeInfo& type_info);

inline CanonicalTypeImport importCanonicalMemberPointerFunctionSignature(
	CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax,
	const FunctionSignature& signature);

inline CanonicalTypeImport importCanonicalFunctionTypeComponent(
	CanonicalTypeTable& table,
	const FunctionType& type,
	CanonicalTypeImportContext context);

inline CanonicalTypeImport importCanonicalFunctionComponentFromProjection(
	CanonicalTypeTable& table,
	TypeIndex type_index,
	int pointer_depth,
	ReferenceQualifier reference_qualifier,
	CanonicalTypeImportContext context);

inline CVQualifier functionSignatureCV(const FunctionSignature& signature);

inline CanonicalCallingConvention toCanonicalCallingConvention(CallingConvention convention);

inline CanonicalDllLinkage toCanonicalDllLinkage(Linkage linkage);

// The cold signature is the outermost callable. A nested Function component's
// signature is the `callable_signature` of the enclosing return FunctionType,
// so descend through every preceding wrapper before selecting it.
inline const FunctionSignature* orderedDeclaratorCallableSignature(const TypeSpecifierNode& syntax,
	std::span<const DeclaratorComponent> components, size_t component_index) {
	if (!syntax.has_function_signature()) {
		return nullptr;
	}
	const FunctionSignature* current = &syntax.function_signature();
	for (size_t index = 0; index < component_index; ++index) {
		if (components[index].kind != DeclaratorComponentKind::Function) {
			continue;
		}
		current = current != nullptr && current->hasStructuredTypes() ? current->return_type().callable_signature : nullptr;
	}
	return current;
}

// [dcl.array]/2: an array element must be a complete object type, so void,
// references, functions, and arrays of unknown bound cannot be elements.
inline CanonicalTypeImportStatus canonicalArrayElementStatus(const CanonicalTypeTable& table, TypeId element) {
	const CanonicalTypeNode node = table.node(table.withoutTopLevelQualifiers(element));
	if (node.kind == CanonicalTypeKind::Function) {
		return CanonicalTypeImportStatus::UnmigratedCallable;
	}
	if (node.kind == CanonicalTypeKind::Array &&
		node.flags != CanonicalTypeNodeFlags::KnownArrayBound) {
		return CanonicalTypeImportStatus::UnmigratedArray;
	}
	if (node.kind == CanonicalTypeKind::LValueReference ||
		node.kind == CanonicalTypeKind::RValueReference ||
		(node.kind == CanonicalTypeKind::Builtin && node.builtin == CanonicalBuiltinKind::Void)) {
		return CanonicalTypeImportStatus::Invalid;
	}
	return CanonicalTypeImportStatus::Supported;
}

inline CanonicalTypeImport applyCanonicalOrderedDeclarator(
	CanonicalTypeTable& table,
	TypeId base,
	const TypeSpecifierNode& syntax,
	CanonicalTypeImportContext context) {
	TypeId id = base;
	const std::span<const DeclaratorComponent> components =
		syntax.declarator_components();
	for (size_t index = components.size(); index-- > 0;) {
		const DeclaratorComponent& component = components[index];
		switch (component.kind) {
		case DeclaratorComponentKind::Pointer:
			if (!isValidCVQualifier(component.cv_qualifier)) {
				return {{}, CanonicalTypeImportStatus::Invalid};
			}
			id = table.qualify(table.pointer(id), component.cv_qualifier);
			break;
		case DeclaratorComponentKind::LValueReference:
			id = table.reference(id, ReferenceQualifier::LValueReference);
			break;
		case DeclaratorComponentKind::RValueReference:
			id = table.reference(id, ReferenceQualifier::RValueReference);
			break;
		case DeclaratorComponentKind::Array:
			if (component.payload == 0 ||
				component.payload > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
				return {{}, CanonicalTypeImportStatus::Invalid};
			}
			if (const CanonicalTypeImportStatus status = canonicalArrayElementStatus(table, id);
				status != CanonicalTypeImportStatus::Supported) {
				return {{}, status};
			}
			id = table.array(id, static_cast<size_t>(component.payload));
			break;
		case DeclaratorComponentKind::UnknownBoundArray:
			if (const CanonicalTypeImportStatus status = canonicalArrayElementStatus(table, id);
				status != CanonicalTypeImportStatus::Supported) {
				return {{}, status};
			}
			id = table.arrayOfUnknownBound(id);
			break;
		case DeclaratorComponentKind::Function: {
			// The components inside this wrapper are the return type (`id` has
			// already been built from them); parameters come from this
			// component's signature. A nested callable return has more than one
			// Function component: the node's cold signature is the outermost
			// callable and each inner callable's signature is the
			// `callable_signature` of the enclosing return FunctionType.
			const FunctionSignature* signature_ptr = orderedDeclaratorCallableSignature(syntax, components, index);
			if (signature_ptr == nullptr) {
				return {{}, CanonicalTypeImportStatus::UnmigratedCallable};
			}
			const FunctionSignature& signature = *signature_ptr;
			if (signature.class_name.isValid() ||
				(signature.noexcept_expression.has_value() && !signature.dependent_noexcept) ||
				(signature.is_noexcept && signature.dependent_noexcept)) {
				return {{}, signature.class_name.isValid()
					? CanonicalTypeImportStatus::UnmigratedCallable
					: CanonicalTypeImportStatus::Unresolved};
			}
			std::vector<TypeId> parameters;
			if (signature.hasStructuredTypes()) {
				const std::span<const FunctionType> structured_parameters =
					signature.parameter_types();
				parameters.reserve(structured_parameters.size());
				for (const FunctionType& parameter : structured_parameters) {
					const CanonicalTypeImport imported_parameter =
						importCanonicalFunctionTypeComponent(
							table, parameter, CanonicalTypeImportContext::FunctionParameter);
					if (imported_parameter.status != CanonicalTypeImportStatus::Supported) {
						return imported_parameter;
					}
					TypeId parameter_type = imported_parameter.type;
					if (table.node(parameter_type).kind == CanonicalTypeKind::Function) {
						parameter_type = table.pointer(parameter_type);
					}
					parameters.push_back(parameter_type);
				}
			} else {
				parameters.reserve(signature.parameter_type_indices.size());
				for (const TypeIndex parameter_type_index : signature.parameter_type_indices) {
					const CanonicalTypeImport imported_parameter =
						importCanonicalFunctionComponentFromProjection(
							table,
							parameter_type_index,
							0,
							ReferenceQualifier::None,
							CanonicalTypeImportContext::FunctionParameter);
					if (imported_parameter.status != CanonicalTypeImportStatus::Supported) {
						return imported_parameter;
					}
					TypeId parameter_type = imported_parameter.type;
					if (table.node(parameter_type).kind == CanonicalTypeKind::Function) {
						parameter_type = table.pointer(parameter_type);
					}
					parameters.push_back(parameter_type);
				}
			}
			const CanonicalTypeNode return_node = table.node(id);
			if (return_node.kind == CanonicalTypeKind::Function ||
				return_node.kind == CanonicalTypeKind::Array) {
				return {{}, CanonicalTypeImportStatus::Invalid};
			}
			id = table.function(
				id,
				parameters,
				signature.is_variadic,
				functionSignatureCV(signature),
				signature.function_reference_qualifier,
				signature.is_noexcept,
				toCanonicalCallingConvention(signature.calling_convention),
				toCanonicalDllLinkage(signature.linkage),
				signature.dependent_noexcept);
			break;
		}
		case DeclaratorComponentKind::MemberObjectPointer:
			// Components at higher indices were already folded into `id`, so the
			// member object pointer wraps the complete pointee shape. That pointee
			// can itself be an array (`int (Owner::*p)[N]`), which puts the array
			// component after the member pointer in the ordered spine.
			if (!component.hasMemberOwner() || !isValidCVQualifier(component.cv_qualifier)) {
				return {{}, CanonicalTypeImportStatus::Invalid};
			}
			{
				const TypeId owner = component.memberOwnerType()
					? component.memberOwnerType()
					: table.record(component.memberOwnerEntity());
				id = table.qualify(
					table.memberObjectPointer(owner, id),
					component.cv_qualifier);
			}
			break;
		case DeclaratorComponentKind::MemberFunctionPointer: {
			const FunctionSignature* signature_ptr = orderedDeclaratorCallableSignature(syntax, components, index);
			if (!component.hasMemberOwner() ||
				!isValidCVQualifier(component.cv_qualifier) ||
				signature_ptr == nullptr) {
				return {{}, CanonicalTypeImportStatus::Invalid};
			}
			// Components at higher indices were already folded into `id`, so
			// they are the callable's return type. `id` therefore carries the
			// complete return shape and overrides the flat signature
			// projection, which cannot represent an interleaved return (for
			// example `int* (Owner::*)()`).
			FunctionSignature signature = *signature_ptr;
			signature.class_name = {};
			const CanonicalTypeImport imported_function =
				importCanonicalFunctionSignature(table, signature, id);
			if (imported_function.status != CanonicalTypeImportStatus::Supported) {
				return imported_function;
			}
			const TypeId owner = component.memberOwnerType()
				? component.memberOwnerType()
				: table.record(component.memberOwnerEntity());
			id = table.qualify(
				table.memberFunctionPointer(owner, imported_function.type),
				component.cv_qualifier);
			break;
		}
		}
	}
	if (context == CanonicalTypeImportContext::FunctionParameter &&
		!components.empty()) {
		const CanonicalTypeNode outer = table.node(id);
		if (outer.kind == CanonicalTypeKind::Array) {
			id = table.pointer(outer.child);
		} else if (outer.kind == CanonicalTypeKind::Function) {
			id = table.pointer(id);
		}
	}
	return {id, CanonicalTypeImportStatus::Supported};
}

// Shared pointer/array/reference shaping after a base TypeId and top-level cv
// have been formed. Keeps parameter-array decay in one mutation-tested place.
inline CanonicalTypeImport applyCanonicalPointerArrayReference(CanonicalTypeTable& table, TypeId id, const TypeSpecifierNode& syntax,
	CanonicalTypeImportContext context, bool has_ordinary_array, bool has_pointee_array) {
	if (syntax.has_ordered_declarator()) {
		return applyCanonicalOrderedDeclarator(table, id, syntax, context);
	}
	const auto reference = syntax.reference_qualifier();
	if (has_pointee_array) {
		// T (*)[N] is pointer to array of N T. T (*)[][N] adds an unknown
		// outer bound, so the unknown wrap goes outside the known dimensions.
		if (const CanonicalTypeImportStatus status = canonicalArrayElementStatus(table, id);
			status != CanonicalTypeImportStatus::Supported) {
			return {{}, status};
		}
		if (!syntax.array_dimensions().empty()) {
			id = addCanonicalArrayDimensions(table, id, syntax.array_dimensions(), 0);
		}
		if (syntax.array_dimensions().empty() || syntax.has_unsized_outer_array_dimension()) {
			id = table.arrayOfUnknownBound(id);
		}
		id = addCanonicalPointerLevels(table, id, syntax.pointer_levels());
	} else {
		id = addCanonicalPointerLevels(table, id, syntax.pointer_levels());
		if (has_ordinary_array && context == CanonicalTypeImportContext::FunctionParameter &&
			reference == ReferenceQualifier::None) {
			const size_t first_inner_dimension = syntax.has_unsized_outer_array_dimension() ? 0 : 1;
			if (syntax.array_dimensions().size() > first_inner_dimension) {
				if (const CanonicalTypeImportStatus status = canonicalArrayElementStatus(table, id);
					status != CanonicalTypeImportStatus::Supported) {
					return {{}, status};
				}
			}
			id = addCanonicalArrayDimensions(table, id, syntax.array_dimensions(), first_inner_dimension);
			id = table.pointer(id);
		} else if (has_ordinary_array) {
			if (const CanonicalTypeImportStatus status = canonicalArrayElementStatus(table, id);
				status != CanonicalTypeImportStatus::Supported) {
				return {{}, status};
			}
			id = addCanonicalArrayDimensions(table, id, syntax.array_dimensions(), 0);
			if (syntax.has_unsized_outer_array_dimension()) {
				id = table.arrayOfUnknownBound(id);
			}
		}
	}
	if (reference != ReferenceQualifier::None) {
		id = table.reference(id, reference);
	}
	return {id, CanonicalTypeImportStatus::Supported};
}

// Recover the base independently of compatibility pointer/callable categories.
// Specialization/dependent bases retain their existing TypeIndex bridge until
// those families have a reverse nominal materializer.
inline void applyCanonicalDeclaratorBase(TypeSpecifierNode& type, const CanonicalTypeTable& table, TypeId base) {
	TypeIndex compatibility_index = type.type_index();
	CVQualifier cv = CVQualifier::None;
	CanonicalTypeNode node = table.node(base);
	while (node.kind == CanonicalTypeKind::Qualified) {
		cv |= node.qualifiers;
		base = node.child;
		node = table.node(base);
	}
	EntityId entity;
	if (node.kind == CanonicalTypeKind::Builtin) {
		const std::optional<TypeCategory> category = canonicalBuiltinToTypeCategory(node.builtin);
		if (!category.has_value()) {
			throw InternalError("canonical declarator has an invalid builtin base");
		}
		compatibility_index = nativeTypeIndex(*category);
	} else if (node.kind == CanonicalTypeKind::Record || node.kind == CanonicalTypeKind::Enum) {
		entity = node.kind == CanonicalTypeKind::Record ? table.recordEntity(base) : table.enumEntity(base);
		const TypeInfo* info = tryFindTypeInfoByEntityId(entity);
		if (info == nullptr) {
			throw InternalError("canonical declarator nominal base has no TypeInfo");
		}
		const TypeCategory category = node.kind == CanonicalTypeKind::Record ? TypeCategory::Struct : TypeCategory::Enum;
		compatibility_index = info->registeredTypeIndex().withCategory(category);
	}
	type.set_type_index(compatibility_index);
	type.set_cv_qualifier(cv);
	type.set_type_entity(entity);
}

inline TypeSpecifierNode typeSpecifierFromFunctionType(const FunctionType& type) {
	TypeSpecifierNode spec(type.type_index, TypeQualifier::None, 0, Token{}, type.cv_qualifier);
	if (type.type_entity) {
		spec.set_type_entity(type.type_entity);
	}
	spec.set_reference_qualifier(type.reference_qualifier);
	for (const CVQualifier pointer_cv : type.pointer_qualifiers) {
		spec.add_pointer_level(pointer_cv);
	}
	if (type.pointee_array_declarator) {
		spec.set_pointee_array_declarator(true);
		spec.set_pointee_array_dimensions(type.array_dimensions);
	} else if (!type.array_dimensions.empty()) {
		spec.set_array_dimensions(type.array_dimensions);
	}
	if (!type.ordered_declarator_components.empty()) {
		spec.set_ordered_declarator(type.ordered_declarator_components);
	}
	if (type.has_unsized_outer_array_dimension) {
		spec.set_unsized_outer_array_dimension(true);
	}
	if (type.is_pack_expansion) {
		spec.set_pack_expansion(true);
	}
	if (type.canonical_type_id && type.ordered_declarator_components.empty()) {
		const CanonicalDeclaratorExport exported = exportCanonicalDeclarator(requireFrontendContext().canonicalTypes(), type.canonical_type_id);
		const bool has_non_projectable_component = std::ranges::any_of(
			exported.components,
			[](const DeclaratorComponent& component) {
				return component.kind == DeclaratorComponentKind::Function || component.kind == DeclaratorComponentKind::MemberObjectPointer ||
					component.kind == DeclaratorComponentKind::MemberFunctionPointer;
			});
		if (exported.status == CanonicalTypeImportStatus::Supported && !has_non_projectable_component && !exported.components.empty()) {
			spec.set_ordered_declarator(exported.components);
		}
	}
	if (type.template_parameter_name.isValid()) {
		spec.set_template_parameter_identity(type.template_parameter_name);
	}
	if (type.template_parameter_decl) {
		spec.set_template_parameter_decl(type.template_parameter_decl, type.template_parameter_index);
	}
	if (type.injected_class_declaration != nullptr) {
		spec.set_injected_class_declaration(type.injected_class_declaration);
	}
	if (type.member_class_name.isValid()) {
		spec.set_member_class_name(type.member_class_name);
	}
	if (type.callable_signature) {
		spec.set_function_signature(*type.callable_signature);
	}
	return spec;
}

inline CanonicalTypeImport importCanonicalTypeImpl(CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax, CanonicalTypeImportContext context);

inline CanonicalTypeImport importCanonicalShapedBase(CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax, CanonicalTypeImportContext context, TypeId id);

// A specifier rebuilt from a TypeIndex or FunctionType has no entity stamp.
// When the direct import is UnmigratedNominal, recover the published class and
// reapply this specifier's pointer, cv, array, and parameter adjustment. The
// semantic layer stamps identity onto structured signature components, so this
// stays a fallback for callers that still publish a bare TypeIndex.
inline CanonicalTypeImport importCanonicalNominalComponent(CanonicalTypeTable& table, const TypeSpecifierNode& syntax,
	CanonicalTypeImportContext context) {
	const CanonicalTypeImport imported = importCanonicalTypeImpl(table, syntax, context);
	if (imported.status != CanonicalTypeImportStatus::UnmigratedNominal || !syntax.type_index().is_valid()) {
		return imported;
	}
	const TypeInfo* type_info = tryGetTypeInfo(syntax.type_index());
	if (type_info == nullptr) {
		return imported;
	}
	const CanonicalTypeImport imported_class = importCanonicalClassTypeInfo(table, *type_info);
	if (imported_class.status != CanonicalTypeImportStatus::Supported) {
		return imported_class;
	}
	return importCanonicalShapedBase(table, syntax, context, imported_class.type);
}

inline CanonicalTypeImport importCanonicalFunctionTypeComponent(CanonicalTypeTable& table,
	const FunctionType& type, CanonicalTypeImportContext context) {
	if (type.canonical_type_id) {
		return {type.canonical_type_id, CanonicalTypeImportStatus::Supported};
	}
	return importCanonicalNominalComponent(table, typeSpecifierFromFunctionType(type), context);
}

inline CVQualifier functionSignatureCV(const FunctionSignature& signature) {
	CVQualifier cv = CVQualifier::None;
	if (signature.is_const) {
		cv |= CVQualifier::Const;
	}
	if (signature.is_volatile) {
		cv |= CVQualifier::Volatile;
	}
	return cv;
}

inline EntityId resolveMemberClassEntity(const TypeSpecifierNode& syntax) {
	if (syntax.has_member_class_entity()) {
		return syntax.member_class_entity();
	}
	if (syntax.has_injected_class_declaration() &&
		syntax.injected_class_declaration()->has_entity_id()) {
		return syntax.injected_class_declaration()->entity_id();
	}
	return {};
}

inline EntityId resolveNamedTypeEntity(const TypeSpecifierNode& syntax) {
	if (syntax.has_type_entity()) {
		return syntax.type_entity();
	}
	if (syntax.has_injected_class_declaration() &&
		syntax.injected_class_declaration()->has_entity_id()) {
		return syntax.injected_class_declaration()->entity_id();
	}
	return {};
}

// Opaque Record import for published class/struct types. Alias and unpublished
// nominal forms stay deferred until their EntityId path lands.
inline CanonicalTypeImport importCanonicalRecord(CanonicalTypeTable& table, const TypeSpecifierNode& syntax, CanonicalTypeImportContext context) {
	// An instantiated nested declaration shares its pattern EntityId across
	// enclosing specializations. Leave it unmigrated here. The nominal-component
	// fallback recovers the owner specialization, and this importer must not
	// instantiate that class-source walk.
	if (syntax.has_injected_class_declaration()) {
		const StructDeclarationNode* pattern = syntax.injected_class_declaration()->injected_class_pattern_declaration();
		if (pattern != nullptr && pattern->has_entity_id() && !pattern->has_template_decl_id()) {
			return {{}, CanonicalTypeImportStatus::UnmigratedNominal};
		}
	}
	const EntityId entity = resolveNamedTypeEntity(syntax);
	if (!entity) {
		return {{}, CanonicalTypeImportStatus::UnmigratedNominal};
	}
	auto id = table.record(entity);
	id = table.qualify(id, syntax.cv_qualifier());
	if (syntax.has_ordered_declarator()) {
		return applyCanonicalOrderedDeclarator(
			table, id, syntax, context);
	}
	id = addCanonicalPointerLevels(table, id, syntax.pointer_levels());
	if (syntax.reference_qualifier() != ReferenceQualifier::None) {
		id = table.reference(id, syntax.reference_qualifier());
	}
	return {id, CanonicalTypeImportStatus::Supported};
}

inline CanonicalTypeImport importCanonicalEnum(CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax,
	CanonicalTypeImportContext context) {
	const EntityId entity = resolveNamedTypeEntity(syntax);
	if (!entity) {
		return {{}, CanonicalTypeImportStatus::UnmigratedNominal};
	}
	auto id = table.enumeration(entity);
	id = table.qualify(id, syntax.cv_qualifier());
	if (syntax.has_ordered_declarator()) {
		return applyCanonicalOrderedDeclarator(
			table, id, syntax, context);
	}
	id = addCanonicalPointerLevels(table, id, syntax.pointer_levels());
	if (syntax.reference_qualifier() != ReferenceQualifier::None) {
		id = table.reference(id, syntax.reference_qualifier());
	}
	return {id, CanonicalTypeImportStatus::Supported};
}

// Published class and enum identity lives on the type index when a declarator
// copied the category and array bounds without copying the entity. Array import
// reads that publication; it does not invent an entity from spelling.
inline EntityId publishedNominalEntity(const TypeSpecifierNode& syntax) {
	const EntityId direct = resolveNamedTypeEntity(syntax);
	if (direct) {
		return direct;
	}
	const TypeInfo* type_info = tryGetTypeInfo(syntax.type_index());
	if (type_info == nullptr || type_info->isTypeAlias()) {
		return {};
	}
	if (syntax.category() == TypeCategory::Struct) {
		const StructTypeInfo* struct_info = type_info->getStructInfo();
		if (struct_info == nullptr || struct_info->declaration_node == nullptr || !struct_info->declaration_node->has_entity_id()) {
			return {};
		}
		return struct_info->declaration_node->entity_id();
	}
	if (syntax.category() == TypeCategory::Enum) {
		const EnumTypeInfo* enum_info = type_info->getEnumInfo();
		if (enum_info == nullptr || enum_info->declaration_node == nullptr || !enum_info->declaration_node->has_entity_id()) {
			return {};
		}
		return enum_info->declaration_node->entity_id();
	}
	return {};
}

// Defined in CanonicalTypeAdapter_NominalArray.cpp. A class or enum array whose
// element identity is only on the type index, including an instantiated class
// template, needs the legacy type registry. The host architecture test never
// builds that shape and defines this as UnmigratedNominal.
CanonicalTypeImport importCanonicalNominalArrayWithoutDirectEntity(CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax, CanonicalTypeImportContext context);

inline CanonicalTypeImport importPublishedNominalArray(CanonicalTypeTable& table, const TypeSpecifierNode& syntax,
	CanonicalTypeImportContext context, EntityId entity, bool is_record, bool has_ordinary_array, bool has_pointee_array) {
	if (!entity || (is_record && !table.hasRecordLayout(entity)) || (!is_record && !table.hasEnumLayout(entity))) {
		return {{}, CanonicalTypeImportStatus::UnmigratedNominal};
	}
	CanonicalTypeTransaction transaction(table);
	const TypeId element = is_record ? table.record(entity) : table.enumeration(entity);
	TypeId id = table.qualify(element, syntax.cv_qualifier());
	// Share the builtin/dependent array shaping so an unknown outer bound is
	// represented for nominal elements exactly as for builtin ones.
	const CanonicalTypeImport shaped = applyCanonicalPointerArrayReference(table, id, syntax, context, has_ordinary_array, has_pointee_array);
	if (shaped.status != CanonicalTypeImportStatus::Supported) {
		return shaped;
	}
	transaction.commit();
	return shaped;
}

inline CanonicalTypeImport importCanonicalCompleteNominalArray(CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax, CanonicalTypeImportContext context) {
	const bool is_record = syntax.category() == TypeCategory::Struct;
	const bool has_ordinary_array = syntax.is_array() && !syntax.has_pointee_array_declarator();
	const bool has_pointee_array = syntax.has_pointee_array_declarator();
	if (!has_ordinary_array && !has_pointee_array) {
		return {{}, CanonicalTypeImportStatus::UnmigratedNominal};
	}
	if (has_pointee_array && syntax.pointer_levels().empty()) {
		return {{}, CanonicalTypeImportStatus::Invalid};
	}
	if (has_ordinary_array && syntax.array_dimensions().empty() && !syntax.has_unsized_outer_array_dimension()) {
		return {{}, CanonicalTypeImportStatus::UnmigratedNominal};
	}
	for (const size_t extent : syntax.array_dimensions()) {
		if (extent == 0) {
			return {{}, CanonicalTypeImportStatus::UnmigratedNominal};
		}
	}
	const EntityId entity = resolveNamedTypeEntity(syntax);
	if (entity) {
		return importPublishedNominalArray(table, syntax, context, entity, is_record, has_ordinary_array, has_pointee_array);
	}
	return importCanonicalNominalArrayWithoutDirectEntity(table, syntax, context);
}

inline CanonicalCallingConvention toCanonicalCallingConvention(CallingConvention convention) {
	switch (convention) {
	case CallingConvention::Default:
		return CanonicalCallingConvention::Default;
	case CallingConvention::Cdecl:
		return CanonicalCallingConvention::Cdecl;
	case CallingConvention::Stdcall:
		return CanonicalCallingConvention::Stdcall;
	case CallingConvention::Fastcall:
		return CanonicalCallingConvention::Fastcall;
	case CallingConvention::Vectorcall:
		return CanonicalCallingConvention::Vectorcall;
	case CallingConvention::Thiscall:
		return CanonicalCallingConvention::Thiscall;
	case CallingConvention::Clrcall:
		return CanonicalCallingConvention::Clrcall;
	}
	throw InternalError("canonical type adapter: unknown calling convention");
}

inline CanonicalDllLinkage toCanonicalDllLinkage(Linkage linkage) {
	switch (linkage) {
	case Linkage::DllImport:
		return CanonicalDllLinkage::Import;
	case Linkage::DllExport:
		return CanonicalDllLinkage::Export;
	case Linkage::None:
	case Linkage::C:
	case Linkage::CPlusPlus:
		return CanonicalDllLinkage::None;
	}
	throw InternalError("canonical type adapter: unknown linkage");
}

inline TypeSpecifierNode typeSpecifierFromTypeIndexProjection(
	TypeIndex type_index,
	int pointer_depth,
	ReferenceQualifier reference_qualifier) {
	TypeSpecifierNode spec(type_index, TypeQualifier::None, 0, Token{}, CVQualifier::None);
	spec.set_reference_qualifier(reference_qualifier);
	if (pointer_depth > 0) {
		spec.add_pointer_levels(pointer_depth);
	}
	return spec;
}

inline CanonicalTypeImport importCanonicalFunctionComponentFromProjection(
	CanonicalTypeTable& table,
	TypeIndex type_index,
	int pointer_depth,
	ReferenceQualifier reference_qualifier,
	CanonicalTypeImportContext context) {
	if (type_index.category() == TypeCategory::Invalid) {
		return {{}, CanonicalTypeImportStatus::UnmigratedCallable};
	}
	return importCanonicalNominalComponent(table, typeSpecifierFromTypeIndexProjection(type_index, pointer_depth, reference_qualifier), context);
}

inline CanonicalTypeImport importCanonicalFunctionSignature(
	CanonicalTypeTable& table,
	const FunctionSignature& signature,
	TypeId return_type_override) {
	// Retained noexcept(expr) needs a published ExprId before canonical import.
	if (signature.noexcept_expression.has_value() && !signature.dependent_noexcept) {
		return {{}, CanonicalTypeImportStatus::Unresolved};
	}
	if (signature.is_noexcept && signature.dependent_noexcept) {
		return {{}, CanonicalTypeImportStatus::Unresolved};
	}

	// Structured return uses FunctionType; otherwise recover from the flat
	// TypeIndex projection that older signature writers still publish.
	const CanonicalTypeImport imported_return = return_type_override
		? CanonicalTypeImport{
			return_type_override,
			CanonicalTypeImportStatus::Supported}
		: signature.hasStructuredTypes()
		? importCanonicalFunctionTypeComponent(
			table, signature.return_type(), CanonicalTypeImportContext::Exact)
		: importCanonicalFunctionComponentFromProjection(
			table,
			signature.return_type_index,
			signature.return_pointer_depth,
			signature.return_reference_qualifier,
			CanonicalTypeImportContext::Exact);
	if (imported_return.status != CanonicalTypeImportStatus::Supported) {
		return imported_return;
	}

	std::vector<TypeId> parameters;
	auto appendFunctionParameter = [&table, &parameters](TypeId parameter_type) {
		const CanonicalTypeNode parameter = table.node(parameter_type);
		if (parameter.kind == CanonicalTypeKind::Array) {
			parameter_type = table.pointer(parameter.child);
		} else if (parameter.kind == CanonicalTypeKind::Function) {
			parameter_type = table.pointer(parameter_type);
		}
		// [dcl.fct]/5 removes top-level cv after array and function adjustment.
		parameters.push_back(table.withoutTopLevelQualifiers(parameter_type));
	};
	const std::span<const FunctionType> structured_parameters = signature.parameter_types();
	if (!structured_parameters.empty()) {
		parameters.reserve(structured_parameters.size());
		for (const FunctionType& parameter : structured_parameters) {
			const auto imported_parameter = importCanonicalFunctionTypeComponent(
				table, parameter, CanonicalTypeImportContext::FunctionParameter);
			if (imported_parameter.status != CanonicalTypeImportStatus::Supported) {
				return imported_parameter;
			}
			appendFunctionParameter(imported_parameter.type);
		}
	} else {
		parameters.reserve(signature.parameter_type_indices.size());
		for (const TypeIndex parameter_type_index : signature.parameter_type_indices) {
			const auto imported_parameter = importCanonicalFunctionComponentFromProjection(
				table,
				parameter_type_index,
				0,
				ReferenceQualifier::None,
				CanonicalTypeImportContext::FunctionParameter);
			if (imported_parameter.status != CanonicalTypeImportStatus::Supported) {
				return imported_parameter;
			}
			appendFunctionParameter(imported_parameter.type);
		}
	}

	return {
		table.function(
			imported_return.type,
			parameters,
			signature.is_variadic,
			functionSignatureCV(signature),
			signature.function_reference_qualifier,
			signature.is_noexcept,
			toCanonicalCallingConvention(signature.calling_convention),
			toCanonicalDllLinkage(signature.linkage),
			signature.dependent_noexcept),
		CanonicalTypeImportStatus::Supported};
}

inline CanonicalTypeImport importCanonicalMemberPointerReturnBase(
	CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax,
	const FunctionSignature& signature,
	bool strip_return_declarator) {
	// Ordered member-pointer spines carry the callable's return declarator as
	// components, so only the return base identity is needed here. Preserve a
	// template-specialization owner, otherwise recover the structured return
	// component or its flat projection. When the spine already carries the
	// return declarator, the signature return keeps a compatibility shape that
	// must not be applied a second time.
	if (syntax.has_template_specialization()) {
		TypeSpecifierNode return_base = syntax;
		return_base.clear_declarator_shape();
		return_base.clear_function_signature();
		return_base.clear_member_class_identity();
		return_base.set_cv_qualifier(CVQualifier::None);
		return importCanonicalTemplateSpecialization(
			table,
			return_base,
			CanonicalTypeImportContext::Exact);
	}
	if (signature.hasStructuredTypes()) {
		if (!strip_return_declarator) {
			return importCanonicalFunctionTypeComponent(
				table,
				signature.return_type(),
				CanonicalTypeImportContext::Exact);
		}
		TypeSpecifierNode return_base =
			typeSpecifierFromFunctionType(signature.return_type());
		return_base.clear_declarator_shape();
		return importCanonicalTypeImpl(
			table, return_base, CanonicalTypeImportContext::Exact);
	}
	return importCanonicalFunctionComponentFromProjection(
		table,
		signature.return_type_index,
		strip_return_declarator ? 0 : signature.return_pointer_depth,
		strip_return_declarator
			? ReferenceQualifier::None
			: signature.return_reference_qualifier,
		CanonicalTypeImportContext::Exact);
}

inline CanonicalTypeImport importCanonicalMemberPointerFunctionSignature(
	CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax,
	const FunctionSignature& signature) {
	TypeId return_type_override{};
	if (syntax.has_template_specialization()) {
		TypeSpecifierNode return_base = syntax;
		return_base.clear_declarator_shape();
		return_base.clear_function_signature();
		return_base.clear_member_class_identity();
		return_base.set_cv_qualifier(CVQualifier::None);
		const CanonicalTypeImport imported_return_base =
			importCanonicalTemplateSpecialization(
				table,
				return_base,
				CanonicalTypeImportContext::Exact);
		if (imported_return_base.status !=
			CanonicalTypeImportStatus::Supported) {
			return imported_return_base;
		}
		return_type_override = imported_return_base.type;
		if (signature.hasStructuredTypes()) {
			const TypeSpecifierNode return_shape =
				typeSpecifierFromFunctionType(signature.return_type());
			return_type_override = table.qualify(
				return_type_override,
				return_shape.cv_qualifier());
			const bool has_pointee_array =
				return_shape.has_pointee_array_declarator();
			const bool has_ordinary_array =
				return_shape.is_array() && !has_pointee_array;
			const CanonicalTypeImport shaped_return = applyCanonicalPointerArrayReference(table, return_type_override, return_shape, CanonicalTypeImportContext::Exact,
				has_ordinary_array, has_pointee_array);
			if (shaped_return.status != CanonicalTypeImportStatus::Supported) {
				return shaped_return;
			}
			return_type_override = shaped_return.type;
		}
	}
	return importCanonicalFunctionSignature(
		table,
		signature,
		return_type_override);
}

// Member pointers require a published class EntityId. Spelling-only owners stay
// UnmigratedCallable. MemberObjectPointer category that erased the pointee type
// also stays deferred.
inline CanonicalTypeImport importCanonicalMemberPointer(CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax) {
	if (syntax.has_ordered_declarator()) {
		const std::span<const DeclaratorComponent> components =
			syntax.declarator_components();
		if (components.empty()) {
			return {{}, CanonicalTypeImportStatus::Invalid};
		}
		// A member function pointer may be followed by the callable's return
		// declarator (for example `int* (Owner::*)()`), so it is not always the
		// innermost component. Its return base still has to be imported before
		// the spine is applied.
		bool has_member_function_pointer = false;
		size_t member_function_pointer_index = components.size();
		for (size_t index = 0; index < components.size(); ++index) {
			if (components[index].kind ==
				DeclaratorComponentKind::MemberFunctionPointer) {
				has_member_function_pointer = true;
				member_function_pointer_index = index;
				break;
			}
		}
		if (has_member_function_pointer) {
			const FunctionSignature* signature_ptr = orderedDeclaratorCallableSignature(syntax, components, member_function_pointer_index);
			if (signature_ptr == nullptr) {
				return {{}, CanonicalTypeImportStatus::UnmigratedCallable};
			}
			FunctionSignature signature = *signature_ptr;
			signature.class_name = {};
			const bool has_trailing_return_declarator =
				member_function_pointer_index + 1 < components.size();
			const CanonicalTypeImport imported_return_base =
				importCanonicalMemberPointerReturnBase(
					table,
					syntax,
					signature,
					has_trailing_return_declarator);
			if (imported_return_base.status !=
				CanonicalTypeImportStatus::Supported) {
				return imported_return_base;
			}
			return applyCanonicalOrderedDeclarator(
				table,
				imported_return_base.type,
				syntax,
				CanonicalTypeImportContext::Exact);
		}
		if (std::ranges::none_of(components, [](const DeclaratorComponent& component) {
			return component.kind == DeclaratorComponentKind::MemberObjectPointer;
		})) {
			return {{}, CanonicalTypeImportStatus::Invalid};
		}
		const bool has_explicit_pointee = syntax.category() == TypeCategory::MemberObjectPointer;
		if (has_explicit_pointee && !syntax.has_member_object_pointee()) {
			return {{}, CanonicalTypeImportStatus::UnmigratedCallable};
		}
		TypeSpecifierNode base = has_explicit_pointee ? syntax.member_object_pointee() : syntax;
		// The enclosing reference and every other wrapper are applied from the
		// spine. A flat reference on syntax must not qualify this base as well.
		if (!has_explicit_pointee) {
			base.clear_declarator_shape();
			base.clear_member_class_identity();
			base.clear_injected_class_declaration();
			base.clear_function_signature();
		}
		tryBindPublishedTypeEntity(base);
		const CanonicalTypeImport imported_base = importCanonicalTypeImpl(table, base, CanonicalTypeImportContext::Exact);
		if (imported_base.status != CanonicalTypeImportStatus::Supported) {
			return imported_base;
		}
		return applyCanonicalOrderedDeclarator(table, imported_base.type, syntax, CanonicalTypeImportContext::Exact);
	}
	// An array of member pointers stores the member pointer as its element. The
	// flat projection carries the bounds on the same specifier, so import the
	// element first and put the extents outside it ([dcl.array]). Leaving the
	// bounds on the pointee would turn `int C::*cells[2]` into a member pointer
	// to an array and drop the outer extent from the canonical shape.
	if (syntax.is_array() && !syntax.has_pointee_array_declarator()) {
		TypeSpecifierNode element = syntax;
		element.set_array_dimensions({});
		element.set_reference_qualifier(ReferenceQualifier::None);
		const CanonicalTypeImport imported_element = importCanonicalMemberPointer(table, element);
		if (imported_element.status != CanonicalTypeImportStatus::Supported) {
			return imported_element;
		}
		CanonicalTypeTransaction transaction(table);
		TypeId id = imported_element.type;
		if (!syntax.array_dimensions().empty()) {
			id = addCanonicalArrayDimensions(table, id, syntax.array_dimensions(), 0);
		}
		if (syntax.has_unsized_outer_array_dimension()) {
			id = table.arrayOfUnknownBound(id);
		}
		if (syntax.reference_qualifier() != ReferenceQualifier::None) {
			id = table.reference(id, syntax.reference_qualifier());
		}
		transaction.commit();
		return {id, CanonicalTypeImportStatus::Supported};
	}
	CVQualifier member_pointer_cv = syntax.cv_qualifier();
	if (!syntax.pointer_levels().empty()) {
		const CVQualifier outer_pointer_cv =
			syntax.pointer_levels().back().cv_qualifier;
		if (!isValidCVQualifier(outer_pointer_cv)) {
			return {{}, CanonicalTypeImportStatus::Invalid};
		}
		member_pointer_cv = outer_pointer_cv;
	}
	const TypeId owner = syntax.has_member_class_type_id()
		? syntax.member_class_type_id()
		: TypeId{};
	const EntityId owner_entity = resolveMemberClassEntity(syntax);
	if (!owner && !owner_entity) {
		return {{}, CanonicalTypeImportStatus::UnmigratedCallable};
	}
	const TypeId canonical_owner = resolvePublishedCanonicalOwner(table, owner ? owner : table.record(owner_entity));
	if (syntax.category() == TypeCategory::MemberFunctionPointer ||
		(syntax.has_function_signature() && syntax.has_member_class())) {
		if (!syntax.has_function_signature()) {
			return {{}, CanonicalTypeImportStatus::UnmigratedCallable};
		}
		FunctionSignature signature = syntax.function_signature();
		signature.class_name = {};
		const auto imported_function =
			importCanonicalMemberPointerFunctionSignature(
				table,
				syntax,
				signature);
		if (imported_function.status != CanonicalTypeImportStatus::Supported) {
			return imported_function;
		}
		auto id = table.memberFunctionPointer(canonical_owner, imported_function.type);
		id = table.qualify(id, member_pointer_cv);
		if (syntax.reference_qualifier() != ReferenceQualifier::None) {
			id = table.reference(id, syntax.reference_qualifier());
		}
		return {id, CanonicalTypeImportStatus::Supported};
	}
	if (syntax.category() == TypeCategory::MemberObjectPointer) {
		// Cast/NTTP forms overwrite the flat pointee category. The parser keeps
		// the pre-rewrite pointee specifier as syntax; import it structurally and
		// fail closed when it is absent or does not import.
		if (!syntax.has_member_object_pointee()) {
			return {{}, CanonicalTypeImportStatus::UnmigratedCallable};
		}
		const CanonicalTypeImport imported_pointee = importCanonicalTypeImpl(
			table, syntax.member_object_pointee(), CanonicalTypeImportContext::Exact);
		if (imported_pointee.status != CanonicalTypeImportStatus::Supported) {
			return imported_pointee;
		}
		auto id = table.memberObjectPointer(canonical_owner, imported_pointee.type);
		id = table.qualify(id, member_pointer_cv);
		if (syntax.reference_qualifier() != ReferenceQualifier::None) {
			id = table.reference(id, syntax.reference_qualifier());
		}
		return {id, CanonicalTypeImportStatus::Supported};
	}
	if (!syntax.has_member_class()) {
		return {{}, CanonicalTypeImportStatus::UnmigratedCallable};
	}
	TypeSpecifierNode pointee = syntax;
	pointee.clear_member_class_identity();
	pointee.clear_injected_class_declaration();
	pointee.remove_pointer_level();
	pointee.set_reference_qualifier(ReferenceQualifier::None);
	tryBindPublishedTypeEntity(pointee);
	const auto imported_pointee = importCanonicalTypeImpl(
		table, pointee, CanonicalTypeImportContext::Exact);
	if (imported_pointee.status != CanonicalTypeImportStatus::Supported) {
		return imported_pointee;
	}
	auto id = table.memberObjectPointer(canonical_owner, imported_pointee.type);
	id = table.qualify(id, member_pointer_cv);
	if (syntax.reference_qualifier() != ReferenceQualifier::None) {
		id = table.reference(id, syntax.reference_qualifier());
	}
	return {id, CanonicalTypeImportStatus::Supported};
}

// [dcl.ptr]/1: every `*` in a declarator introduces one pointer level. A
// callable carries that stack either in `pointer_levels()` or in an ordered
// declarator whose components are all pointers; consume one representation only
// so `T (**)(T)` keeps both levels without applying either twice. A Function or
// member-pointer component owns another signature or an owner identity and
// stays on the opaque path.
inline bool hasPointerOnlyOrderedDeclarator(const TypeSpecifierNode& syntax) {
	if (!syntax.has_ordered_declarator()) {
		return false;
	}
	for (const DeclaratorComponent& component : syntax.declarator_components()) {
		if (component.kind != DeclaratorComponentKind::Pointer) {
			return false;
		}
	}
	return true;
}

// Apply the declarator shape a callable specifier carries to an already built
// function type: the pointer stack (including the implicit FunctionPointer
// pointer), cv, reference, array bounds, and [dcl.fct]/5 parameter adjustment.
// Importers that construct the function from canonical components share this so
// the outer shape cannot drift from `importCanonicalCallable`.
inline TypeId shapeCanonicalCallableType(CanonicalTypeTable& table, TypeId function, const TypeSpecifierNode& syntax, CanonicalTypeImportContext context) {
	TypeId id = function;
	if (syntax.category() == TypeCategory::FunctionPointer || !syntax.pointer_levels().empty() || hasPointerOnlyOrderedDeclarator(syntax)) {
		// FunctionPointer with no recorded levels is a single pointer-to-function
		// (`int (*)(Args)`, [dcl.fct]/1): add one wrapper. Recorded levels are the
		// complete wrapper stack, including `int (**)(Args)` carried as two
		// levels or as two ordered pointer components, so do not also add a
		// category wrap (legacy decltype aliases can carry a redundant level).
		if (syntax.has_ordered_declarator()) {
			// [dcl.declarators]/1: the ordered spine runs from the
			// declarator-id outward, so apply its pointer components backwards.
			const std::span<const DeclaratorComponent> components = syntax.declarator_components();
			for (size_t index = components.size(); index > 0; --index) {
				id = table.qualify(table.pointer(id), components[index - 1].cv_qualifier);
			}
		} else if (syntax.pointer_levels().empty()) {
			id = table.pointer(id);
		} else {
			id = addCanonicalPointerLevels(table, id, syntax.pointer_levels());
		}
	}
	id = table.qualify(id, syntax.cv_qualifier());
	if (syntax.reference_qualifier() != ReferenceQualifier::None) {
		id = table.reference(id, syntax.reference_qualifier());
	}
	// A projectable flat callable shape can carry array bounds around the
	// callable element: `int (*a[2])(int)` is an array of two function
	// pointers. The cold signature shaped the element and any pointer wrappers;
	// wrap the recorded bounds around it ([dcl.array]).
	if (syntax.is_array() && !syntax.has_pointee_array_declarator()) {
		if (!syntax.array_dimensions().empty()) {
			id = addCanonicalArrayDimensions(table, id, syntax.array_dimensions(), 0);
		}
		if (syntax.has_unsized_outer_array_dimension()) {
			id = table.arrayOfUnknownBound(id);
		}
	}
	// [dcl.fct]/5 parameter adjustment: a function type or an array type becomes
	// a pointer to its element/function.
	if (context == CanonicalTypeImportContext::FunctionParameter) {
		const CanonicalTypeNode outer = table.node(table.withoutTopLevelQualifiers(id));
		if (outer.kind == CanonicalTypeKind::Array) {
			id = table.pointer(outer.child);
		} else if (outer.kind == CanonicalTypeKind::Function) {
			id = table.pointer(id);
		}
	}
	return id;
}

// Free-function and function-pointer shapes.
inline CanonicalTypeImport importCanonicalCallable(CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax, CanonicalTypeImportContext context) {
	if (syntax.has_ordered_declarator()) {
		// A function component owns the signature on this specifier. If the
		// ordered declarator only wraps a callable alias (for example, a pointer
		// to an array of function pointers), the signature instead describes the
		// base and must be imported before applying the outer spine.
		bool has_function_component = false;
		for (const DeclaratorComponent& component : syntax.declarator_components()) {
			has_function_component = has_function_component ||
				component.kind == DeclaratorComponentKind::Function ||
				component.kind == DeclaratorComponentKind::MemberFunctionPointer;
		}
		TypeSpecifierNode base = syntax;
		base.clear_declarator_shape();
		if (has_function_component) {
			base.clear_function_signature();
		}
		const CanonicalTypeImport imported_base = importCanonicalTypeImpl(
			table, base, CanonicalTypeImportContext::Exact);
		if (imported_base.status != CanonicalTypeImportStatus::Supported) {
			return imported_base;
		}
		return applyCanonicalOrderedDeclarator(
			table, imported_base.type, syntax, context);
	}
	if (syntax.has_member_class() ||
		syntax.category() == TypeCategory::MemberFunctionPointer ||
		syntax.category() == TypeCategory::MemberObjectPointer) {
		return importCanonicalMemberPointer(table, syntax);
	}
	if (!syntax.has_function_signature()) {
		return {{}, CanonicalTypeImportStatus::UnmigratedCallable};
	}
	const FunctionSignature& signature = syntax.function_signature();
	if (signature.class_name.isValid()) {
		return {{}, CanonicalTypeImportStatus::UnmigratedCallable};
	}
	const auto imported_function = importCanonicalFunctionSignature(
		table,
		signature,
		TypeId{});
	if (imported_function.status != CanonicalTypeImportStatus::Supported) {
		return imported_function;
	}
	return {shapeCanonicalCallableType(table, imported_function.type, syntax, context), CanonicalTypeImportStatus::Supported};
}

// Shared validation and shaping for opaque canonical bases. Callers own the
// surrounding transaction so a deferred declarator retains no new wrappers.
inline CanonicalTypeImport importCanonicalShapedBase(CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax, CanonicalTypeImportContext context, TypeId id) {
	if (!isValidCVQualifier(syntax.cv_qualifier())) {
		return {{}, CanonicalTypeImportStatus::Invalid};
	}
	if (syntax.has_ordered_declarator()) {
		return applyCanonicalOrderedDeclarator(table, table.qualify(id, syntax.cv_qualifier()), syntax, context);
	}
	const auto reference = syntax.reference_qualifier();
	if (reference != ReferenceQualifier::None && reference != ReferenceQualifier::LValueReference &&
		reference != ReferenceQualifier::RValueReference) {
		return {{}, CanonicalTypeImportStatus::Invalid};
	}
	for (const auto& pointer : syntax.pointer_levels()) {
		if (!isValidCVQualifier(pointer.cv_qualifier)) {
			return {{}, CanonicalTypeImportStatus::Invalid};
		}
	}
	const bool has_ordinary_array = syntax.is_array() && !syntax.has_pointee_array_declarator();
	const bool has_pointee_array = syntax.has_pointee_array_declarator();
	const bool has_array_shape = has_ordinary_array || has_pointee_array ||
		!syntax.array_dimensions().empty() || syntax.has_unsized_outer_array_dimension();
	if (has_array_shape) {
		if ((!has_ordinary_array && !has_pointee_array) ||
			(syntax.has_unsized_outer_array_dimension() && !has_ordinary_array && !has_pointee_array) ||
			(has_pointee_array && syntax.pointer_levels().empty())) {
			return {{}, CanonicalTypeImportStatus::Invalid};
		}
		if (has_ordinary_array && syntax.array_dimensions().empty() &&
			!syntax.has_unsized_outer_array_dimension()) {
			return {{}, CanonicalTypeImportStatus::UnmigratedArray};
		}
		for (const size_t extent : syntax.array_dimensions()) {
			if (extent == 0) {
				return {{}, CanonicalTypeImportStatus::UnmigratedArray};
			}
		}
	}
	id = table.qualify(id, syntax.cv_qualifier());
	return applyCanonicalPointerArrayReference(table, id, syntax, context, has_ordinary_array, has_pointee_array);
}

// Read the published binding for an unwrapped parameter without interning a type.
inline std::optional<uint32_t> tryGetUnqualifiedCanonicalTemplateParameterIndex(const TypeSpecifierNode& syntax, TemplateDeclId owner) {
	if (!owner || syntax.template_decl_id() != owner || syntax.cv_qualifier() != CVQualifier::None ||
		syntax.is_pointer() || syntax.is_reference() || syntax.is_array() || syntax.has_pointee_array_declarator() ||
		!syntax.array_dimensions().empty() || syntax.has_ordered_declarator() || syntax.has_function_signature() ||
		syntax.has_member_class() || syntax.is_pack_expansion() || syntax.has_concept_constraint() ||
		syntax.has_dependent_name_type() || syntax.has_template_specialization()) {
		return std::nullopt;
	}
	return syntax.template_parameter_index();
}

// Opaque type-template-parameter import. Spelling-only bindings stay Unresolved
// until TemplateDeclId + parameter index are published onto the specifier.
inline CanonicalTypeImport importCanonicalTemplateParameter(CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax, CanonicalTypeImportContext context) {
	if (!syntax.has_template_parameter_decl()) {
		return {{}, CanonicalTypeImportStatus::Unresolved};
	}
	return importCanonicalShapedBase(table, syntax, context,
		table.templateParameter(syntax.template_decl_id(), syntax.template_parameter_index()));
}

// Spec import accepts stamped Type and literal-NTTP ExprId args. Unstamped
// template-ids and args that do not import as Supported stay Unresolved.
inline CanonicalTypeImport importCanonicalTemplateSpecialization(CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax, CanonicalTypeImportContext context) {
	if (!syntax.has_template_specialization()) {
		return {{}, CanonicalTypeImportStatus::Unresolved};
	}
	std::vector<CanonicalTemplateArgument> argument_ids;
	argument_ids.reserve(syntax.specialization_arg_count());
	for (size_t index = 0; index < syntax.specialization_arg_count(); ++index) {
		if (syntax.specialization_arg_is_type(index)) {
			const CanonicalTypeImport imported_argument = importCanonicalTypeImpl(
				table, syntax.specialization_arg_type(index), CanonicalTypeImportContext::Exact);
			if (imported_argument.status != CanonicalTypeImportStatus::Supported) {
				return {{}, imported_argument.status == CanonicalTypeImportStatus::Invalid
					? CanonicalTypeImportStatus::Invalid
					: CanonicalTypeImportStatus::Unresolved};
			}
			argument_ids.push_back(CanonicalTemplateArgument::makeType(imported_argument.type));
			continue;
		}
		if (syntax.specialization_arg_is_template(index)) {
			const TemplateDeclId template_decl = syntax.specialization_arg_template(index);
			if (!template_decl) {
				return {{}, CanonicalTypeImportStatus::Unresolved};
			}
			argument_ids.push_back(CanonicalTemplateArgument::makeTemplate(template_decl,
				syntax.specialization_arg_template_owner(index)));
			continue;
		}
		if (syntax.specialization_arg_is_dependent_template(index)) {
			const SpecDependentTemplateArg template_parameter =
				syntax.specialization_arg_dependent_template(index);
			if (!template_parameter.template_decl) {
				return {{}, CanonicalTypeImportStatus::Unresolved};
			}
			argument_ids.push_back(CanonicalTemplateArgument::makeDependentTemplate(
				template_parameter.template_decl,
				template_parameter.parameter_index));
			continue;
		}
		if (syntax.specialization_arg_is_value(index)) {
			argument_ids.push_back(CanonicalTemplateArgument::makeValue(syntax.specialization_arg_value(index)));
			continue;
		}
		const ExprId expr = syntax.specialization_arg_expr(index);
		if (!expr) {
			return {{}, CanonicalTypeImportStatus::Unresolved};
		}
		argument_ids.push_back(CanonicalTemplateArgument::makeNonType(expr));
	}
	TypeId id;
	if (syntax.is_alias_template_specialization()) {
		id = table.aliasTemplateSpecialization(syntax.specialization_template_decl(), argument_ids);
	} else if (syntax.has_specialization_owner()) {
		const TypeId owner = resolvePublishedCanonicalOwner(table, syntax.specialization_owner_type_id());
		if (!isCanonicalClassTypeKind(table.node(owner).kind)) {
			return {{}, CanonicalTypeImportStatus::UnmigratedNominal};
		}
		id = table.memberTemplateSpecialization(syntax.specialization_template_decl(), owner, argument_ids);
	} else {
		id = table.templateSpecialization(syntax.specialization_template_decl(), argument_ids);
	}
	return importCanonicalShapedBase(table, syntax, context, id);
}

// Boundary-3A adapter: inspect only resolved declarator structure. Unsupported
// families stay explicit; never flatten a dependent type into a supported
// pointee. Spelling, parser state and gTypeInfo are not identity.
inline CanonicalTypeImport importCanonicalTypeImpl(CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax, CanonicalTypeImportContext context) {
	if (syntax.is_pack_expansion() || syntax.has_concept_constraint()) {
		return {{}, CanonicalTypeImportStatus::Unresolved};
	}
	// A member-pointer declarator wraps the complete callable type. Its base
	// may itself be a template specialization, a template parameter, or a
	// dependent name, so import the pointer shape before interpreting that base.
	if (syntax.has_member_class() ||
		syntax.category() == TypeCategory::MemberFunctionPointer ||
		syntax.category() == TypeCategory::MemberObjectPointer) {
		CanonicalTypeTransaction transaction(table);
		const auto imported = importCanonicalMemberPointer(table, syntax);
		if (imported.status == CanonicalTypeImportStatus::Supported) {
			transaction.commit();
		}
		return imported;
	}
	if (syntax.has_dependent_name_type()) {
		const auto base = syntax.dependent_name_type();
		const auto base_kind = table.node(base).kind;
		if (base_kind != CanonicalTypeKind::DependentName &&
			base_kind != CanonicalTypeKind::DependentTemplateMember &&
			base_kind != CanonicalTypeKind::DependentMemberAlias) {
			throw InternalError("canonical type adapter: dependent-name binding has the wrong kind");
		}
		CanonicalTypeTransaction transaction(table);
		const auto imported = importCanonicalShapedBase(table, syntax, context, base);
		if (imported.status == CanonicalTypeImportStatus::Supported) {
			transaction.commit();
		}
		return imported;
	}
	if (syntax.has_template_parameter_identity() || syntax.has_template_parameter_decl()) {
		CanonicalTypeTransaction transaction(table);
		const auto imported = importCanonicalTemplateParameter(table, syntax, context);
		if (imported.status == CanonicalTypeImportStatus::Supported) {
			transaction.commit();
		}
		return imported;
	}
	if (syntax.has_template_specialization()) {
		CanonicalTypeTransaction transaction(table);
		const auto imported = importCanonicalTemplateSpecialization(table, syntax, context);
		if (imported.status == CanonicalTypeImportStatus::Supported) {
			transaction.commit();
		}
		return imported;
	}
	if (syntax.has_function_signature() ||
		syntax.category() == TypeCategory::Function ||
		syntax.category() == TypeCategory::FunctionPointer) {
		CanonicalTypeTransaction transaction(table);
		const auto imported = importCanonicalCallable(table, syntax, context);
		if (imported.status == CanonicalTypeImportStatus::Supported) {
			transaction.commit();
		}
		return imported;
	}
	if (syntax.category() == TypeCategory::Struct || syntax.category() == TypeCategory::Enum) {
		const bool has_ordinary_array = syntax.is_array() && !syntax.has_pointee_array_declarator();
		const bool has_pointee_array = syntax.has_pointee_array_declarator();
		const bool has_array_shape = has_ordinary_array || has_pointee_array ||
			!syntax.array_dimensions().empty() || syntax.has_unsized_outer_array_dimension();
		if (has_array_shape) {
			return importCanonicalCompleteNominalArray(table, syntax, context);
		}
		CanonicalTypeTransaction transaction(table);
		const auto imported = syntax.category() == TypeCategory::Struct
			? importCanonicalRecord(table, syntax, context)
			: importCanonicalEnum(table, syntax, context);
		if (imported.status == CanonicalTypeImportStatus::Supported) {
			transaction.commit();
		}
		return imported;
	}
	CanonicalBuiltinKind builtin;
	const bool is_unsigned = syntax.qualifier() == TypeQualifier::Unsigned;
	switch (syntax.category()) {
	case TypeCategory::Void: builtin = CanonicalBuiltinKind::Void; break;
	case TypeCategory::Bool: builtin = CanonicalBuiltinKind::Bool; break;
	case TypeCategory::Char:
		builtin = is_unsigned ? CanonicalBuiltinKind::UnsignedChar :
			syntax.qualifier() == TypeQualifier::Signed ? CanonicalBuiltinKind::SignedChar : CanonicalBuiltinKind::Char;
		break;
	case TypeCategory::UnsignedChar: builtin = CanonicalBuiltinKind::UnsignedChar; break;
	case TypeCategory::WChar: builtin = CanonicalBuiltinKind::WChar; break;
	case TypeCategory::Char8: builtin = CanonicalBuiltinKind::Char8; break;
	case TypeCategory::Char16: builtin = CanonicalBuiltinKind::Char16; break;
	case TypeCategory::Char32: builtin = CanonicalBuiltinKind::Char32; break;
	case TypeCategory::Short: builtin = is_unsigned ? CanonicalBuiltinKind::UnsignedShort : CanonicalBuiltinKind::Short; break;
	case TypeCategory::UnsignedShort: builtin = CanonicalBuiltinKind::UnsignedShort; break;
	case TypeCategory::Int: builtin = is_unsigned ? CanonicalBuiltinKind::UnsignedInt : CanonicalBuiltinKind::Int; break;
	case TypeCategory::UnsignedInt: builtin = CanonicalBuiltinKind::UnsignedInt; break;
	case TypeCategory::Long: builtin = is_unsigned ? CanonicalBuiltinKind::UnsignedLong : CanonicalBuiltinKind::Long; break;
	case TypeCategory::UnsignedLong: builtin = CanonicalBuiltinKind::UnsignedLong; break;
	case TypeCategory::LongLong: builtin = is_unsigned ? CanonicalBuiltinKind::UnsignedLongLong : CanonicalBuiltinKind::LongLong; break;
	case TypeCategory::UnsignedLongLong: builtin = CanonicalBuiltinKind::UnsignedLongLong; break;
	case TypeCategory::Float: builtin = CanonicalBuiltinKind::Float; break;
	case TypeCategory::Double: builtin = CanonicalBuiltinKind::Double; break;
	case TypeCategory::LongDouble: builtin = CanonicalBuiltinKind::LongDouble; break;
	case TypeCategory::Nullptr: builtin = CanonicalBuiltinKind::Nullptr; break;
	case TypeCategory::Struct:
	case TypeCategory::Enum:
		// Handled above; keep the case for exhaustiveness diagnostics.
		return {{}, CanonicalTypeImportStatus::UnmigratedNominal};
	case TypeCategory::UserDefined:
	case TypeCategory::TypeAlias:
		return {{}, CanonicalTypeImportStatus::UnmigratedNominal};
	case TypeCategory::Auto:
	case TypeCategory::DeclTypeAuto:
	case TypeCategory::Template:
		return {{}, CanonicalTypeImportStatus::Unresolved};
	case TypeCategory::Invalid:
		return {{}, CanonicalTypeImportStatus::Invalid};
	default:
		throw InternalError("canonical type adapter: unknown type category");
	}
	const auto reference = syntax.reference_qualifier();
	if (!isValidCVQualifier(syntax.cv_qualifier()) ||
		(reference != ReferenceQualifier::None && reference != ReferenceQualifier::LValueReference &&
			reference != ReferenceQualifier::RValueReference) ||
		(builtin == CanonicalBuiltinKind::Void && !syntax.is_pointer() && syntax.is_reference())) {
		return {{}, CanonicalTypeImportStatus::Invalid};
	}
	if (syntax.has_ordered_declarator()) {
		CanonicalTypeTransaction transaction(table);
		TypeId id = table.builtin(builtin);
		id = table.qualify(id, syntax.cv_qualifier());
		CanonicalTypeImport imported = applyCanonicalOrderedDeclarator(
			table,
			id,
			syntax,
			context);
		if (imported.status == CanonicalTypeImportStatus::Supported) {
			transaction.commit();
		}
		return imported;
	}
	for (const auto& pointer : syntax.pointer_levels()) {
		if (!isValidCVQualifier(pointer.cv_qualifier)) {
			return {{}, CanonicalTypeImportStatus::Invalid};
		}
	}
	const bool has_ordinary_array = syntax.is_array() && !syntax.has_pointee_array_declarator();
	const bool has_pointee_array = syntax.has_pointee_array_declarator();
	const bool has_array_shape = has_ordinary_array || has_pointee_array ||
		!syntax.array_dimensions().empty() || syntax.has_unsized_outer_array_dimension();
	if (has_array_shape) {
		if ((!has_ordinary_array && !has_pointee_array) ||
			(syntax.has_unsized_outer_array_dimension() && !has_ordinary_array && !has_pointee_array) ||
			(has_pointee_array && syntax.pointer_levels().empty())) {
			return {{}, CanonicalTypeImportStatus::Invalid};
		}
		if (has_ordinary_array && syntax.array_dimensions().empty() &&
			!syntax.has_unsized_outer_array_dimension()) {
			return {{}, CanonicalTypeImportStatus::UnmigratedArray};
		}
		for (const size_t extent : syntax.array_dimensions()) {
			if (extent == 0) {
				return {{}, CanonicalTypeImportStatus::UnmigratedArray};
			}
		}
	}
	CanonicalTypeTransaction transaction(table);
	auto id = table.builtin(builtin);
	id = table.qualify(id, syntax.cv_qualifier());
	const CanonicalTypeImport shaped = applyCanonicalPointerArrayReference(table, id, syntax, context, has_ordinary_array, has_pointee_array);
	if (shaped.status != CanonicalTypeImportStatus::Supported) {
		return shaped;
	}
	transaction.commit();
	return shaped;
}

inline CanonicalTypeImport importCanonicalType(CanonicalTypeTable& table, const TypeSpecifierNode& syntax) {
	return importCanonicalTypeImpl(table, syntax, CanonicalTypeImportContext::Exact);
}

inline const char* canonicalTypeImportStatusName(CanonicalTypeImportStatus status) {
	switch (status) {
	case CanonicalTypeImportStatus::Supported: return "Supported";
	case CanonicalTypeImportStatus::UnmigratedArray: return "UnmigratedArray";
	case CanonicalTypeImportStatus::UnmigratedCallable: return "UnmigratedCallable";
	case CanonicalTypeImportStatus::UnmigratedNominal: return "UnmigratedNominal";
	case CanonicalTypeImportStatus::Unresolved: return "Unresolved";
	case CanonicalTypeImportStatus::Invalid: return "Invalid";
	}
	return "Unknown";
}

// Throws InternalError in a speculative parse region and on any import status other than Supported.
inline TypeId requireCanonicalShape(CanonicalTypeTable& table, const TypeSpecifierNode& syntax) {
	if (inSpeculativeParseRegion()) {
		throw InternalError("requireCanonicalShape must not be called during speculative parsing");
	}
	const CanonicalTypeImport imported = importCanonicalType(table, syntax);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		throw InternalError(std::string("requireCanonicalShape import status: ") + canonicalTypeImportStatusName(imported.status));
	}
	return imported.type;
}

// Collapses the common "import this operand, then bail unless it imported as
// Supported" preamble. Returns the imported TypeId on Supported and an empty
// result for every other status, so the caller keeps its compatibility
// fallback. Invalid is folded into that fallback: these operands are
// compiler-constructed projections where a malformed shape is not a hard error,
// and the callers deliberately recover. The caller owns the
// CanonicalTypeTransaction over `table`, so the import still rolls back with
// the caller's scope.
inline std::optional<TypeId> tryImportSupportedCanonical(
	CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax) {
	const CanonicalTypeImport imported = importCanonicalType(table, syntax);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	return imported.type;
}

// A materialized class supplies the base type. Its use site supplies the
// declarator, including the pointer in a member instantiated from Box<Leaf<T>*>.
inline std::optional<TypeId> tryImportShapedClassType(CanonicalTypeTable& table, const TypeInfo& type_info, const TypeSpecifierNode& syntax,
	CanonicalTypeImportContext context) {
	const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, type_info);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	const CanonicalTypeImport shaped = importCanonicalShapedBase(table, syntax, context, imported.type);
	if (shaped.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	return shaped.type;
}

inline std::optional<TypeId> tryImportSupportedCanonicalWithClassFallback(CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax, CanonicalTypeImportContext context) {
	if (std::optional<TypeId> imported = tryImportSupportedCanonical(table, syntax)) {
		return imported;
	}
	if (!is_struct_type(syntax.category()) || !syntax.type_index().is_valid()) {
		return std::nullopt;
	}
	const TypeInfo* type_info = tryGetTypeInfo(syntax.type_index());
	if (type_info == nullptr) {
		return std::nullopt;
	}
	return tryImportShapedClassType(table, *type_info, syntax, context);
}

// Commit declaration identity before storing a TypeId on persistent member metadata.
inline TypeId importCanonicalStructMemberType(CanonicalTypeTable& table, const TypeSpecifierNode& syntax) {
	TypeSpecifierNode bound_syntax = syntax;
	tryBindPublishedTypeEntity(bound_syntax);
	tryBindPublishedMemberClassEntity(bound_syntax);
	CanonicalTypeTransaction transaction(table);
	std::optional<TypeId> imported = tryImportSupportedCanonical(table, bound_syntax);
	if (!imported.has_value()) {
		// A materialized member template-id can reach a member declaration without a
		// syntax specialization stamp. Import the resolved TypeInfo, which composes
		// memberTemplateSpecialization(member_primary, owner, arguments) from the
		// declaration's instantiated owner facts.
		if (const TypeInfo* resolved = tryGetTypeInfo(bound_syntax.type_index());
			resolved != nullptr && resolved->isTemplateInstantiation()) {
			imported = tryImportShapedClassType(table, *resolved, bound_syntax, CanonicalTypeImportContext::Exact);
		}
	}
	if (!imported.has_value()) {
		return {};
	}
	transaction.commit();
	return *imported;
}

// Declarator bounds may be resolved separately from the source type during layout.
// Import those extents with the original qualifiers and pointer/array ordering.
template<typename ImportBase>
inline TypeId importCanonicalStructMemberShape(CanonicalTypeTable& table, const TypeSpecifierNode& syntax, bool is_array,
	bool pointee_array_declarator, std::span<const size_t> array_dimensions, const ImportBase& import_base) {
	TypeSpecifierNode normalized = syntax;
	if (normalized.has_ordered_declarator()) {
		if (array_dimensions.empty()) {
			return import_base(normalized);
		}
		if (normalized.ordered_declarator_has_legacy_projection()) {
			normalized.clear_ordered_declarator();
		} else {
			std::vector<DeclaratorComponent> components(normalized.declarator_components().begin(), normalized.declarator_components().end());
			size_t array_count = 0;
			for (const DeclaratorComponent& component : components) {
				if (component.kind == DeclaratorComponentKind::Array || component.kind == DeclaratorComponentKind::UnknownBoundArray) {
					++array_count;
				}
			}
			if (array_count == array_dimensions.size()) {
				size_t dimension_index = 0;
				for (DeclaratorComponent& component : components) {
					if (component.kind == DeclaratorComponentKind::Array || component.kind == DeclaratorComponentKind::UnknownBoundArray) {
						component.kind = DeclaratorComponentKind::Array;
						component.payload = array_dimensions[dimension_index++];
					}
				}
				normalized.set_ordered_declarator(std::move(components));
			} else if (array_count == 0 && is_array && !pointee_array_declarator) {
				// A member-pointer spine can carry the member-pointer component while
				// the array bounds remain in layout metadata. Restore the outer array
				// wrappers so the published member type is Array(MemberPointer(...)).
				std::vector<DeclaratorComponent> restored;
				restored.reserve(array_dimensions.size() + components.size());
				for (const size_t extent : array_dimensions) {
					restored.push_back(DeclaratorComponent::array(extent));
				}
				restored.insert(restored.end(), components.begin(), components.end());
				normalized.set_ordered_declarator(std::move(restored));
			}
		}
	}
	if (normalized.has_ordered_declarator()) {
		return import_base(normalized);
	}
	if (is_array && !pointee_array_declarator && !array_dimensions.empty() && normalized.has_member_class()) {
		TypeSpecifierNode base = normalized;
		base.set_array_dimensions({});
		const TypeId base_id = import_base(base);
		if (!base_id) {
			return {};
		}
		CanonicalTypeTransaction transaction(table);
		const TypeId result = addCanonicalArrayDimensions(table, base_id, array_dimensions, 0);
		transaction.commit();
		return result;
	}
	if (pointee_array_declarator) {
		normalized.set_pointee_array_declarator(true);
		normalized.set_pointee_array_dimensions(array_dimensions);
	} else if (is_array || (syntax.reference_qualifier() != ReferenceQualifier::None && !array_dimensions.empty())) {
		if (array_dimensions.empty()) {
			normalized.set_array(true, std::nullopt);
			normalized.set_unsized_outer_array_dimension(true);
		} else {
			normalized.set_array_dimensions(array_dimensions);
		}
	}
	return import_base(normalized);
}

inline TypeId importCanonicalStructMemberType(CanonicalTypeTable& table, const TypeSpecifierNode& syntax, bool is_array,
	bool pointee_array_declarator, std::span<const size_t> array_dimensions) {
	return importCanonicalStructMemberShape(table, syntax, is_array, pointee_array_declarator, array_dimensions,
		[&table](const TypeSpecifierNode& base) { return importCanonicalStructMemberType(table, base); });
}

// Trait operands share the component reshape, so a class recovered from TypeInfo keeps its array bounds.
// The previous reshape kept only cv, pointers, and a reference.
inline CanonicalTypeImport importCanonicalTypeWithClassFallback(CanonicalTypeTable& table, const TypeSpecifierNode& syntax) {
	return importCanonicalNominalComponent(table, syntax, CanonicalTypeImportContext::Exact);
}

inline CanonicalTypeImport importCanonicalStructuralTraitOperand(CanonicalTypeTable& table, const TypeSpecifierNode& syntax) {
	if (syntax.has_member_class() && !syntax.has_member_class_entity() && !syntax.has_member_class_type_id()) {
		TypeSpecifierNode bound_syntax = syntax;
		tryBindPublishedMemberClassEntity(bound_syntax);
		if (bound_syntax.has_member_class_entity() || bound_syntax.has_member_class_type_id()) {
			return importCanonicalTypeWithClassFallback(table, bound_syntax);
		}
	}
	return importCanonicalTypeWithClassFallback(table, syntax);
}

inline CanonicalTypeImport importCanonicalTemplateTypeArgumentDirect(
	CanonicalTypeTable& table,
	const TypeInfo::TemplateArgInfo& argument) {
	if (argument.is_value || argument.is_pack ||
		argument.is_template_template_arg) {
		return {{}, CanonicalTypeImportStatus::Unresolved};
	}
	const std::optional<TypeSpecifierNode> argument_type =
		makeTypeSpecifierFromTemplateArgInfo(argument, Token{});
	if (!argument_type.has_value()) {
		return {{}, CanonicalTypeImportStatus::Unresolved};
	}
	return importCanonicalType(table, *argument_type);
}

// A deferred alias specialization is keyed by its alias declaration and its
// concrete type arguments. Non-type, template-template, and dependent arguments
// stay unresolved instead of inventing a canonical identity from a spelling.
inline std::optional<TypeId> importCanonicalAliasTemplateSpecialization(CanonicalTypeTable& table, TemplateDeclId alias_decl,
	std::span<const TypeInfo::TemplateArgInfo> arguments) {
	if (!alias_decl) return std::nullopt;
	std::vector<CanonicalTemplateArgument> mixed;
	mixed.reserve(arguments.size());
	for (const TypeInfo::TemplateArgInfo& argument : arguments) {
		const CanonicalTypeImport imported = importCanonicalTemplateTypeArgumentDirect(table, argument);
		if (imported.status != CanonicalTypeImportStatus::Supported || table.hasDependentTypeComponents(imported.type)) {
			return std::nullopt;
		}
		mixed.push_back(CanonicalTemplateArgument::makeType(imported.type));
	}
	return table.aliasTemplateSpecialization(alias_decl, mixed);
}

inline std::optional<TypeId> tryImportCanonicalIntegralValue(CanonicalTypeTable& table, TypeIndex value_type, int64_t converted_value) {
	const TypeCategory category = value_type.category();
	if (!is_integer_type(category) && category != TypeCategory::Bool && category != TypeCategory::Enum) {
		return std::nullopt;
	}
	TypeSpecifierNode syntax(value_type, 0, Token{}, CVQualifier::None, ReferenceQualifier::None);
	tryBindPublishedTypeEntity(syntax);
	const CanonicalTypeImport imported = importCanonicalType(table, syntax);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	return table.integralValue(imported.type, static_cast<uint64_t>(converted_value));
}

// Scalar field identity retains the declared type. Enum representation comes
// from its published layout, independent of legacy member storage metadata.
// A bit-field narrows that representation to its published width before the
// signed sign-extension or unsigned truncation is folded into the value.
inline std::optional<TypeId> tryImportCanonicalStructuralScalar(CanonicalTypeTable& table, TypeId field_type, uint64_t bits,
	size_t storage_size, std::optional<uint8_t> bit_width) {
	CanonicalTypeNode representation = table.node(field_type);
	if (representation.kind == CanonicalTypeKind::Enum) {
		const EntityId entity = table.enumEntity(field_type);
		if (!table.hasEnumLayout(entity)) {
			return std::nullopt;
		}
		const CanonicalEnumLayout layout = table.enumLayout(entity);
		representation = table.node(layout.underlying_type);
		storage_size = layout.size_bytes;
	}
	if (representation.kind != CanonicalTypeKind::Builtin || representation.builtin < CanonicalBuiltinKind::Bool ||
		representation.builtin > CanonicalBuiltinKind::UnsignedLongLong || storage_size == 0 || storage_size > sizeof(uint64_t)) {
		return std::nullopt;
	}
	if (bit_width.has_value() && (*bit_width == 0 || *bit_width > 64 || *bit_width > storage_size * 8)) {
		return std::nullopt;
	}
	const auto category = canonicalBuiltinToTypeCategory(representation.builtin);
	if (!category.has_value()) {
		return std::nullopt;
	}
	const int converted_width = bit_width.has_value() ? static_cast<int>(*bit_width) : static_cast<int>(storage_size * 8);
	const uint64_t converted_bits = normalizeIntegralImmediateValue(bits, *category, converted_width);
	return table.integralValue(field_type, converted_bits);
}

// Floating structural fields retain their declared Float/Double type and exact
// representation. Long double needs a wider representation than the evaluator
// carries today, so it fails closed instead of aliasing through double bits.
inline std::optional<TypeId> tryImportCanonicalStructuralFloating(CanonicalTypeTable& table, TypeId field_type, uint64_t bits, size_t storage_size) {
	const CanonicalTypeNode representation = table.node(field_type);
	if (representation.kind != CanonicalTypeKind::Builtin) {
		return std::nullopt;
	}
	if (representation.builtin == CanonicalBuiltinKind::Float) {
		if (storage_size != sizeof(float) || bits > UINT32_MAX) {
			return std::nullopt;
		}
	} else if (representation.builtin == CanonicalBuiltinKind::Double) {
		if (storage_size != sizeof(double)) {
			return std::nullopt;
		}
	} else {
		return std::nullopt;
	}
	return table.floatingValue(field_type, bits);
}

inline std::optional<FunctionSignature> canonicalFunctionSignatureFromTarget(const FunctionDeclarationNode& target) {
	if (!target.entity_id() || target.is_member_function() || target.is_template_pattern() || target.is_deleted() || target.has_noexcept_expression()) {
		return std::nullopt;
	}
	TypeSpecifierNode return_type = target.decl_node().type_specifier_node();
	tryBindPublishedTypeEntity(return_type);
	FunctionSignature signature;
	signature.setReturnType(makeFunctionTypeFromSpecifier(return_type));
	OverloadVector<FunctionType, 4> parameters;
	for (const ASTNode& parameter : target.parameter_nodes()) {
		if (!parameter.is<DeclarationNode>()) return std::nullopt;
		TypeSpecifierNode parameter_type = parameter.as<DeclarationNode>().type_specifier_node();
		tryBindPublishedTypeEntity(parameter_type);
		parameters.push_back(makeFunctionTypeFromSpecifier(parameter_type));
	}
	signature.setParameterTypes(std::move(parameters));
	signature.calling_convention = target.calling_convention();
	signature.linkage = target.linkage();
	signature.is_variadic = target.is_variadic();
	signature.is_noexcept = target.is_noexcept();
	return signature;
}

inline std::optional<TypeId> tryImportCanonicalTargetFunctionType(CanonicalTypeTable& table, const FunctionDeclarationNode& target) {
	const std::optional<FunctionSignature> signature = canonicalFunctionSignatureFromTarget(target);
	if (!signature.has_value()) {
		return std::nullopt;
	}
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport imported = importCanonicalFunctionSignature(table, *signature, TypeId{});
	if (imported.status != CanonicalTypeImportStatus::Supported || table.hasDependentTypeComponents(imported.type)) {
		return std::nullopt;
	}
	transaction.commit();
	return imported.type;
}

// Address selection supplies the actual declaration. No lookup by spelling or
// ABI symbol may manufacture the target's semantic identity at this boundary.
inline std::optional<TypeId> tryImportCanonicalFunctionPointerValue(CanonicalTypeTable& table, TypeId pointer_type,
	const FunctionDeclarationNode& target) {
	if (!target.entity_id() || target.is_member_function() || target.is_template_pattern() || target.is_deleted() || target.has_noexcept_expression()) {
		return std::nullopt;
	}
	const CanonicalTypeNode pointer = table.node(pointer_type);
	if (pointer.kind != CanonicalTypeKind::Pointer || table.node(pointer.child).kind != CanonicalTypeKind::Function) return std::nullopt;
	const std::optional<FunctionSignature> signature = canonicalFunctionSignatureFromTarget(target);
	if (!signature.has_value()) {
		return std::nullopt;
	}
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport imported = importCanonicalFunctionSignature(table, *signature, TypeId{});
	if (imported.status != CanonicalTypeImportStatus::Supported || table.hasDependentTypeComponents(imported.type) ||
		!isCanonicalFunctionPointerTargetCompatible(table.node(imported.type), table.node(pointer.child))) {
		return std::nullopt;
	}
	const TypeId value = table.functionPointerValue(pointer_type, target.entity_id(), imported.type);
	transaction.commit();
	return value;
}

inline std::optional<TypeId> tryImportCanonicalStructuralNullPointer(CanonicalTypeTable& table, TypeId field_type) {
	const CanonicalTypeKind kind = table.node(field_type).kind;
	if (kind != CanonicalTypeKind::Pointer && kind != CanonicalTypeKind::MemberObjectPointer && kind != CanonicalTypeKind::MemberFunctionPointer) {
		return std::nullopt;
	}
	return table.nullPointerValue(field_type);
}

// Pattern records provide member names and declaration ordinals for a
// specialization owner; the specialization TypeId remains the value identity.
// The pattern declaration pointer verifies the recovered record, so its spelling
// is only a lookup key, never the identity.
inline const StructTypeInfo* tryResolveCanonicalMemberPointerOwnerRecord(CanonicalTypeTable& table, TypeId owner) {
	const CanonicalTypeNode owner_node = table.node(owner);
	if (owner_node.kind == CanonicalTypeKind::Record) {
		const TypeInfo* owner_info = tryFindTypeInfoByEntityId(table.recordEntity(owner));
		return owner_info != nullptr ? owner_info->getStructInfo() : nullptr;
	}
	if (owner_node.kind == CanonicalTypeKind::NestedRecord) {
		const TypeInfo* pattern_info = tryFindTypeInfoByEntityId(table.nestedRecordEntity(owner));
		return pattern_info != nullptr ? pattern_info->getStructInfo() : nullptr;
	}
	if (owner_node.kind != CanonicalTypeKind::TemplateSpecialization) {
		return nullptr;
	}
	const TemplateDeclId primary = unpackTemplateSpecializationDecl(owner_node.array_extent);
	const std::optional<ASTNode> pattern = requireFrontendContext().templateDecls().primaryClassTemplatePattern(primary);
	if (!pattern.has_value() || !pattern->is<TemplateClassDeclarationNode>()) {
		return nullptr;
	}
	const StructDeclarationNode& declaration = pattern->as<TemplateClassDeclarationNode>().class_decl_node();
	const TypeInfo* owner_info = findTypeByName(declaration.name());
	const StructTypeInfo* owner_record = owner_info != nullptr ? owner_info->getStructInfo() : nullptr;
	return owner_record != nullptr && owner_record->declaration_node == &declaration ? owner_record : nullptr;
}

struct CanonicalLookupClass {
	TypeId type;
	const StructTypeInfo* record;
};

// Enqueue the canonical non-virtual bases of one lookup class. Virtual and
// deferred bases, unsupported imports, and non-record canonical owners fail
// closed so member lookup never invents an identity.
inline bool appendCanonicalBaseLookupClasses(CanonicalTypeTable& table, const CanonicalLookupClass& current,
	InlineVector<CanonicalLookupClass, FlashCpp::InlineVectorSpillFamily::ClassLayout, 4>& pending) {
	for (const BaseClassSpecifier& base : current.record->base_classes) {
		if (base.is_virtual || base.is_deferred) {
			return false;
		}
		const TypeInfo* base_info = tryGetTypeInfo(base.type_index);
		const StructTypeInfo* base_record = base_info != nullptr ? base_info->getStructInfo() : nullptr;
		if (base_info == nullptr || base_record == nullptr) {
			return false;
		}
		const CanonicalTypeImport imported_base = importCanonicalClassTypeInfo(table, *base_info);
		if (imported_base.status != CanonicalTypeImportStatus::Supported || table.node(imported_base.type).kind != CanonicalTypeKind::Record) {
			return false;
		}
		pending.push_back({imported_base.type, base_record});
	}
	return true;
}

inline std::optional<TypeId> tryImportCanonicalStructuralMemberObjectPointer(CanonicalTypeTable& table, TypeId field_type,
	StringHandle member_name) {
	const CanonicalTypeNode type = table.node(field_type);
	if (type.kind != CanonicalTypeKind::MemberObjectPointer || !member_name.isValid()) {
		return std::nullopt;
	}
	const TypeId owner{static_cast<uint32_t>(type.array_extent)};
	const StructTypeInfo* owner_record = tryResolveCanonicalMemberPointerOwnerRecord(table, owner);
	if (owner_record == nullptr) {
		return std::nullopt;
	}
	InlineVector<CanonicalLookupClass, FlashCpp::InlineVectorSpillFamily::ClassLayout, 4> pending;
	pending.push_back({owner, owner_record});
	TypeIdSet visited;
	std::optional<TypeId> declaring_class;
	uint16_t declaring_ordinal = 0;
	while (!pending.empty()) {
		const CanonicalLookupClass current = pending.back();
		pending.pop_back();
		if (!visited.insert(current.type)) {
			continue;
		}
		const StructMember* member = current.record->findMember(member_name);
		if (member != nullptr) {
			if (member->bitfield_width.has_value() || member->isUnnamedOrZeroWidthBitfield()) {
				return std::nullopt;
			}
			const size_t ordinal = static_cast<size_t>(member - current.record->members.data());
			if (declaring_class.has_value() || ordinal > UINT16_MAX) {
				return std::nullopt;
			}
			declaring_class = current.type;
			declaring_ordinal = static_cast<uint16_t>(ordinal);
			continue;
		}
		if (!appendCanonicalBaseLookupClasses(table, current, pending)) {
			return std::nullopt;
		}
	}
	if (!declaring_class.has_value()) {
		return std::nullopt;
	}
	if (!table.hasRecordFieldSchema(*declaring_class)) {
		return std::nullopt;
	}
	return table.memberObjectPointerValue(field_type, *declaring_class, declaring_ordinal);
}

// The schema preserves the verified declaration-record ordinal. Only canonical
// substitution of the owner's published arguments makes a pattern signature concrete.
inline TypeId tryImportCanonicalMemberFunctionSignature(CanonicalTypeTable& table, const StructMemberFunction& function, TemplateDeclId environment,
	std::span<const CanonicalTemplateArgument> arguments) {
	if (function.is_constructor || function.is_destructor || !function.function_decl.is<FunctionDeclarationNode>()) return {};
	const FunctionDeclarationNode& declaration = function.function_decl.as<FunctionDeclarationNode>();
	if (declaration.is_static() || declaration.is_deleted() || declaration.is_template_pattern() || declaration.has_noexcept_expression()) return {};
	CanonicalTypeTransaction transaction(table);
	TypeSpecifierNode return_type = declaration.decl_node().type_specifier_node();
	tryBindPublishedTypeEntity(return_type);
	FunctionSignature signature;
	signature.setReturnType(makeFunctionTypeFromSpecifier(return_type));
	OverloadVector<FunctionType, 4> parameter_types;
	for (const ASTNode& parameter_node : declaration.parameter_nodes()) {
		if (!parameter_node.is<DeclarationNode>()) return {};
		TypeSpecifierNode parameter_type = parameter_node.as<DeclarationNode>().type_specifier_node();
		tryBindPublishedTypeEntity(parameter_type);
		parameter_types.push_back(makeFunctionTypeFromSpecifier(parameter_type));
	}
	signature.setParameterTypes(std::move(parameter_types));
	signature.calling_convention = declaration.calling_convention();
	signature.is_variadic = declaration.is_variadic();
	signature.is_const = function.is_const();
	signature.is_volatile = function.is_volatile();
	signature.function_reference_qualifier = function.ref_qualifier;
	signature.is_noexcept = declaration.is_noexcept();
	const CanonicalTypeImport imported = importCanonicalFunctionSignature(table, signature, TypeId{});
	if (imported.status != CanonicalTypeImportStatus::Supported) return {};
	const TypeId concrete = environment ? table.substitute(imported.type, environment, arguments) : imported.type;
	if (table.hasDependentTypeComponents(concrete)) return {};
	transaction.commit();
	return concrete;
}

inline bool tryPublishCanonicalMemberFunctionSignatures(CanonicalTypeTable& table, TypeId owner, const StructTypeInfo& record) {
	if (!record.layout_is_complete || tryResolveCanonicalMemberPointerOwnerRecord(table, owner) != &record ||
		record.declaration_node == nullptr || record.declaration_node->is_forward_declaration() || record.member_functions.size() > UINT16_MAX ||
		table.hasDependentTypeComponents(owner)) {
		return false;
	}
	if (table.hasMemberFunctionSignatures(owner)) return table.memberFunctionSignatureCount(owner) == record.member_functions.size();
	CanonicalTypeTransaction transaction(table);
	TemplateDeclId environment;
	std::vector<CanonicalTemplateArgument> arguments;
	TypeId environment_owner = owner;
	while (table.node(environment_owner).kind == CanonicalTypeKind::NestedRecord) environment_owner = table.nestedRecordOwner(environment_owner);
	if (table.node(environment_owner).kind == CanonicalTypeKind::TemplateSpecialization) {
		environment = table.templateSpecializationDecl(environment_owner);
		for (TypeId link = table.templateSpecializationArguments(environment_owner); link; link = table.templateArgumentNext(link)) {
			switch (table.templateArgumentKind(link)) {
			case CanonicalTemplateArgKind::Type:
				arguments.push_back(CanonicalTemplateArgument::makeType(table.templateArgumentType(link)));
				break;
			case CanonicalTemplateArgKind::NonType:
				arguments.push_back(CanonicalTemplateArgument::makeNonType(table.templateArgumentExpr(link)));
				break;
			case CanonicalTemplateArgKind::Value:
				arguments.push_back(CanonicalTemplateArgument::makeValue(table.templateArgumentValue(link)));
				break;
			case CanonicalTemplateArgKind::Template:
				arguments.push_back(CanonicalTemplateArgument::makeTemplate(table.templateArgumentTemplate(link),
					table.templateArgumentTemplateOwner(link)));
				break;
			case CanonicalTemplateArgKind::DependentTemplate:
				return false;
			}
		}
	}
	std::vector<TypeId> signatures;
	signatures.reserve(record.member_functions.size());
	std::vector<CanonicalMemberFunctionSpec> functions;
	functions.reserve(record.member_functions.size());
	for (size_t function_index = 0; function_index < record.member_functions.size(); ++function_index) {
		const StructMemberFunction& function = record.member_functions[function_index];
		signatures.push_back(tryImportCanonicalMemberFunctionSignature(table, function, environment, arguments));
		if (function.is_constructor || function.is_destructor) {
			continue;
		}
		CanonicalMemberFunctionSpec spec;
		spec.signature = signatures.back();
		spec.ordinal = static_cast<uint16_t>(function_index);
		if (function.access != AccessSpecifier::Public) {
			spec.flags = spec.flags | CanonicalMemberFunctionFlags::NonPublic;
		}
		if (function.is_explicit) {
			spec.flags = spec.flags | CanonicalMemberFunctionFlags::Explicit;
		}
		if (function.is_virtual) {
			spec.flags = spec.flags | CanonicalMemberFunctionFlags::Virtual;
		}
		if (function.is_pure_virtual) {
			spec.flags = spec.flags | CanonicalMemberFunctionFlags::PureVirtual;
		}
		if (function.is_override) {
			spec.flags = spec.flags | CanonicalMemberFunctionFlags::Override;
		}
		if (function.is_final) {
			spec.flags = spec.flags | CanonicalMemberFunctionFlags::Final;
		}
		if (function.is_conversion_operator()) {
			spec.flags = spec.flags | CanonicalMemberFunctionFlags::ConversionOperator;
			const FunctionDeclarationNode* declaration = function.function_decl.get_if<FunctionDeclarationNode>();
			if (declaration != nullptr) {
				const TypeSpecifierNode& return_type = declaration->decl_node().type_specifier_node();
				TypeSpecifierNode canonical_return_type = return_type;
				tryBindPublishedTypeEntity(canonical_return_type);
				const CanonicalTypeImport return_type_import = importCanonicalTypeWithClassFallback(table, canonical_return_type);
				if (return_type_import.status == CanonicalTypeImportStatus::Supported) {
					spec.flags = spec.flags | CanonicalMemberFunctionFlags::ConversionTarget;
					spec.conversion_target = return_type_import.type;
				}
			}
		}
		if (const FunctionDeclarationNode* declaration = function.function_decl.get_if<FunctionDeclarationNode>()) {
			if (declaration->is_static()) {
				spec.flags = spec.flags | CanonicalMemberFunctionFlags::Static;
			}
			if (declaration->is_constexpr()) {
				spec.flags = spec.flags | CanonicalMemberFunctionFlags::Constexpr;
			}
			if (declaration->is_variadic()) {
				spec.flags = spec.flags | CanonicalMemberFunctionFlags::Variadic;
			}
			if (declaration->is_deleted()) {
				spec.flags = spec.flags | CanonicalMemberFunctionFlags::Deleted;
			}
			if (declaration->is_explicitly_defaulted()) {
				spec.flags = spec.flags | CanonicalMemberFunctionFlags::Defaulted;
			}
		}
		spec.operator_kind = static_cast<uint8_t>(function.operator_kind);
		spec.cv_qualifier = function.cv_qualifier;
		spec.ref_qualifier = function.ref_qualifier;
		if (spec.operator_kind == 0 && !function.is_conversion_operator()) {
			spec.name = function.getName().view();
		}
		functions.push_back(spec);
	}
	table.publishMemberFunctionSignatures(owner, signatures);
	table.publishMemberFunctionSchema(owner, functions);
	transaction.commit();
	return true;
}

inline std::optional<TypeId> tryImportCanonicalStructuralMemberFunctionPointer(CanonicalTypeTable& table, TypeId field_type,
	StringHandle member_name) {
	const CanonicalTypeNode type = table.node(field_type);
	if (type.kind != CanonicalTypeKind::MemberFunctionPointer || !member_name.isValid()) {
		return std::nullopt;
	}
	const TypeId owner{static_cast<uint32_t>(type.array_extent)};
	const StructTypeInfo* owner_record = tryResolveCanonicalMemberPointerOwnerRecord(table, owner);
	if (owner_record == nullptr) {
		return std::nullopt;
	}
	const TypeId expected_signature = type.child;
	InlineVector<CanonicalLookupClass, FlashCpp::InlineVectorSpillFamily::ClassLayout, 4> pending;
	pending.push_back({owner, owner_record});
	TypeIdSet visited;
	std::optional<TypeId> declaring_class;
	uint16_t declaring_ordinal = 0;
	while (!pending.empty()) {
		const CanonicalLookupClass current = pending.back();
		pending.pop_back();
		if (!visited.insert(current.type)) {
			continue;
		}
		if (!tryPublishCanonicalMemberFunctionSignatures(table, current.type, *current.record)) return std::nullopt;
		const bool has_name = table.hasMemberFunctionName(current.type, member_name.view());
		const std::optional<uint16_t> matched_ordinal =
			has_name ? table.tryFindMemberFunctionByNameAndSignature(current.type, member_name.view(), expected_signature) : std::nullopt;
		if (has_name) {
			if (!matched_ordinal.has_value() || declaring_class.has_value()) {
				return std::nullopt;
			}
			declaring_class = current.type;
			declaring_ordinal = *matched_ordinal;
			continue;
		}
		if (!appendCanonicalBaseLookupClasses(table, current, pending)) {
			return std::nullopt;
		}
	}
	if (!declaring_class.has_value()) {
		return std::nullopt;
	}
	return table.memberFunctionPointerValue(field_type, *declaring_class, declaring_ordinal);
}

inline std::optional<TypeId> tryImportCanonicalMemberPointerValue(CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax, StringHandle member_name) {
	const CanonicalTypeImport imported = importCanonicalType(table, syntax);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	const CanonicalTypeKind kind = table.node(imported.type).kind;
	if (kind == CanonicalTypeKind::MemberObjectPointer) {
		return tryImportCanonicalStructuralMemberObjectPointer(table, imported.type, member_name);
	}
	if (kind == CanonicalTypeKind::MemberFunctionPointer) {
		return tryImportCanonicalStructuralMemberFunctionPointer(table, imported.type, member_name);
	}
	return std::nullopt;
}

// A non-null pointer identity is the published target EntityId plus, for an
// object pointer, a bounded element offset. Structural members already have the
// canonical declared field type; a template argument publishes only the source
// value type, which names the pointee for an object pointer and is not used for
// a function pointer because its target signature is published separately.
// Both import paths reach this payload guard through the identity wrapper below,
// so a missing target or an out-of-range offset cannot be accepted on one path
// and deferred on the other.
inline std::optional<TypeId> tryImportCanonicalPointerIdentityPayload(CanonicalTypeTable& table,
	FlashCpp::NonTypeValueIdentityKind kind, EntityId target, int64_t offset, TypeId canonical_function_type,
	TypeIndex value_type_index, std::optional<TypeId> field_type) {
	if (kind == FlashCpp::NonTypeValueIdentityKind::FunctionPointer) {
		if (!target || !canonical_function_type) {
			return std::nullopt;
		}
		const CanonicalTypeNode function = table.node(canonical_function_type);
		if (function.kind != CanonicalTypeKind::Function) {
			return std::nullopt;
		}
		TypeId pointer_type{};
		if (field_type.has_value()) {
			pointer_type = *field_type;
			if (!pointer_type) {
				return std::nullopt;
			}
			const CanonicalTypeNode pointer = table.node(pointer_type);
			if (pointer.kind != CanonicalTypeKind::Pointer ||
				!isCanonicalFunctionPointerTargetCompatible(function, table.node(pointer.child))) {
				return std::nullopt;
			}
		} else {
			pointer_type = table.pointer(canonical_function_type);
		}
		return table.functionPointerValue(pointer_type, target, canonical_function_type);
	}
	if (kind != FlashCpp::NonTypeValueIdentityKind::ObjectPointer || !target ||
		offset < std::numeric_limits<int32_t>::min() || offset > std::numeric_limits<int32_t>::max()) {
		return std::nullopt;
	}
	TypeId pointer_type{};
	if (field_type.has_value()) {
		pointer_type = *field_type;
	} else {
		const CanonicalTypeImport projected = importCanonicalFunctionComponentFromProjection(
			table, value_type_index, 1, ReferenceQualifier::None, CanonicalTypeImportContext::Exact);
		if (projected.status != CanonicalTypeImportStatus::Supported) {
			return std::nullopt;
		}
		pointer_type = projected.type;
	}
	if (!pointer_type || table.node(pointer_type).kind != CanonicalTypeKind::Pointer) {
		return std::nullopt;
	}
	return table.objectPointerValue(pointer_type, target, offset);
}

inline std::optional<TypeId> tryImportClassScalarValue(CanonicalTypeTable& table, const TypeInfo::TemplateArgInfo& argument) {
	// Only the binder knows the parameter destination. A stored zero could
	// represent an integer or a null pointer, even with a valid type index.
	return table.resolveValue(argument.class_value_binding);
}

inline std::optional<TypeId> tryImportCanonicalPointerIdentityValue(CanonicalTypeTable& table,
	const FlashCpp::NonTypeValueIdentity& value, std::optional<TypeId> field_type) {
	return tryImportCanonicalPointerIdentityPayload(table, value.kind, value.object_target, value.pointer_offset,
		value.canonical_function_type, value.value_type_index, field_type);
}

inline std::optional<TypeId> tryImportCanonicalStructuralFieldValue(CanonicalTypeTable& table, TypeId field_type,
	const FlashCpp::NonTypeValueIdentity& value, size_t storage_size, std::optional<uint8_t> bit_width) {
	if (value.is_dependent) {
		return std::nullopt;
	}
	if (value.kind == FlashCpp::NonTypeValueIdentityKind::ObjectPointer ||
		value.kind == FlashCpp::NonTypeValueIdentityKind::FunctionPointer) {
		return tryImportCanonicalPointerIdentityValue(table, value, std::optional<TypeId>{field_type});
	}
	if (value.kind == FlashCpp::NonTypeValueIdentityKind::Integral) {
		return tryImportCanonicalStructuralScalar(table, field_type, static_cast<uint64_t>(value.value), storage_size, bit_width);
	}
	if (value.kind == FlashCpp::NonTypeValueIdentityKind::Floating && !bit_width.has_value()) {
		return tryImportCanonicalStructuralFloating(table, field_type, static_cast<uint64_t>(value.value), storage_size);
	}
	if (value.kind == FlashCpp::NonTypeValueIdentityKind::Nullptr) {
		const CanonicalTypeNode field_node = table.node(field_type);
		if (field_node.kind == CanonicalTypeKind::Builtin && field_node.builtin == CanonicalBuiltinKind::Nullptr) {
			return table.nullptrValue(field_type);
		}
		return tryImportCanonicalStructuralNullPointer(table, field_type);
	}
	if (value.kind == FlashCpp::NonTypeValueIdentityKind::MemberPointer && value.isNullMemberPointer()) {
		return tryImportCanonicalStructuralNullPointer(table, field_type);
	}
	if (value.kind == FlashCpp::NonTypeValueIdentityKind::MemberPointer && value.member_name.isValid()) {
		const CanonicalTypeKind field_kind = table.node(field_type).kind;
		if (field_kind == CanonicalTypeKind::MemberObjectPointer) {
			return tryImportCanonicalStructuralMemberObjectPointer(table, field_type, value.member_name);
		}
		if (field_kind == CanonicalTypeKind::MemberFunctionPointer) {
			return tryImportCanonicalStructuralMemberFunctionPointer(table, field_type, value.member_name);
		}
	}
	return std::nullopt;
}

inline std::optional<size_t> canonicalScalarStorageSize(CanonicalTypeTable& table, TypeId type) {
	const CanonicalTypeNode node = table.node(type);
	if (node.kind == CanonicalTypeKind::Pointer || node.kind == CanonicalTypeKind::MemberObjectPointer ||
		node.kind == CanonicalTypeKind::MemberFunctionPointer) {
		const SizeInBits bits{get_type_size_bits(TypeCategory::FunctionPointer)};
		if (!bits.is_set() || bits.value % 8 != 0) {
			return std::nullopt;
		}
		return toSizeT(toBytesExact(bits));
	}
	if (node.kind == CanonicalTypeKind::Enum) {
		const EntityId entity = table.enumEntity(type);
		if (!table.hasEnumLayout(entity)) {
			return std::nullopt;
		}
		return static_cast<size_t>(table.enumLayout(entity).size_bytes);
	}
	if (node.kind != CanonicalTypeKind::Builtin) {
		return std::nullopt;
	}
	const auto category = canonicalBuiltinToTypeCategory(node.builtin);
	if (!category.has_value()) {
		return std::nullopt;
	}
	const SizeInBits bits{get_type_size_bits(*category)};
	if (!bits.is_set() || bits.value % 8 != 0) {
		return std::nullopt;
	}
	return toSizeT(toBytesExact(bits));
}

// The evaluator's payload is an input bridge only. Identity uses canonical class
// types and ordered base/member values. Frames and completed subobjects live on
// worklists; logical value nesting does not add native importer call frames.
inline std::optional<TypeId> tryImportCanonicalStructuralValue(CanonicalTypeTable& table, const FlashCpp::StructuralClassValue* value) {
	struct Frame {
		const FlashCpp::StructuralClassValue* source;
		const StructTypeInfo* record;
		TypeId type;
		uint32_t next;
		uint32_t begin;
		uint32_t source_member;
		uint16_t union_first_variant;
		uint16_t union_active_variant;
		bool wraps_union;
	};
	static_assert(sizeof(Frame) == 40);
	std::vector<Frame> pending;
	std::vector<TypeId> subobjects;
	// An active declared class cannot contain itself by value. This detects
	// malformed bridge cycles without making payload addresses semantic keys.
	std::unordered_set<uint32_t> active_classes;
	const auto unqualified = [&](TypeId type) {
		CanonicalTypeNode node = table.node(type);
		while (node.kind == CanonicalTypeKind::Qualified) {
			type = node.child;
			node = table.node(type);
		}
		return type;
	};
	const auto enqueue_record = [&](const FlashCpp::StructuralClassValue* source, TypeId expected) {
		if (source == nullptr || source->is_array) {
			return false;
		}
		const TypeInfo* info = tryGetTypeInfo(source->type_index);
		const StructTypeInfo* record = info != nullptr ? info->getStructInfo() : nullptr;
		if (record == nullptr || record->has_deferred_base_classes ||
			source->members.size() > record->members.size() || record->base_classes.size() != source->base_values.size() ||
			(record->is_union && !record->base_classes.empty())) {
			return false;
		}
		if (source->base_values.size() > UINT32_MAX || source->members.size() > UINT32_MAX - source->base_values.size() ||
			subobjects.size() > UINT32_MAX) {
			throw InternalError("canonical value importer: subobject count exceeds worklist capacity");
		}
		const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, *info);
		if (imported.status != CanonicalTypeImportStatus::Supported) return false;
		const CanonicalTypeKind imported_kind = table.node(imported.type).kind;
		if (!isCanonicalClassTypeKind(imported_kind) || (expected && imported.type != expected)) {
			return false;
		}
		if (!record->base_classes.empty() && (!table.hasClassBaseSchema(imported.type) ||
			table.classBaseCount(imported.type) != record->base_classes.size())) {
			return false;
		}
		if (!active_classes.insert(imported.type.value).second) {
			return false;
		}
		pending.push_back({source, record, imported.type, 0, static_cast<uint32_t>(subobjects.size()), 0,
			0, FlashCpp::kNoStructuralUnionActiveVariant, false});
		return true;
	};
	const auto enqueue_array = [&](const FlashCpp::StructuralClassValue* source, TypeId expected) {
		if (source == nullptr || !source->is_array || !source->base_values.empty()) {
			return false;
		}
		const TypeId array_type = unqualified(expected);
		const CanonicalTypeNode array = table.node(array_type);
		if (array.kind != CanonicalTypeKind::Array ||
			!hasCanonicalTypeNodeFlag(array.flags, CanonicalTypeNodeFlags::KnownArrayBound) ||
			array.array_extent == 0 || array.array_extent > UINT32_MAX ||
			source->members.size() != static_cast<size_t>(array.array_extent) || subobjects.size() > UINT32_MAX) {
			return false;
		}
		pending.push_back({source, nullptr, array_type, 0, static_cast<uint32_t>(subobjects.size()), 0,
			0, FlashCpp::kNoStructuralUnionActiveVariant, false});
		return true;
	};
	const auto import_member_value = [&](TypeId owner_type,
		const StructMember& field, size_t member_index, const FlashCpp::StructuralClassValueMember& member,
		bool wrap_union, uint16_t union_first_variant, uint16_t union_active_variant) -> bool {
		if (!field.canonical_type_id) {
			return false;
		}
		TypeId field_type = field.canonical_type_id;
		size_t scalar_storage_size = field.size;
		std::optional<uint8_t> bit_width;
		if (field.bitfield_width.has_value()) {
			if (!table.hasRecordFieldSchema(owner_type)) return false;
			const CanonicalRecordMember published = table.recordMemberAt(owner_type, member_index);
			if (!hasCanonicalRecordMemberFlag(published.flags, CanonicalRecordMemberFlags::Bitfield) || published.bit_width == 0 ||
				*field.bitfield_width != published.bit_width || !published.type) {
				return false;
			}
			field_type = published.type;
			scalar_storage_size = published.size_bytes;
			bit_width = published.bit_width;
		} else if (field.is_array) {
			if (!table.hasRecordSubobjectTypes(owner_type) || member_index >= table.recordSubobjectMemberCount(owner_type)) {
				return false;
			}
			field_type = table.recordSubobjectMemberAt(owner_type, member_index);
			if (!field_type) {
				return false;
			}
		}
		field_type = unqualified(field_type);
		if (field.is_array) {
			if (member.nested_value == nullptr || !member.nested_value->is_array || !enqueue_array(member.nested_value, field_type)) {
				return false;
			}
			if (wrap_union) {
				Frame& child = pending.back();
				child.wraps_union = true;
				child.union_first_variant = union_first_variant;
				child.union_active_variant = union_active_variant;
			}
			return true;
		}
		if (member.nested_value != nullptr) {
			if (bit_width.has_value() || !enqueue_record(member.nested_value, field_type)) {
				return false;
			}
			if (wrap_union) {
				Frame& child = pending.back();
				child.wraps_union = true;
				child.union_first_variant = union_first_variant;
				child.union_active_variant = union_active_variant;
			}
			return true;
		}
		const auto scalar = tryImportCanonicalStructuralFieldValue(table, field_type, member.scalar_value, scalar_storage_size, bit_width);
		if (!scalar.has_value()) {
			return false;
		}
		TypeId imported = *scalar;
		if (wrap_union) {
			imported = table.structuralUnionValue(owner_type, union_first_variant, union_active_variant, imported);
		}
		subobjects.push_back(imported);
		return true;
	};
	if (value == nullptr || value->is_array || !enqueue_record(value, TypeId{})) {
		return std::nullopt;
	}
	while (!pending.empty()) {
		Frame& frame = pending.back();
		const bool is_array = frame.record == nullptr;
		const size_t base_count = is_array ? 0 : frame.source->base_values.size();
		const size_t total = is_array ? static_cast<size_t>(table.node(frame.type).array_extent)
			: base_count + frame.record->members.size();
		if (frame.next == total) {
			if (is_array) {
				if (frame.source->members.size() != total) {
					return std::nullopt;
				}
			} else if (frame.source_member != frame.source->members.size()) {
				return std::nullopt;
			}
			const std::span<const TypeId> values = std::span<const TypeId>(subobjects).subspan(frame.begin);
			TypeId completed;
			if (is_array) {
				completed = table.structuralArrayValue(frame.type, values);
			} else if (frame.record->is_union) {
				// The single union-group step already produced the StructuralUnionValue.
				if (values.size() != 1) {
					return std::nullopt;
				}
				completed = values.front();
			} else {
				completed = table.structuralValue(frame.type, values, static_cast<uint32_t>(base_count));
			}
			const bool wraps_union = frame.wraps_union;
			const uint16_t union_first_variant = frame.union_first_variant;
			const uint16_t union_active_variant = frame.union_active_variant;
			subobjects.resize(frame.begin);
			if (!is_array) {
				active_classes.erase(frame.type.value);
			}
			pending.pop_back();
			if (wraps_union) {
				if (pending.empty() || pending.back().record == nullptr) {
					return std::nullopt;
				}
				completed = table.structuralUnionValue(pending.back().type, union_first_variant, union_active_variant, completed);
			}
			if (pending.empty()) {
				return completed;
			}
			subobjects.push_back(completed);
			continue;
		}
		if (is_array) {
			const size_t element_index = frame.next++;
			if (element_index >= frame.source->members.size()) {
				return std::nullopt;
			}
			const FlashCpp::StructuralClassValueMember& element = frame.source->members[element_index];
			const TypeId expected = unqualified(table.node(frame.type).child);
			const CanonicalTypeNode expected_node = table.node(expected);
			if (element.nested_value != nullptr) {
				if (element.nested_value->is_array) {
					if (expected_node.kind != CanonicalTypeKind::Array || !enqueue_array(element.nested_value, expected)) {
						return std::nullopt;
					}
				} else if (!enqueue_record(element.nested_value, expected)) {
					return std::nullopt;
				}
				continue;
			}
			const CanonicalTypeKind expected_kind = expected_node.kind;
			if (expected_kind != CanonicalTypeKind::Builtin && expected_kind != CanonicalTypeKind::Enum &&
				expected_kind != CanonicalTypeKind::Pointer && expected_kind != CanonicalTypeKind::MemberObjectPointer &&
				expected_kind != CanonicalTypeKind::MemberFunctionPointer) {
				return std::nullopt;
			}
			const std::optional<size_t> storage_size = canonicalScalarStorageSize(table, expected);
			if (!storage_size.has_value()) {
				return std::nullopt;
			}
			const auto scalar = tryImportCanonicalStructuralFieldValue(table, expected, element.scalar_value, *storage_size, std::nullopt);
			if (!scalar.has_value()) {
				return std::nullopt;
			}
			subobjects.push_back(*scalar);
			continue;
		}
		const size_t index = frame.next;
		if (index < base_count) {
			frame.next = static_cast<uint32_t>(index + 1);
			const BaseClassSpecifier& base = frame.record->base_classes[index];
			const TypeId expected = table.classBaseAt(frame.type, index).type;
			const FlashCpp::StructuralClassValue* source = frame.source->base_values[index];
			if (base.is_virtual || base.is_deferred || !enqueue_record(source, expected)) {
				return std::nullopt;
			}
			continue;
		}
		const size_t member_index = index - base_count;
		const StructMember& field = frame.record->members[member_index];
		const bool needs_union_schema = frame.record->is_union || field.anonymous_union_group_index.has_value();
		if (needs_union_schema) {
			if (!table.hasRecordFieldSchema(frame.type)) return std::nullopt;
			const CanonicalRecordMember group_start_member = table.recordMemberAt(frame.type, member_index);
			if (!hasCanonicalRecordMemberFlag(group_start_member.flags, CanonicalRecordMemberFlags::UnionGroupStart)) {
				return std::nullopt;
			}
			size_t group_last = member_index;
			while (!hasCanonicalRecordMemberFlag(table.recordMemberAt(frame.type, group_last).flags, CanonicalRecordMemberFlags::UnionGroupEnd)) {
				++group_last;
				if (group_last >= frame.record->members.size()) {
					return std::nullopt;
				}
			}
			if (member_index > UINT16_MAX || group_last > UINT16_MAX) {
				return std::nullopt;
			}
			const FlashCpp::StructuralUnionSelection* selection = nullptr;
			for (const FlashCpp::StructuralUnionSelection& candidate : frame.source->union_selections) {
				if (candidate.first_variant != member_index) {
					continue;
				}
				if (selection != nullptr) {
					return std::nullopt;
				}
				selection = &candidate;
			}
			if (selection == nullptr ||
				(selection->hasActiveVariant() &&
					(selection->active_variant < member_index || selection->active_variant > group_last))) {
				return std::nullopt;
			}
			const StructTypeInfo* record = frame.record;
			const TypeId owner_type = frame.type;
			frame.next = static_cast<uint32_t>(base_count + group_last + 1);
			if (!selection->hasActiveVariant()) {
				subobjects.push_back(table.structuralUnionValue(owner_type,
					static_cast<uint16_t>(member_index), std::nullopt, TypeId{}));
				continue;
			}
			const size_t active_index = selection->active_variant;
			const StructMember& active_field = record->members[active_index];
			if (frame.source_member >= frame.source->members.size()) {
				return std::nullopt;
			}
			const FlashCpp::StructuralClassValueMember& active_member = frame.source->members[frame.source_member];
			if (active_member.name != active_field.getName()) {
				return std::nullopt;
			}
			++frame.source_member;
			if (!import_member_value(owner_type, active_field, active_index, active_member,
				true, static_cast<uint16_t>(member_index), static_cast<uint16_t>(active_index))) {
				return std::nullopt;
			}
			continue;
		}
		frame.next = static_cast<uint32_t>(index + 1);
		if (field.isUnnamedOrZeroWidthBitfield()) {
			continue;
		}
		if (frame.source_member >= frame.source->members.size()) {
			return std::nullopt;
		}
		const FlashCpp::StructuralClassValueMember& member = frame.source->members[frame.source_member++];
		if (member.name != field.getName()) {
			return std::nullopt;
		}
		if (!import_member_value(frame.type, field, member_index, member,
			false, 0, FlashCpp::kNoStructuralUnionActiveVariant)) {
			return std::nullopt;
		}
	}
	throw InternalError("canonical value importer: worklist ended without a result");
}

inline std::optional<TypeId> tryImportCanonicalTemplateArgInfoValue(CanonicalTypeTable& table, const TypeInfo::TemplateArgInfo& argument) {
	if (argument.nttp_kind == FlashCpp::NonTypeValueIdentityKind::StructuralClass) {
		return tryImportCanonicalStructuralValue(table, argument.structural_value);
	}
	return tryImportClassScalarValue(table, argument);
}

inline std::optional<TypeId> tryImportCanonicalValue(CanonicalTypeTable& table, const FlashCpp::NonTypeValueIdentity& value) {
	if (value.is_dependent) {
		return std::nullopt;
	}
	if (value.kind == FlashCpp::NonTypeValueIdentityKind::Integral) {
		return tryImportCanonicalIntegralValue(table, value.value_type_index, value.value);
	}
	if (value.kind == FlashCpp::NonTypeValueIdentityKind::ObjectPointer ||
		value.kind == FlashCpp::NonTypeValueIdentityKind::FunctionPointer) {
		return tryImportCanonicalPointerIdentityValue(table, value, std::nullopt);
	}
	if (value.kind == FlashCpp::NonTypeValueIdentityKind::StructuralClass) {
		return tryImportCanonicalStructuralValue(table, value.structural_value);
	}
	return std::nullopt;
}

inline CanonicalTypeImport shapeCanonicalTemplateTypeArgument(
	CanonicalTypeTable& table,
	const TypeInfo::TemplateArgInfo& argument,
	TypeId base) {
	const std::optional<TypeSpecifierNode> argument_type =
		makeTypeSpecifierFromTemplateArgInfo(argument, Token{});
	if (!argument_type.has_value()) {
		return {{}, CanonicalTypeImportStatus::Unresolved};
	}
	return importCanonicalShapedBase(
		table,
		*argument_type,
		CanonicalTypeImportContext::Exact,
		base);
}

inline CanonicalTypeImport importCanonicalClassSource(CanonicalTypeTable& table, const TypeInfo* root_type_info,
	const StructDeclarationNode* root_declaration) {
	if ((root_type_info == nullptr) == (root_declaration == nullptr)) {
		throw InternalError("canonical type adapter: class source must have one root");
	}
	struct PendingClassImport {
		const StructDeclarationNode* declaration;
		TemplateDeclId specialization_owner;
		EntityId nested_entity;
		const TypeInfo* alias_source = nullptr;
		const TypeSpecifierNode* alias_syntax = nullptr;
		size_t next_argument = 0;
		size_t waiting_argument = std::numeric_limits<size_t>::max();
		std::vector<CanonicalTemplateArgument> arguments;
		// Implicit instantiations keep pattern bindings in outer_template_args for
		// substitution. The specialization's canonical arguments are the published
		// primary arguments on the TypeInfo.
		TemplateArgInfoVector published_arguments;
		bool use_published_arguments = false;
		// Direct member class templates compose the instantiated enclosing class
		// with the member's own arguments. The owner is imported before the member
		// argument list so object identity never depends on import order.
		TypeId member_owner_specialization{};
		TemplateDeclId member_owner_template{};
		TemplateArgInfoVector member_owner_arguments;
		bool is_member_template = false;
		bool waiting_for_member_owner = false;
	};

	CanonicalTypeTransaction transaction(table);
	std::vector<PendingClassImport> worklist;
	std::unordered_set<const void*> active_sources;
	// Split a member template's combined source arguments into the instantiated
	// enclosing class and the member's own arguments. The enclosing class may
	// itself be a member template, so callers apply this recursively to each
	// owner before importing the member argument chain.
	const auto configure_member_template_identity = [&](PendingClassImport& pending, const StructDeclarationNode& declaration,
		TemplateDeclId specialization_owner,
		const TemplateArgInfoVector& combined_arguments, std::optional<size_t> actual_member_argument_count) -> std::optional<CanonicalTypeImport> {
		const std::optional<OwnerId> owner = requireFrontendContext().templateDecls().primaryClassTemplateOwner(specialization_owner);
		if (declaration.enclosing_class() != nullptr && !owner.has_value()) {
			return CanonicalTypeImport{{}, CanonicalTypeImportStatus::UnmigratedNominal};
		}
		if (!owner.has_value() || !isTemplateOwnedOwnerId(*owner)) {
			return std::nullopt;
		}
		pending.member_owner_template = templateDeclFromOwnerId(*owner);
		const std::optional<ASTNode> member_pattern = requireFrontendContext().templateDecls().primaryClassTemplatePattern(specialization_owner);
		if (!member_pattern.has_value() || !member_pattern->is<TemplateClassDeclarationNode>()) {
			return CanonicalTypeImport{{}, CanonicalTypeImportStatus::UnmigratedNominal};
		}
		const TemplateParameterVector& member_parameters = member_pattern->as<TemplateClassDeclarationNode>().template_parameters();
		size_t member_parameter_count = member_parameters.size();
		if (std::ranges::any_of(member_parameters, [](const TemplateParameterNode& parameter) { return parameter.is_variadic(); })) {
			if (!actual_member_argument_count.has_value()) return CanonicalTypeImport{{}, CanonicalTypeImportStatus::UnmigratedNominal};
			member_parameter_count = *actual_member_argument_count;
		}
		if (combined_arguments.size() < member_parameter_count) {
			return CanonicalTypeImport{{}, CanonicalTypeImportStatus::UnmigratedNominal};
		}
		const size_t owner_argument_count = combined_arguments.size() - member_parameter_count;
		pending.member_owner_arguments.assign(combined_arguments.begin(), combined_arguments.begin() + owner_argument_count);
		pending.published_arguments.assign(combined_arguments.begin() + owner_argument_count, combined_arguments.end());
		pending.use_published_arguments = true;
		pending.is_member_template = true;
		return std::nullopt;
	};
	const auto enqueue_source = [&](const TypeInfo* type_info, const StructDeclarationNode* declaration) -> std::optional<CanonicalTypeImport> {
		if (type_info != nullptr) {
			if (const TypeSpecifierNode* alias_type = type_info->aliasTypeSpecifier()) {
				const CanonicalTypeImport direct_import = importCanonicalType(table, *alias_type);
				if (direct_import.status != CanonicalTypeImportStatus::UnmigratedNominal) return direct_import;
				if (!active_sources.insert(type_info).second) return CanonicalTypeImport{{}, CanonicalTypeImportStatus::Unresolved};
				PendingClassImport pending{};
				pending.alias_source = type_info;
				pending.alias_syntax = alias_type;
				worklist.push_back(std::move(pending));
				return std::nullopt;
			}
			const StructTypeInfo* struct_info = type_info->getStructInfo();
			if (struct_info == nullptr || struct_info->declaration_node == nullptr) {
				return CanonicalTypeImport{{}, CanonicalTypeImportStatus::UnmigratedNominal};
			}
			declaration = struct_info->declaration_node;
		}

		if (const TypeId alias_target = declaration->published_deferred_alias_target()) {
			return CanonicalTypeImport{alias_target, CanonicalTypeImportStatus::Supported};
		}
		const StructDeclarationNode* pattern = declaration->injected_class_pattern_declaration();
		TemplateDeclId specialization_owner{};
		EntityId nested_entity{};
		if (pattern != nullptr && pattern->has_entity_id() && !pattern->has_template_decl_id()) {
			if (declaration->enclosing_class() == nullptr) {
				return CanonicalTypeImport{{}, CanonicalTypeImportStatus::UnmigratedNominal};
			}
			nested_entity = pattern->entity_id();
		} else if (pattern != nullptr && pattern->has_template_decl_id()) {
			specialization_owner = pattern->template_decl_id();
		} else if (declaration->has_canonical_specialization_owner()) {
			// An explicit (full) specialization carries the primary's template identity
			// directly, so its canonical type is the same TemplateSpecialization an
			// implicit instantiation would produce.
			specialization_owner = declaration->canonical_specialization_owner_template_decl_id();
		} else {
			if (declaration->has_entity_id()) {
				return CanonicalTypeImport{
					table.record(declaration->entity_id()),
					CanonicalTypeImportStatus::Supported};
			}
			return CanonicalTypeImport{{}, CanonicalTypeImportStatus::UnmigratedNominal};
		}
		if (!active_sources.insert(declaration).second) {
			return CanonicalTypeImport{{}, CanonicalTypeImportStatus::Unresolved};
		}
		PendingClassImport pending{};
		pending.declaration = declaration;
		pending.specialization_owner = specialization_owner;
		pending.nested_entity = nested_entity;
		const bool pattern_owns_template = pattern != nullptr && pattern->has_template_decl_id();
		if (pattern_owns_template) {
			if (const auto failure = configure_member_template_identity(
				pending, *declaration, specialization_owner, declaration->outer_template_args(),
				type_info != nullptr ? std::optional<size_t>{type_info->templateArgs().size()} : std::nullopt)) {
				return *failure;
			}
		}
		if (!pattern_owns_template && declaration->has_canonical_specialization_owner() &&
			type_info != nullptr && type_info->baseTemplateName().isValid()) {
			const TemplateDeclId member_specialization_owner = declaration->canonical_specialization_owner_template_decl_id();
			const std::optional<OwnerId> owner = requireFrontendContext().templateDecls().primaryClassTemplateOwner(member_specialization_owner);
			if (owner.has_value() && isTemplateOwnedOwnerId(*owner)) {
				// A direct member instantiation keeps the enclosing owner arguments
				// at the head of its substitution environment and its own template-id
				// arguments on the TypeInfo. A selected partial may list fewer
				// parameters than the member primary, so the materializer records the
				// owner prefix instead of letting the primary parameter count infer it.
				const TemplateArgInfoVector& effective_arguments = declaration->outer_template_args();
				const TemplateArgInfoVector& member_arguments = type_info->templateArgs();
				size_t owner_argument_count = 0;
				if (declaration->has_canonical_member_owner_argument_count()) {
					owner_argument_count = declaration->canonical_member_owner_argument_count();
				} else if (effective_arguments.size() >= member_arguments.size()) {
					owner_argument_count = effective_arguments.size() - member_arguments.size();
				} else {
					return CanonicalTypeImport{{}, CanonicalTypeImportStatus::UnmigratedNominal};
				}
				if (effective_arguments.size() < owner_argument_count) {
					return CanonicalTypeImport{{}, CanonicalTypeImportStatus::UnmigratedNominal};
				}
				TemplateArgInfoVector combined_arguments;
				combined_arguments.reserve(owner_argument_count + member_arguments.size());
				for (size_t index = 0; index < owner_argument_count; ++index) {
					combined_arguments.push_back(effective_arguments[index]);
				}
				for (const TypeInfo::TemplateArgInfo& member_argument : member_arguments) {
					combined_arguments.push_back(member_argument);
				}
				if (const auto failure = configure_member_template_identity(
					pending, *declaration, member_specialization_owner, combined_arguments, member_arguments.size())) {
					return *failure;
				}
			} else {
				pending.published_arguments = type_info->templateArgs();
				pending.use_published_arguments = true;
			}
		}
		if (!nested_entity) {
			pending.arguments.reserve(pending.use_published_arguments ? pending.published_arguments.size() : declaration->outer_template_args().size());
		}
		worklist.push_back(std::move(pending));
		return std::nullopt;
	};
	const auto enqueue_enclosing_class_source = [&](const StructDeclarationNode& owner) -> std::optional<CanonicalTypeImport> {
		const StructDeclarationNode* owner_pattern = owner.injected_class_pattern_declaration();
		// A selected partial stores deduced pattern bindings, not the primary's
		// actual arguments. Recover its published specialization TypeInfo instead
		// of importing the partial declaration as a standalone class.
		if (owner_pattern != nullptr && !owner_pattern->has_template_decl_id() && owner.has_canonical_specialization_owner()) {
			const TypeInfo* owner_info = findTypeByName(owner.name());
			const StructTypeInfo* owner_record = owner_info != nullptr ? owner_info->getStructInfo() : nullptr;
			if (owner_record == nullptr || owner_record->declaration_node != &owner) {
				return CanonicalTypeImport{{}, CanonicalTypeImportStatus::UnmigratedNominal};
			}
			return enqueue_source(owner_info, &owner);
		}
		return enqueue_source(nullptr, &owner);
	};
	const auto specialization_arguments = [](const PendingClassImport& pending) -> const TemplateArgInfoVector& {
		return pending.use_published_arguments ? pending.published_arguments : pending.declaration->outer_template_args();
	};

	std::optional<CanonicalTypeImport> completed = enqueue_source(root_type_info, root_declaration);
	if (completed.has_value()) {
		if (completed->status == CanonicalTypeImportStatus::Supported) {
			transaction.commit();
		}
		return *completed;
	}

	while (true) {
		if (completed.has_value()) {
			if (worklist.empty()) {
				if (completed->status == CanonicalTypeImportStatus::Supported) {
					transaction.commit();
				}
				return *completed;
			}
			PendingClassImport& parent = worklist.back();
			if (completed->status != CanonicalTypeImportStatus::Supported) return *completed;
			if (parent.alias_syntax != nullptr) {
				const CanonicalTypeImport shaped = importCanonicalShapedBase(table, *parent.alias_syntax, CanonicalTypeImportContext::Exact, completed->type);
				active_sources.erase(parent.alias_source);
				worklist.pop_back();
				completed = shaped;
				continue;
			}
			if (parent.nested_entity) {
				const CanonicalTypeKind owner_kind = table.node(completed->type).kind;
				if (owner_kind != CanonicalTypeKind::TemplateSpecialization && owner_kind != CanonicalTypeKind::NestedRecord) {
					return CanonicalTypeImport{{}, CanonicalTypeImportStatus::UnmigratedNominal};
				}
				const TypeId nested = table.nestedRecord(completed->type, parent.nested_entity);
				active_sources.erase(parent.declaration);
				worklist.pop_back();
				completed = CanonicalTypeImport{nested, CanonicalTypeImportStatus::Supported};
				continue;
			}
			if (parent.waiting_for_member_owner) {
				if (completed->status != CanonicalTypeImportStatus::Supported) return *completed;
				if (!isCanonicalClassTypeKind(table.node(completed->type).kind)) {
					return CanonicalTypeImport{{}, CanonicalTypeImportStatus::UnmigratedNominal};
				}
				parent.member_owner_specialization = resolvePublishedCanonicalOwner(table, completed->type);
				parent.waiting_for_member_owner = false;
				completed.reset();
				continue;
			}
			if (parent.waiting_argument == std::numeric_limits<size_t>::max()) {
				throw InternalError("canonical type adapter: class import result has no parent");
			}
			const TypeInfo::TemplateArgInfo& argument = specialization_arguments(parent)[parent.waiting_argument];
			const CanonicalTypeImport imported_argument = shapeCanonicalTemplateTypeArgument(table, argument, completed->type);
			if (imported_argument.status != CanonicalTypeImportStatus::Supported) {
				return imported_argument;
			}
			parent.arguments.push_back(CanonicalTemplateArgument::makeType(imported_argument.type));
			parent.next_argument = parent.waiting_argument + 1;
			parent.waiting_argument = std::numeric_limits<size_t>::max();
			completed.reset();
			continue;
		}

		if (worklist.empty()) {
			throw InternalError("canonical type adapter: class import worklist ended early");
		}
		PendingClassImport& current = worklist.back();
		if (current.alias_syntax != nullptr) {
			const TypeInfo* target = tryGetTypeInfo(current.alias_syntax->type_index());
			if (target == nullptr) return CanonicalTypeImport{{}, CanonicalTypeImportStatus::UnmigratedNominal};
			completed = enqueue_source(target, nullptr);
			continue;
		}
		if (current.nested_entity) {
			const StructDeclarationNode* owner = current.declaration->enclosing_class();
			if (owner == nullptr) {
				return CanonicalTypeImport{{}, CanonicalTypeImportStatus::UnmigratedNominal};
			}
			completed = enqueue_enclosing_class_source(*owner);
			continue;
		}
		if (current.is_member_template && !current.member_owner_specialization) {
			if (current.member_owner_template) {
				const std::optional<ASTNode> owner_pattern = requireFrontendContext().templateDecls().primaryClassTemplatePattern(current.member_owner_template);
				if (!owner_pattern.has_value() || !owner_pattern->is<TemplateClassDeclarationNode>()) {
					return CanonicalTypeImport{{}, CanonicalTypeImportStatus::UnmigratedNominal};
				}
				const StructDeclarationNode& owner_declaration = owner_pattern->as<TemplateClassDeclarationNode>().class_decl_node();
				PendingClassImport owner_pending{};
				owner_pending.declaration = &owner_declaration;
				owner_pending.specialization_owner = current.member_owner_template;
				owner_pending.published_arguments = current.member_owner_arguments;
				owner_pending.use_published_arguments = true;
				if (const auto failure = configure_member_template_identity(
					owner_pending, owner_declaration, current.member_owner_template, current.member_owner_arguments, std::nullopt)) {
					return *failure;
				}
				owner_pending.arguments.reserve(specialization_arguments(owner_pending).size());
				current.waiting_for_member_owner = true;
				worklist.push_back(std::move(owner_pending));
				continue;
			}
			throw InternalError("canonical type adapter: member template has no semantic owner");
		}
		const TemplateArgInfoVector& source_arguments = specialization_arguments(current);
		if (current.next_argument < source_arguments.size()) {
			const TypeInfo::TemplateArgInfo& argument = source_arguments[current.next_argument];
			if (argument.is_value && !argument.is_pack && !argument.dependent_name.isValid() && !argument.dependent_expr().has_value()) {
				const auto value_id = tryImportCanonicalTemplateArgInfoValue(table, argument);
				if (value_id.has_value()) {
					current.arguments.push_back(CanonicalTemplateArgument::makeValue(*value_id));
					++current.next_argument;
					continue;
				}
			}
			// Dependent and unsupported arguments retain opaque source identity.
			if (argument.is_value && argument.nttp_expr) {
				current.arguments.push_back(CanonicalTemplateArgument::makeNonType(argument.nttp_expr));
				++current.next_argument;
				continue;
			}
			const CanonicalTypeImport direct_import = importCanonicalTemplateTypeArgumentDirect(table, argument);
			if (direct_import.status == CanonicalTypeImportStatus::Supported) {
				current.arguments.push_back(CanonicalTemplateArgument::makeType(direct_import.type));
				++current.next_argument;
				continue;
			}
			if (!argument.type_index.is_valid()) {
				return direct_import;
			}
			const TypeInfo* argument_type_info = tryGetTypeInfo(argument.type_index);
			if (argument_type_info == nullptr ||
				(argument_type_info->getStructInfo() == nullptr &&
					argument_type_info->aliasTypeSpecifier() == nullptr)) {
				return direct_import;
			}
			current.waiting_argument = current.next_argument;
			completed = enqueue_source(argument_type_info, nullptr);
			if (completed.has_value() &&
				completed->status != CanonicalTypeImportStatus::Supported) {
				return *completed;
			}
			continue;
		}

		const TypeId specialization = current.member_owner_specialization
			? table.memberTemplateSpecialization(current.specialization_owner, current.member_owner_specialization, current.arguments)
			: table.templateSpecialization(current.specialization_owner, current.arguments);
		active_sources.erase(current.declaration);
		worklist.pop_back();
		completed = CanonicalTypeImport{specialization, CanonicalTypeImportStatus::Supported};
	}
}

inline TemplateDeclId publishedClassTemplatePrimary(const TypeInfo& info) {
	const StructTypeInfo* const record = info.getStructInfo();
	if (record == nullptr || record->declaration_node == nullptr) {
		return TemplateDeclId{};
	}
	const StructDeclarationNode& declaration = *record->declaration_node;
	if (const StructDeclarationNode* const pattern = declaration.injected_class_pattern_declaration();
		pattern != nullptr && pattern->has_template_decl_id()) {
		return pattern->template_decl_id();
	}
	if (declaration.has_canonical_specialization_owner()) {
		return declaration.canonical_specialization_owner_template_decl_id();
	}
	return TemplateDeclId{};
}

// Use-time owner resolution: a dependent or in-flight class-template owner has
// no declaration node yet, so it publishes its resolved primary on the
// TypeInfo when the dependent placeholder is stamped. A completed owner keeps
// the declaration-node publication. Both are declaration identities; neither a
// generated `$hash` label nor an unqualified spelling is consulted here.
inline TemplateDeclId publishedOwnerClassTemplatePrimary(const TypeInfo& info) {
	if (const TemplateDeclId published = info.publishedClassTemplatePrimary()) {
		return published;
	}
	return publishedClassTemplatePrimary(info);
}

// Resolve a member class-template primary inherited from a base specialization
// through published declaration identity. The base's published primary
// TemplateDeclId supplies the enclosing OwnerId; the member name is only an
// interned lookup key inside that owner. No unqualified base spelling, generated
// `$hash` label, AST address or flattened TypeIndex takes part in the decision.
// A base that cannot publish a primary fails closed.
inline std::optional<TemplateDeclId> publishedInheritedMemberClassTemplate(const TemplateDeclTable& decls, const TypeInfo& base, StringHandle member_name) {
	const TemplateDeclId base_primary = publishedOwnerClassTemplatePrimary(base);
	if (!base_primary) {
		return std::nullopt;
	}
	return decls.findPrimaryClassTemplate(ownerIdFromTemplateDecl(base_primary), member_name);
}

// Explicit primary for a stamp site that resolved a declaration.
inline TemplateDeclId publishedPrimaryId(const TemplateClassDeclarationNode* primary) {
	return primary != nullptr && primary->has_template_decl_id() ? primary->template_decl_id() : TemplateDeclId{};
}
inline TemplateDeclId publishedPrimaryId(const TemplateAliasNode* alias) {
	return alias != nullptr && alias->has_template_decl_id() ? alias->template_decl_id() : TemplateDeclId{};
}
inline TemplateDeclId publishedPrimaryId(const ASTNode* node) {
	if (node == nullptr) {
		return TemplateDeclId{};
	}
	if (node->is<TemplateClassDeclarationNode>()) {
		return publishedPrimaryId(&node->as<TemplateClassDeclarationNode>());
	}
	if (node->is<TemplateAliasNode>()) {
		return publishedPrimaryId(&node->as<TemplateAliasNode>());
	}
	return TemplateDeclId{};
}
inline TemplateDeclId publishedPrimaryId(const std::optional<ASTNode>& node) {
	return node.has_value() ? publishedPrimaryId(&*node) : TemplateDeclId{};
}

// Compose a class-template specialization identity from published declaration
// identities and shallow argument identities. Unlike importCanonicalClassTypeInfo
// this never imports layouts and never walks a nested argument's class source:
// an argument that is itself a specialization is composed from its own primary
// TemplateDeclId on a bounded worklist. Shapes without published declaration
// identity, unsupported values, packs, and dependent arguments fail closed.
inline std::optional<TypeId> tryImportShallowSpecializationIdentity(CanonicalTypeTable& table, const TypeInfo& root) {
	struct Frame {
		const TypeInfo* info;
		TemplateDeclId primary;
		size_t next_argument;
		TemplateVector<CanonicalTemplateArgument, 4> arguments;
	};
	const TemplateDeclId root_primary = publishedClassTemplatePrimary(root);
	if (!root_primary || !root.isTemplateInstantiation() || root.templateArgs().empty()) {
		return std::nullopt;
	}
	CanonicalTypeTransaction transaction(table);
	std::vector<Frame> worklist;
	worklist.push_back({&root, root_primary, 0, {}});
	while (!worklist.empty()) {
		Frame& frame = worklist.back();
		const TypeInfo::TemplateArgInfoVector& arguments = frame.info->templateArgs();
		if (frame.next_argument < arguments.size()) {
			const TypeInfo::TemplateArgInfo& argument = arguments[frame.next_argument++];
			if (argument.is_pack || argument.is_template_template_arg || argument.dependent_name.isValid() ||
				argument.dependent_expr().has_value()) {
				return std::nullopt;
			}
			if (argument.is_value) {
				// Never use the integral placeholder for an address. The full import
				// of a parameter type must compose the same target and offset.
				const auto value = tryImportClassScalarValue(table, argument);
				if (!value.has_value()) {
					return std::nullopt;
				}
				frame.arguments.push_back(CanonicalTemplateArgument::makeValue(*value));
				continue;
			}
			if (argument.ordered_declarator.empty() && argument.pointer_cv_qualifiers.size() > argument.pointer_depth) {
				return std::nullopt;
			}
			const TypeInfo* const argument_info = tryGetTypeInfo(argument.type_index);
			if (argument_info != nullptr) {
				const TemplateDeclId argument_primary = publishedClassTemplatePrimary(*argument_info);
				if (argument_primary && argument_info->isTemplateInstantiation() && !argument_info->templateArgs().empty()) {
					worklist.push_back({argument_info, argument_primary, 0, {}});
					continue;
				}
			}
			std::optional<TypeSpecifierNode> syntax = makeTypeSpecifierFromTemplateArgInfo(argument, Token{});
			if (!syntax.has_value()) {
				return std::nullopt;
			}
			tryBindPublishedTypeEntity(*syntax);
			const CanonicalTypeImport imported = importCanonicalType(table, *syntax);
			if (imported.status != CanonicalTypeImportStatus::Supported || table.hasDependentTypeComponents(imported.type)) {
				return std::nullopt;
			}
			frame.arguments.push_back(CanonicalTemplateArgument::makeType(imported.type));
			continue;
		}
		const TypeId completed = table.templateSpecialization(frame.primary, frame.arguments);
		worklist.pop_back();
		if (worklist.empty()) {
			transaction.commit();
			return completed;
		}
		// The child supplies the base type. Its enclosing argument owns the
		// declarator, so Box<Leaf<T>*> must apply the pointer after Leaf<T>.
		Frame& parent = worklist.back();
		const auto& argument = parent.info->templateArgs()[parent.next_argument - 1];
		const CanonicalTypeImport shaped = shapeCanonicalTemplateTypeArgument(table, argument, completed);
		if (shaped.status != CanonicalTypeImportStatus::Supported) {
			return std::nullopt;
		}
		parent.arguments.push_back(CanonicalTemplateArgument::makeType(shaped.type));
	}
	throw InternalError("canonical type adapter: shallow specialization worklist ended early");
}

inline CanonicalTypeImport importCanonicalClassDeclaration(
	CanonicalTypeTable& table,
	const StructDeclarationNode& declaration) {
	return importCanonicalClassSource(table, nullptr, &declaration);
}

// Resolve a derived-to-virtual-base adjustment through the published class
// TypeIds. The returned value is the runtime table index from the derived
// class's finalized ABI schema. Empty means either endpoint cannot be imported
// canonically or the target is not a published virtual base.
inline std::optional<uint32_t> tryFindPublishedVirtualBaseIndex(
	CanonicalTypeTable& table,
	const TypeInfo& derived_type_info,
	const TypeInfo& base_type_info) {
	const CanonicalTypeImport derived_import = importCanonicalClassTypeInfo(table, derived_type_info);
	const CanonicalTypeImport base_import = importCanonicalClassTypeInfo(table, base_type_info);
	if (derived_import.status != CanonicalTypeImportStatus::Supported ||
		base_import.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	return table.findVirtualBaseIndex(derived_import.type, base_import.type);
}

inline std::optional<uint32_t> tryFindPublishedVirtualBaseIndex(CanonicalTypeTable& table, TypeIndex derived_type_index, TypeIndex base_type_index) {
	const TypeInfo* derived_type_info = tryGetTypeInfo(derived_type_index);
	const TypeInfo* base_type_info = tryGetTypeInfo(base_type_index);
	if (derived_type_info == nullptr || base_type_info == nullptr) {
		return std::nullopt;
	}
	return tryFindPublishedVirtualBaseIndex(table, *derived_type_info, *base_type_info);
}

inline const StructTypeInfo* canonicalClassStructInfoFromTypeInfo(
	const TypeInfo& type_info) {
	const TypeInfo* current = &type_info;
	TypeIndexSet visited_type_indices;
	while (current != nullptr) {
		if (const StructTypeInfo* struct_info = current->getStructInfo();
			struct_info != nullptr) {
			return struct_info;
		}
		const TypeSpecifierNode* alias_type = current->aliasTypeSpecifier();
		if (alias_type == nullptr || !alias_type->type_index().is_valid() ||
			!visited_type_indices.insert(alias_type->type_index())) {
			return nullptr;
		}
		current = tryGetTypeInfo(alias_type->type_index());
	}
	return nullptr;
}

inline bool tryPublishCanonicalRecordProperties(
	CanonicalTypeTable& table,
	TypeId type,
	const StructTypeInfo& struct_info) {
	if (!type || !struct_info.hasCompleteObjectLayout() ||
		structHasReachableDeferredSubobject(struct_info)) {
		return false;
	}
	const CanonicalTypeKind kind = table.node(type).kind;
	if (!isCanonicalClassTypeKind(kind)) {
		return false;
	}
	const std::vector<CanonicalRecordMemberFacts> member_facts = computeCanonicalRecordMemberFacts(table, struct_info);
	const bool can_publish_member_facts = kind == CanonicalTypeKind::Record
		? (table.recordEntity(type) && table.hasRecordLayout(table.recordEntity(type))) : table.hasRecordSubobjectTypes(type);
	if (can_publish_member_facts) {
		table.publishRecordMemberProperties(type, member_facts);
	}
	const CanonicalRecordFacts facts = computeCanonicalRecordFacts(table, struct_info, member_facts);
	table.publishRecordProperties(type, facts);
	return true;
}

inline bool tryPublishCanonicalRecordSubobjectTypes(CanonicalTypeTable& table, TypeId type, const StructTypeInfo& struct_info) {
	std::vector<TypeId> member_types;
	member_types.reserve(struct_info.members.size());
	for (const StructMember& member : struct_info.members) {
		if (!member.canonical_type_id) {
			return false;
		}
		member_types.push_back(member.canonical_type_id);
	}
	table.publishRecordSubobjectTypes(type, member_types);
	return true;
}

// [class.copy.ctor]/[class.copy.assign]: a constructor is a copy/move constructor
// only when its first parameter is a reference to the class itself. The single
// authoritative shape check compares published canonical type identities: alias,
// qualified and renamed spellings resolve to the same EntityId/TypeId, while
// StringHandle values and source spelling stay lookup/diagnostics-only. top-level
// cv on the referent is ignored (const/volatile/const volatile are all allowed);
// pointer and array shapes are not references to the owner and are rejected.
// Every parameter after the first must have a default argument ([class.copy.ctor]/1),
// so the caller passes the minimum required argument count explicitly; there is
// no default value that could hide a forgotten propagation.
inline DeletedConstructorFlags deletedSpecialKindFromCanonicalParameter(CanonicalTypeTable& table, TypeId parameter, TypeId owner,
	size_t minimum_parameter_count) {
	if (!owner || !parameter || minimum_parameter_count != 1) {
		return DeletedConstructorFlags::None;
	}
	const CanonicalTypeNode node = table.node(parameter);
	if ((node.kind != CanonicalTypeKind::LValueReference && node.kind != CanonicalTypeKind::RValueReference) ||
		!node.child || table.withoutTopLevelQualifiers(node.child) != owner) {
		return DeletedConstructorFlags::None;
	}
	return node.kind == CanonicalTypeKind::RValueReference ? DeletedConstructorFlags::Move : DeletedConstructorFlags::Copy;
}

// Publish a completed class's constructor schema keyed by its canonical TypeId
// (Record or TemplateSpecialization), read from the declaration node so no
// StructTypeInfo is needed; implicit special members are added to it as well.
// Constructors whose parameter types do not import structurally are skipped; the
// schema stays unpublished when none import.
inline bool tryPublishCanonicalRecordConstructors(CanonicalTypeTable& table, TypeId type, const StructDeclarationNode& struct_decl,
	const StructTypeInfo& self_info) {
	struct PendingConstructor {
		std::vector<TypeId> parameter_types;
		CanonicalRecordFunctionFlags flags = CanonicalRecordFunctionFlags::None;
		bool is_noexcept = false;
		uint16_t minimum_parameter_count = 0;
		uint32_t default_exception_bits = 0;
		CanonicalRecordConstructorStatus status = CanonicalRecordConstructorStatus::Complete;
		uint16_t parameter_count = 0;
	};
	std::vector<PendingConstructor> pending;
	pending.reserve(struct_decl.member_functions().size() + self_info.deleted_constructors.size());
	auto append_constructor = [&](const ConstructorDeclarationNode& constructor, AccessSpecifier access, bool deleted) {
		PendingConstructor entry;
		entry.is_noexcept = constructor.is_noexcept();
		if (access != AccessSpecifier::Public) {
			entry.flags = entry.flags | CanonicalRecordFunctionFlags::NonPublic;
		}
		if (constructor.is_explicit()) {
			entry.flags = entry.flags | CanonicalRecordFunctionFlags::Explicit;
		}
		if (constructor.is_variadic()) {
			entry.flags = entry.flags | CanonicalRecordFunctionFlags::Variadic;
		}
		if (constructor.is_implicit()) {
			entry.flags = entry.flags | CanonicalRecordFunctionFlags::Implicit;
		}
		if (constructor.is_explicitly_defaulted()) {
			entry.flags = entry.flags | CanonicalRecordFunctionFlags::ExplicitlyDefaulted;
		}
		if (deleted) {
			entry.flags = entry.flags | CanonicalRecordFunctionFlags::Deleted;
		}
		if (constructor.parameter_nodes().size() > std::numeric_limits<uint16_t>::max()) {
			entry.status = CanonicalRecordConstructorStatus::Unimportable;
			entry.parameter_count = std::numeric_limits<uint16_t>::max();
			entry.minimum_parameter_count = std::numeric_limits<uint16_t>::max();
			pending.push_back(std::move(entry));
			return;
		}
		entry.parameter_count = static_cast<uint16_t>(constructor.parameter_nodes().size());
		entry.minimum_parameter_count = entry.parameter_count;
		for (size_t index = 0; index < constructor.parameter_nodes().size(); ++index) {
			const ASTNode& parameter = constructor.parameter_nodes()[index];
			if (parameter.is<DeclarationNode>() && parameter.as<DeclarationNode>().has_default_value() &&
				entry.minimum_parameter_count == entry.parameter_count) {
				entry.minimum_parameter_count = static_cast<uint16_t>(index);
			}
		}
		if (constructor.explicit_condition() || constructor.has_template_parameters()) {
			entry.status = CanonicalRecordConstructorStatus::Conditional;
			pending.push_back(std::move(entry));
			return;
		}
		bool importable = true;
		for (size_t index = 0; index < constructor.parameter_nodes().size(); ++index) {
			const ASTNode& parameter = constructor.parameter_nodes()[index];
			const TypeSpecifierNode* parameter_type = nullptr;
			if (parameter.is<DeclarationNode>()) {
				parameter_type = &parameter.as<DeclarationNode>().type_specifier_node();
			} else if (parameter.is<TypeSpecifierNode>()) {
				parameter_type = &parameter.as<TypeSpecifierNode>();
			} else {
				importable = false;
				break;
			}
			const DeclarationNode* parameter_declaration = parameter.get_if<DeclarationNode>();
			const bool parameter_has_default = parameter_declaration != nullptr && parameter_declaration->has_default_value();
			// One import policy for every constructor parameter: non-implicit
			// constructors may use the class fallback; implicit constructors keep the
			// owner identity and synthesize a self reference when strict import fails.
			const bool allow_class_fallback = !constructor.is_implicit();
			std::optional<TypeId> imported = parameter_has_default && allow_class_fallback
				? tryImportSupportedCanonicalWithClassFallback(table, *parameter_type, CanonicalTypeImportContext::FunctionParameter)
				: tryImportSupportedCanonical(table, *parameter_type);
			if (!imported.has_value() && allow_class_fallback) {
				imported = tryImportSupportedCanonicalWithClassFallback(table, *parameter_type, CanonicalTypeImportContext::FunctionParameter);
			}
			bool parameter_is_self = false;
			if (isCanonicalClassTypeKind(table.node(type).kind)) {
				TypeSpecifierNode bound_parameter_type = *parameter_type;
				tryBindPublishedTypeEntity(bound_parameter_type);
				const EntityId parameter_entity = resolveNamedTypeEntity(bound_parameter_type);
				parameter_is_self = parameter_entity && table.record(parameter_entity) == type;
			}
			if (!parameter_is_self) {
				parameter_is_self = self_info.isOwnTypeIndex(parameter_type->type_index());
			}
			if (!imported.has_value() && parameter_is_self) {
				// The class record is still being published, so a pointer or reference
				// to the record itself cannot import through the normal nominal path.
				const CanonicalTypeImport shaped = importCanonicalShapedBase(
					table, *parameter_type, CanonicalTypeImportContext::FunctionParameter, type);
				if (shaped.status == CanonicalTypeImportStatus::Supported) {
					imported = shaped.type;
				}
			}
			if (!imported.has_value() && constructor.is_implicit() && parameter_type->category() == TypeCategory::Struct &&
				!parameter_type->is_pointer() && (parameter_type->is_lvalue_reference() || parameter_type->is_rvalue_reference())) {
				TypeId parameter_object = type;
				if (parameter_type->cv_qualifier() != CVQualifier::None) {
					parameter_object = table.qualify(parameter_object, parameter_type->cv_qualifier());
				}
				const ReferenceQualifier reference_qualifier = parameter_type->is_rvalue_reference()
					? ReferenceQualifier::RValueReference
					: ReferenceQualifier::LValueReference;
				imported = table.reference(parameter_object, reference_qualifier);
			}
			if (!imported.has_value()) {
				importable = false;
				break;
			}
			const DeclarationNode* declaration = parameter_declaration;
			const bool has_default = parameter_has_default;
			if (has_default) {
				CanonicalDefaultException exception = CanonicalDefaultException::Unknown;
				if (isCanonicalNothrowLiteralDefault(table, *imported, declaration->default_value())) {
					exception = CanonicalDefaultException::Nothrow;
				} else if (canonicalExpressionExceptionFact(table, declaration->default_value()) == CanonicalDefaultException::KnownThrowing ||
						   isCanonicalKnownThrowingConversionDefault(table, *imported, declaration->default_value())) {
					exception = CanonicalDefaultException::KnownThrowing;
				}
				setCanonicalDefaultException(entry.default_exception_bits, index - entry.minimum_parameter_count, exception);
			}
			entry.parameter_types.push_back(*imported);
		}
		if (!importable) {
			entry.status = CanonicalRecordConstructorStatus::Unimportable;
			entry.parameter_types.clear();
		}
		pending.push_back(std::move(entry));
	};
	for (const StructMemberFunctionDecl& member : struct_decl.member_functions()) {
		if (!member.is_constructor || !member.function_declaration.is<ConstructorDeclarationNode>()) {
			continue;
		}
		const ConstructorDeclarationNode& ctor = member.function_declaration.as<ConstructorDeclarationNode>();
		append_constructor(ctor, member.access, ctor.is_deleted());
	}
	// Every deleted declaration is published from its real signature. Special
	// copy/move declarations therefore carry the substituted first parameter:
	// reference kind, cv, and the canonical referent. The class-level flag mask
	// stays the compact summary for class-level views and never replaces a
	// declaration with an arity-only record that has no parameter types.
	for (const StructTypeInfo::DeletedConstructor& deleted : self_info.deleted_constructors) {
		if (deleted.declaration == nullptr) {
			throw InternalError("canonical record: deleted constructor has no declaration");
		}
		append_constructor(*deleted.declaration, deleted.access, true);
	}
	// A deleted copy/move replaces the compiler's implicit twin only when its
	// signature is a copy/move constructor: the first parameter is a reference
	// to the class and all remaining parameters have defaults. An explicitly
	// defaulted declaration is a real overload and must stay visible even when
	// a deleted twin is present.
	const auto selfReferenceKind = [&](const PendingConstructor& entry) -> DeletedConstructorFlags {
		if (entry.status != CanonicalRecordConstructorStatus::Complete || entry.parameter_types.empty()) {
			return DeletedConstructorFlags::None;
		}
		return deletedSpecialKindFromCanonicalParameter(table, entry.parameter_types[0], type, entry.minimum_parameter_count);
	};
	DeletedConstructorFlags deleted_self_kinds = DeletedConstructorFlags::None;
	for (const PendingConstructor& entry : pending) {
		if (hasCanonicalRecordFunctionFlag(entry.flags, CanonicalRecordFunctionFlags::Deleted)) {
			deleted_self_kinds |= selfReferenceKind(entry);
		}
	}
	std::erase_if(pending, [&](const PendingConstructor& entry) {
		const bool explicitly_defaulted = hasCanonicalRecordFunctionFlag(entry.flags, CanonicalRecordFunctionFlags::ExplicitlyDefaulted);
		if (!hasCanonicalRecordFunctionFlag(entry.flags, CanonicalRecordFunctionFlags::Implicit) || explicitly_defaulted) {
			return false;
		}
		return selfReferenceKind(entry) != DeletedConstructorFlags::None && deleted_self_kinds != DeletedConstructorFlags::None;
	});
	if (pending.empty()) {
		return false;  // no constructor facts: leave the schema unpublished
	}
	std::vector<CanonicalRecordConstructorSpec> constructors;
	constructors.reserve(pending.size());
	for (const PendingConstructor& entry : pending) {
		const bool complete = entry.status == CanonicalRecordConstructorStatus::Complete;
		constructors.push_back({
			.parameter_types = complete
				? std::span<const TypeId>(entry.parameter_types.data(), entry.parameter_types.size())
				: std::span<const TypeId>(),
			.flags = entry.flags,
			.is_noexcept = entry.is_noexcept,
			.minimum_parameter_count = entry.minimum_parameter_count,
			.default_exception_bits = entry.default_exception_bits,
			.status = entry.status,
			.declared_parameter_count = entry.parameter_count,
		});
	}
	table.publishRecordConstructors(type, constructors);
	return true;
}

inline uint32_t canonicalLayoutSize(size_t value) {
	if (value > std::numeric_limits<uint32_t>::max()) {
		throw InternalError("canonical layout exceeds 32-bit object-size limit");
	}
	return static_cast<uint32_t>(value);
}

inline uint16_t canonicalLayoutCount(size_t value) {
	if (value > std::numeric_limits<uint16_t>::max()) {
		throw InternalError("canonical layout exceeds 16-bit member/base count limit");
	}
	return static_cast<uint16_t>(value);
}

inline uint8_t canonicalBitfieldWidth(size_t value) {
	if (value > std::numeric_limits<uint8_t>::max()) {
		throw InternalError("canonical layout exceeds 8-bit bitfield width limit");
	}
	return static_cast<uint8_t>(value);
}

inline CanonicalAccess canonicalAccess(AccessSpecifier access) {
	switch (access) {
	case AccessSpecifier::Public:
		return CanonicalAccess::Public;
	case AccessSpecifier::Protected:
		return CanonicalAccess::Protected;
	case AccessSpecifier::Private:
		return CanonicalAccess::Private;
	}
	throw InternalError("canonical layout: unknown access specifier");
}

inline EntityId resolvePublishedBaseEntity(const BaseClassSpecifier& base) {
	if (base.is_deferred) {
		return {};
	}
	const TypeInfo* type_info = tryGetTypeInfo(base.type_index);
	if (type_info == nullptr || !type_info->isStruct()) {
		return {};
	}
	const StructTypeInfo* base_info = type_info->getStructInfo();
	if (base_info == nullptr || base_info->declaration_node == nullptr || !base_info->declaration_node->has_entity_id()) {
		return {};
	}
	return base_info->declaration_node->entity_id();
}

inline bool tryPublishCanonicalRecordFieldSchema(CanonicalTypeTable& table, TypeId owner, const StructTypeInfo& struct_info) {
	if (!struct_info.layout_is_complete || struct_info.has_deferred_base_classes) return false;
	const CanonicalTypeKind kind = table.node(owner).kind;
	if (kind == CanonicalTypeKind::Record) {
		if (!table.hasRecordLayout(table.recordEntity(owner))) return false;
	} else if (isCanonicalClassTypeKind(kind)) {
		if (!table.hasRecordSubobjectTypes(owner) || !table.hasClassBaseSchema(owner)) return false;
	} else {
		return false;
	}
	// A nested anonymous union is its own union group for canonical keying. Its
	// members share the enclosing group's storage, but the nested group identity
	// must stay in the schema: flattening the two groups would give two distinct
	// records with identical outer shapes the same canonical union value and
	// lose the second record's default initializer. The ordinal is a declaration
	// index, so it is structural identity rather than a spelling or location.
	const auto groupKey = [&struct_info](size_t index) -> std::optional<size_t> {
		const StructMember& member = struct_info.members[index];
		if (member.anonymous_union_nested_group_index.has_value()) {
			return *member.anonymous_union_nested_group_index;
		}
		return member.anonymous_union_group_index;
	};
	const auto isNestedVariant = [&struct_info](size_t index) {
		return struct_info.members[index].anonymous_union_nested_group_index.has_value();
	};
	std::vector<CanonicalRecordMember> members;
	members.reserve(struct_info.members.size());
	for (size_t index = 0; index < struct_info.members.size(); ++index) {
		const StructMember& member = struct_info.members[index];
		if (!member.canonical_type_id) {
			return false;
		}
		CanonicalRecordMemberFlags flags = CanonicalRecordMemberFlags::None;
		if (groupKey(index).has_value() || struct_info.is_union) {
			const auto group = groupKey(index);
			const bool starts = index == 0 || (!struct_info.is_union && groupKey(index - 1) != group);
			const bool ends = index + 1 == struct_info.members.size() ||
				(!struct_info.is_union && groupKey(index + 1) != group);
			flags = flags | CanonicalRecordMemberFlags::UnionVariant;
			if (starts) flags = flags | CanonicalRecordMemberFlags::UnionGroupStart;
			if (ends) flags = flags | CanonicalRecordMemberFlags::UnionGroupEnd;
			if (isNestedVariant(index)) {
				const auto nested_group = member.anonymous_union_nested_group_index;
				const bool nested_starts = index == 0 || !isNestedVariant(index - 1) ||
					struct_info.members[index - 1].anonymous_union_nested_group_index != nested_group;
				const bool nested_ends = index + 1 == struct_info.members.size() || !isNestedVariant(index + 1) ||
					struct_info.members[index + 1].anonymous_union_nested_group_index != nested_group;
				flags = flags | CanonicalRecordMemberFlags::NestedUnionVariant;
				if (nested_starts) flags = flags | CanonicalRecordMemberFlags::NestedUnionGroupStart;
				if (nested_ends) flags = flags | CanonicalRecordMemberFlags::NestedUnionGroupEnd;
			}
		}
		uint8_t bit_width = 0;
		uint8_t bit_offset = 0;
		if (member.bitfield_width.has_value()) {
			flags = flags | CanonicalRecordMemberFlags::Bitfield;
			bit_width = canonicalBitfieldWidth(*member.bitfield_width);
			bit_offset = canonicalBitfieldWidth(member.bitfield_bit_offset);
		}
		if (member.is_no_unique_address) {
			flags = flags | CanonicalRecordMemberFlags::NoUniqueAddress;
		}
		members.push_back({
			.type = member.canonical_type_id,
			.offset_bytes = canonicalLayoutSize(member.offset),
			.size_bytes = canonicalLayoutSize(member.size),
			.bit_width = bit_width,
			.bit_offset = bit_offset,
			.access = canonicalAccess(member.access),
			.flags = flags,
		});
	}
	std::vector<CanonicalRecordBase> bases;
	bases.reserve(struct_info.base_classes.size());
	if (kind == CanonicalTypeKind::Record) {
		for (const BaseClassSpecifier& base : struct_info.base_classes) {
			const EntityId base_entity = resolvePublishedBaseEntity(base);
			if (!base_entity) {
				return false;
			}
			CanonicalRecordBaseFlags flags = CanonicalRecordBaseFlags::None;
			if (base.is_virtual) {
				flags = flags | CanonicalRecordBaseFlags::Virtual;
			}
			bases.push_back({
				.entity = base_entity,
				.offset_bytes = canonicalLayoutSize(base.offset),
				.access = canonicalAccess(base.access),
				.flags = flags,
			});
		}
	}
	table.publishRecordFieldSchema(owner, members, bases);
	return true;
}

enum class CanonicalClassSchemaPublication : uint8_t { BasesOnly, WithObjectFacts };

inline bool tryPublishCanonicalClassBaseSchema(CanonicalTypeTable& table, TypeId root_type, const StructTypeInfo& root_struct_info,
	CanonicalClassSchemaPublication publication) {
	const auto is_class_type = [&table](TypeId type) {
		const CanonicalTypeKind kind = table.node(type).kind;
		return isCanonicalClassTypeKind(kind);
	};
	if (!root_type || !is_class_type(root_type)) {
		return false;
	}

	struct PendingClass {
		TypeId type;
		const StructTypeInfo* struct_info;
	};
	CanonicalTypeTransaction transaction(table);
	std::vector<PendingClass> worklist;
	TypeIdSet visited;
	worklist.push_back({root_type, &root_struct_info});
	while (!worklist.empty()) {
		const PendingClass current = worklist.back();
		worklist.pop_back();
		if (!visited.insert(current.type)) {
			continue;
		}
		if (current.struct_info == nullptr || !current.struct_info->layout_is_complete || current.struct_info->has_deferred_base_classes) {
			return false;
		}
		if (publication == CanonicalClassSchemaPublication::WithObjectFacts) {
			(void)tryPublishCanonicalRecordSubobjectTypes(table, current.type, *current.struct_info);
			if (!tryPublishCanonicalRecordProperties(table, current.type, *current.struct_info)) {
				return false;
			}
		}
		if (publication == CanonicalClassSchemaPublication::WithObjectFacts && table.hasRecordSubobjectTypes(current.type)) {
			const size_t member_count = table.recordSubobjectMemberCount(current.type);
			if (member_count != current.struct_info->members.size()) {
				throw InternalError("canonical type: record subobject type schema count mismatch");
			}
			for (size_t index = 0; index < member_count; ++index) {
				const StructMember& member = current.struct_info->members[index];
				if (member.pointer_depth > 0 || member.is_reference()) {
					continue;
				}
				TypeId member_type = table.recordSubobjectMemberAt(current.type, index);
				CanonicalTypeNode member_node = table.node(member_type);
				while (member_node.kind == CanonicalTypeKind::Qualified || member_node.kind == CanonicalTypeKind::Array) {
					member_type = member_node.child;
					member_node = table.node(member_type);
				}
				if (!isCanonicalClassTypeKind(member_node.kind)) {
					continue;
				}
				const TypeInfo* member_type_info = tryGetTypeInfo(member.type_index);
				const StructTypeInfo* member_struct_info = member_type_info == nullptr ? nullptr : canonicalClassStructInfoFromTypeInfo(*member_type_info);
				if (member_struct_info == nullptr) {
					continue;
				}
				const bool has_member_schemas = table.hasRecordProperties(member_type) && table.hasClassBaseSchema(member_type) &&
					table.hasRecordSubobjectTypes(member_type);
				if (!has_member_schemas) {
					worklist.push_back({member_type, member_struct_info});
				}
			}
		}
		const bool has_base_schema = table.hasClassBaseSchema(current.type);

		std::vector<CanonicalClassBase> bases;
		bases.reserve(current.struct_info->base_classes.size());
		for (const BaseClassSpecifier& base : current.struct_info->base_classes) {
			if (base.is_deferred || !base.type_index.is_valid() || base.offset > std::numeric_limits<uint32_t>::max()) {
				return false;
			}
			const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
			if (base_type_info == nullptr) {
				return false;
			}
			const CanonicalTypeImport imported_base = importCanonicalClassTypeInfo(table, *base_type_info);
			if (imported_base.status != CanonicalTypeImportStatus::Supported || !is_class_type(imported_base.type)) {
				return false;
			}

			CanonicalAccess access = CanonicalAccess::Public;
			switch (base.access) {
			case AccessSpecifier::Public:
				access = CanonicalAccess::Public;
				break;
			case AccessSpecifier::Protected:
				access = CanonicalAccess::Protected;
				break;
			case AccessSpecifier::Private:
				access = CanonicalAccess::Private;
				break;
			default:
				return false;
			}
			CanonicalRecordBaseFlags flags = CanonicalRecordBaseFlags::None;
			if (base.is_virtual) {
				flags = flags | CanonicalRecordBaseFlags::Virtual;
			}
			bases.push_back({
				imported_base.type,
				access,
				flags,
				static_cast<uint32_t>(base.offset)});

			const bool has_base_object_facts = table.hasRecordProperties(imported_base.type) && table.hasRecordSubobjectTypes(imported_base.type);
			if (!table.hasClassBaseSchema(imported_base.type) ||
				(publication == CanonicalClassSchemaPublication::WithObjectFacts && !has_base_object_facts)) {
				const StructTypeInfo* base_struct_info = canonicalClassStructInfoFromTypeInfo(*base_type_info);
				if (base_struct_info == nullptr) {
					return false;
				}
				worklist.push_back({imported_base.type, base_struct_info});
			}
		}
		if (!has_base_schema) {
			table.publishClassBaseSchema(current.type, bases);
		}

		if (publication == CanonicalClassSchemaPublication::WithObjectFacts && table.node(current.type).kind != CanonicalTypeKind::Record) {
			(void)tryPublishCanonicalRecordFieldSchema(table, current.type, *current.struct_info);
		}

		const bool has_virtual_base_schema = table.hasVirtualBaseSchema(current.type);
		if (!has_virtual_base_schema) {
			InlineVector<CanonicalVirtualBase, FlashCpp::InlineVectorSpillFamily::ClassLayout, 4> virtual_bases;
			virtual_bases.reserve(current.struct_info->virtual_bases.size());
			for (const BaseClassSpecifier& virtual_base : current.struct_info->virtual_bases) {
				if (virtual_base.is_deferred || !virtual_base.type_index.is_valid() || virtual_base.offset > std::numeric_limits<uint32_t>::max()) {
					return false;
				}
				const TypeInfo* virtual_base_type_info = tryGetTypeInfo(virtual_base.type_index);
				if (virtual_base_type_info == nullptr) {
					return false;
				}
				const CanonicalTypeImport imported_virtual_base = importCanonicalClassTypeInfo(table, *virtual_base_type_info);
				if (imported_virtual_base.status != CanonicalTypeImportStatus::Supported || !is_class_type(imported_virtual_base.type)) {
					return false;
				}
				virtual_bases.push_back({imported_virtual_base.type, static_cast<uint32_t>(virtual_base.offset)});

				const bool has_base_object_facts = table.hasRecordProperties(imported_virtual_base.type) &&
					table.hasRecordSubobjectTypes(imported_virtual_base.type);
				if (!table.hasClassBaseSchema(imported_virtual_base.type) ||
					(publication == CanonicalClassSchemaPublication::WithObjectFacts && !has_base_object_facts)) {
					const StructTypeInfo* base_struct_info = canonicalClassStructInfoFromTypeInfo(*virtual_base_type_info);
					if (base_struct_info == nullptr) {
						return false;
					}
					worklist.push_back({imported_virtual_base.type, base_struct_info});
				}
			}
			table.publishVirtualBaseSchema(current.type, virtual_bases);
		}
	}
	transaction.commit();
	return true;
}

inline bool tryPublishCanonicalClassBaseSchema(CanonicalTypeTable& table, TypeId root_type, const StructTypeInfo& root_struct_info) {
	return tryPublishCanonicalClassBaseSchema(table, root_type, root_struct_info, CanonicalClassSchemaPublication::WithObjectFacts);
}

inline bool tryPublishCanonicalClassBaseSchema(
	CanonicalTypeTable& table,
	TypeId class_type,
	const TypeInfo& type_info) {
	const StructTypeInfo* struct_info =
		canonicalClassStructInfoFromTypeInfo(type_info);
	return struct_info != nullptr &&
		tryPublishCanonicalClassBaseSchema(table, class_type, *struct_info);
}

inline CanonicalTypeImport importCanonicalFunctionParameterType(CanonicalTypeTable& table,
	const TypeSpecifierNode& syntax) {
	return importCanonicalTypeImpl(table, syntax, CanonicalTypeImportContext::FunctionParameter);
}

// Iteratively decompose the canonical wrapper chain into syntax order. The
// returned base retains base cv qualification. Callable payloads remain on the
// outer signature and its structured return signatures. Supplying stop_at_base
// preserves a semantic alias as the base instead of decomposing its wrappers.
inline CanonicalDeclaratorExport exportCanonicalDeclaratorUntil(
	const CanonicalTypeTable& table,
	TypeId type,
	TypeId stop_at_base) {
	CanonicalDeclaratorExport result{type, {}, CanonicalTypeImportStatus::Supported};
	CVQualifier pending_pointer_cv = CVQualifier::None;
	for (;;) {
		if (stop_at_base && type == stop_at_base) {
			result.base = type;
			return result;
		}
		const CanonicalTypeNode node = table.node(type);
		if (node.kind == CanonicalTypeKind::Qualified) {
			const CanonicalTypeNode child = table.node(node.child);
			if (child.kind != CanonicalTypeKind::Pointer &&
				child.kind != CanonicalTypeKind::MemberObjectPointer &&
				child.kind != CanonicalTypeKind::MemberFunctionPointer) {
				result.base = type;
				if (stop_at_base) {
					result.status = CanonicalTypeImportStatus::Unresolved;
				}
				return result;
			}
			pending_pointer_cv |= node.qualifiers;
			type = node.child;
			continue;
		}
		switch (node.kind) {
		case CanonicalTypeKind::Pointer:
			result.components.push_back(
				DeclaratorComponent::pointer(pending_pointer_cv));
			pending_pointer_cv = CVQualifier::None;
			type = node.child;
			break;
		case CanonicalTypeKind::LValueReference:
			result.components.push_back(DeclaratorComponent::lvalueReference());
			type = node.child;
			break;
		case CanonicalTypeKind::RValueReference:
			result.components.push_back(DeclaratorComponent::rvalueReference());
			type = node.child;
			break;
		case CanonicalTypeKind::Array:
			result.components.push_back(
				hasCanonicalTypeNodeFlag(
					node.flags, CanonicalTypeNodeFlags::KnownArrayBound)
					? DeclaratorComponent::array(
						static_cast<size_t>(node.array_extent))
					: DeclaratorComponent::unknownBoundArray());
			type = node.child;
			break;
		case CanonicalTypeKind::Function:
			// Nested signatures follow the enclosing return FunctionType's
			// callable_signature, in the same outermost-first order as this spine.
			result.components.push_back(DeclaratorComponent::function());
			type = node.child;
			break;
		case CanonicalTypeKind::MemberObjectPointer: {
			const TypeId owner = table.memberPointerOwner(type);
			const CanonicalTypeNode owner_node = table.node(owner);
			if (owner_node.kind == CanonicalTypeKind::Record) {
				result.components.push_back(DeclaratorComponent::memberPointer(
					table.recordEntity(owner), false, pending_pointer_cv));
			} else if (isCanonicalClassTypeKind(owner_node.kind)) {
				result.components.push_back(DeclaratorComponent::memberPointer(
					owner, false, pending_pointer_cv));
			} else {
				result.base = type;
				result.status = CanonicalTypeImportStatus::UnmigratedCallable;
				return result;
			}
			pending_pointer_cv = CVQualifier::None;
			type = node.child;
			break;
		}
		case CanonicalTypeKind::MemberFunctionPointer: {
			const TypeId owner = table.memberPointerOwner(type);
			const CanonicalTypeNode owner_node = table.node(owner);
			if (owner_node.kind == CanonicalTypeKind::Record) {
				result.components.push_back(DeclaratorComponent::memberPointer(
					table.recordEntity(owner), true, pending_pointer_cv));
			} else if (isCanonicalClassTypeKind(owner_node.kind)) {
				result.components.push_back(DeclaratorComponent::memberPointer(
					owner, true, pending_pointer_cv));
			} else {
				result.base = type;
				result.status = CanonicalTypeImportStatus::UnmigratedCallable;
				return result;
			}
			pending_pointer_cv = CVQualifier::None;
			// The function payload is carried out-of-band by
			// CanonicalTypeDesc::function_signature; stop at the function type so
			// no extra Function component is emitted.
			result.base = node.child;
			if (stop_at_base && node.child != stop_at_base) {
				result.status = CanonicalTypeImportStatus::Unresolved;
			}
			return result;
		}
		default:
			result.base = type;
			if (stop_at_base) {
				result.status = CanonicalTypeImportStatus::Unresolved;
			}
			return result;
		}
	}
}

inline CanonicalDeclaratorExport exportCanonicalDeclarator(
	const CanonicalTypeTable& table,
	TypeId type) {
	return exportCanonicalDeclaratorUntil(table, type, TypeId{});
}
