#pragma once
#include <cassert>
#include <deque>
#include <iterator>
#include <memory>
#include <span>
#include <vector>
#include "AstNodeTypes_TypeSystem.h"
#include "CompileError.h"
#include "FrontendIds.h"
#include "SizeTypes.h"
#include "VariantUtils.h"

class TypeSpecifierNode;
class ConstructorDeclarationNode;
class StructDeclarationNode;
class EnumDeclarationNode;
class DeclarationNode;
class FrontendContext;
template <typename T>
void journalLegacyAstOwnerRewrite(T& owner);
namespace FlashCpp {
struct StructuralClassValue;
}
struct TypeInfo;
struct TemplateEnvironment;
void journalLegacyTypeInfoInPlaceMutation(TypeIndex index);
void journalLegacyTypeInfoInPlaceMutation(const TypeInfo& row);
struct StructTypeInfo;
void journalLegacyStructTypeInfoMemberFunctionsMutation(StructTypeInfo& info);
class TemplateParameterNode;
class LambdaExpressionNode;
const StructTypeInfo* tryGetStructTypeInfo(TypeIndex type_index);
struct ImplicitSameTypeConstructors { ASTNode copy_constructor; ASTNode move_constructor; };
struct ImplicitSameTypeAssignments { ASTNode copy_assignment; ASTNode move_assignment; };
// [class.copy.ctor]/8: the implicit copy constructor takes X& unless every
// potentially constructed class subobject has a copy constructor whose first
// parameter is const M& or const volatile M&. The walk is structural and does
// not depend on whether those subobject constructors were synthesized yet.
CVQualifier implicitCopyConstructorReferentCv(const StructTypeInfo& struct_info);
// [class.copy.ctor]/6: the implicit copy constructor is deleted when a
// potentially constructed subobject cannot be copied from the enclosing class.
// The same structural walk decides both facts, so parse order cannot change it.
bool implicitCopyConstructorIsDeleted(const StructTypeInfo& struct_info);
// Same structural decision for a defaulted copy whose first parameter has
// source_cv qualifiers: a const referent needs a const-binding subobject copy.
bool implicitCopyConstructorIsDeleted(const StructTypeInfo& struct_info, CVQualifier source_cv);
// [class.copy.ctor]/6: publish the synthesized copy's deleted state on every
// explicitly defaulted copy declaration of a complete class. The same bounded
// subobject walk decides the state, so traits, canonical facts, overload
// resolution and diagnostics all observe the same structural answer.
void markDefaultedCopyConstructorsDeleted(StructTypeInfo& struct_info);
// Referent cv of a same-type constructor's first parameter. Used by consumers
// that must stay in sync with a synthesized implicit copy constructor.
CVQualifier sameTypeConstructorReferentCv(const ConstructorDeclarationNode& constructor);
ConstructorDeclarationNode* synthesizeImplicitCopyConstructor(StructTypeInfo& struct_info, TypeIndex self_type_index, const TypeInfo& self_type_info, StringHandle instantiated_name);
ImplicitSameTypeConstructors createUnregisteredImplicitSameTypeConstructors(StructTypeInfo& struct_info, TypeIndex self_type_index, const TypeInfo& self_type_info, StringHandle instantiated_name);
ImplicitSameTypeAssignments createUnregisteredImplicitSameTypeAssignments(StructTypeInfo& struct_info, TypeIndex self_type_index, const TypeInfo& self_type_info, StringHandle instantiated_name);

// Classification of a class type's participation in the translation unit.
// This is deliberately independent of AstOwnershipPhase: parser ownership of
// an AST and eligibility to reach IR are different lifecycle dimensions.
enum class StructEntityParticipation : uint8_t {
	Unclassified,
	ProgramEntity,
	NestedProgramEntity,
	TemplatePattern,
	LookupProbe,
	ShapeOnly,
};

// Ordered Spec stamp argument discriminant (parallel to type / NTTP payloads).
enum class SpecTemplateArgKind : uint8_t {
	Type = 0,
	NonType = 1,
	Template = 2,
	DependentTemplate = 3,
	Value = 4,
};

// The parallel SpecTemplateArgKind selects the active payload. Both identities
// occupy one slot; a typed value is never reinterpreted as an ExprId.
class SpecNonTypeArgument {
	friend class TypeSpecifierNode;
	uint32_t value_;
	ExprId expression() const { return ExprId{value_}; }
	TypeId value() const { return TypeId{value_}; }
public:
	SpecNonTypeArgument(ExprId id) : value_(id.value) {}
	SpecNonTypeArgument(TypeId id) : value_(id.value) {}
};
static_assert(sizeof(SpecNonTypeArgument) == 4);

// Dependent template-template argument identity for a stamped class-template
// specialization. The StringHandle used while parsing remains lookup-only;
// semantic identity is the active published owner plus parameter index.
struct SpecDependentTemplateArg {
	TemplateDeclId template_decl;
	uint32_t parameter_index;
	friend bool operator==(SpecDependentTemplateArg, SpecDependentTemplateArg) = default;
};

static_assert(sizeof(SpecDependentTemplateArg) == 8);

enum class StructSemanticReadiness : uint8_t {
	AwaitingSema,
	SemaReady,
};

enum class ImplicitDefaultMemberInitializationKind : uint8_t {
	DefaultMemberInitializer,
	DefaultConstructor,
};

struct ImplicitDefaultMemberInitialization {
	size_t member_index = 0;
	ImplicitDefaultMemberInitializationKind kind =
		ImplicitDefaultMemberInitializationKind::DefaultMemberInitializer;
	size_t element_count = 1;
	size_t element_stride = 0;
};

struct ImplicitDefaultBaseInitialization {
	TypeIndex type_index;
	size_t offset = 0;
};

// Sema-owned description of the implicitly-declared default constructor. The
// plan refers to existing type/member metadata and normalized initializers; it
// deliberately does not fabricate a ConstructorDeclarationNode or body.
struct ImplicitDefaultConstructorSemanticRecord {
	bool is_finalized = false;
	bool exists = false;
	bool is_deleted = false;
	bool requires_synthetic_ir = false;
	bool has_unresolved_base_initialization = false;
	TemplateVector<ImplicitDefaultBaseInitialization, 1> complete_object_virtual_base_initializers;
	TemplateVector<ImplicitDefaultBaseInitialization, 1> base_object_direct_base_initializers;
	TemplateVector<ImplicitDefaultMemberInitialization, 2> member_initializers;
};

// Struct type information
enum class StructFinalizationErrorKind : uint8_t {
	None,
	DuplicateDirectBase,
	OverrideFinalFunction,
	OverrideSpecifierNoBase,
};

// Which deleted special constructor(s) a class declared. A class can delete
// more than one, so the publication path consumes the combined mask.
enum class DeletedConstructorFlags : uint8_t {
	None = 0,
	Default = 1 << 0,
	Copy = 1 << 1,
	Move = 1 << 2,
};

inline DeletedConstructorFlags operator|(DeletedConstructorFlags a, DeletedConstructorFlags b) {
	return static_cast<DeletedConstructorFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

inline DeletedConstructorFlags& operator|=(DeletedConstructorFlags& a, DeletedConstructorFlags b) {
	a = a | b;
	return a;
}

inline bool hasDeletedConstructorFlag(DeletedConstructorFlags flags, DeletedConstructorFlags bit) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(bit)) != 0;
}

struct StructTypeInfo {
	struct DeletedConstructor {
		const ConstructorDeclarationNode* declaration = nullptr;
		AccessSpecifier access = AccessSpecifier::Public;
		// Class-level summary of the declared special member. The canonical
		// importer publishes every declaration's real parameter types, so this
		// tag is not an identity or a source of canonical parameter shapes.
		DeletedConstructorFlags kind = DeletedConstructorFlags::None;
	};

	StringHandle name;
	NamespaceHandle namespace_handle;  // Namespace this struct was declared in
	const StructDeclarationNode* declaration_node = nullptr; // Exact parsed declaration for this type
	// A synthesized lambda closure keeps its original expression so conversion
	// selection can inspect the capture syntax, parameters, and template-head
	// instead of inferring them from the generated members.
	const LambdaExpressionNode* lambda_expression = nullptr;
	std::vector<StructMember> members;
	std::vector<StructStaticMember> static_members;	// Static members
	// Overload resolution records pointers to these entries on AST nodes, and the
	// vtable stores the same pointers. A std::vector reallocation would silently
	// invalidate them when a later template instantiation appends an overload, so
	// use a container with stable element addresses for the struct's lifetime.
	std::deque<StructMemberFunction> member_functions;
	std::vector<DeletedConstructor> deleted_constructors;
	std::vector<BaseClassSpecifier> base_classes;  // Base classes for inheritance
	SizeInBytes total_size{};  // Total size of struct in bytes
	SizeInBytes layout_data_size{}; // Dsize-like placement cursor used for subsequent member layout
	SizeInBytes non_virtual_size{}; // Size of the base subobject before reachable virtual bases
	bool layout_is_complete = false;
	size_t alignment = 1;		  // Alignment requirement of struct
	size_t custom_alignment = 0; // Custom alignment from alignas(n), 0 = use natural alignment
	size_t pack_alignment = 0;   // Pack alignment from #pragma pack(n), 0 = no packing
	size_t active_bitfield_unit_offset = 0;
	size_t active_bitfield_unit_size = 0;
	size_t active_bitfield_unit_alignment = 0;
	size_t active_bitfield_bits_used = 0;
	TypeCategory active_bitfield_type = TypeCategory::Invalid;
	AccessSpecifier default_access; // Default access for struct (public) vs class (private)
	bool is_union = false;	   // True if this is a union (all members at offset 0)
	bool is_final = false;	   // True if this class/struct is declared with 'final' keyword
	bool needs_default_constructor = false;	// True if struct needs an implicit default constructor
	StructEntityParticipation entity_participation = StructEntityParticipation::Unclassified;
	StructSemanticReadiness semantic_readiness = StructSemanticReadiness::AwaitingSema;
	ImplicitDefaultConstructorSemanticRecord implicit_default_constructor;

	// Deleted special member functions tracking
	DeletedConstructorFlags deleted_special_members = DeletedConstructorFlags::None;
	bool has_deleted_copy_assignment = false;	  // True if copy assignment operator is = delete
	bool has_deleted_move_assignment = false;	  // True if move assignment operator is = delete
	bool has_deleted_destructor = false;			 // True if destructor is = delete
	bool has_deleted_constructor = false;		 // True if any constructor is = delete

	// Virtual function support (Phase 2)
	bool has_vtable = false;	 // True if this struct has virtual functions
	bool is_abstract = false;	  // True if this struct has pure virtual functions
	bool has_deferred_base_classes = false;	// True if base classes depend on unresolved template parameters
	struct DeferredTemplateBaseEntry {
		StringHandle base_template_name;
		DeferredTemplateBaseClassSpecifier spec;

		DeferredTemplateBaseEntry() = default;
		explicit DeferredTemplateBaseEntry(const DeferredTemplateBaseClassSpecifier& base_spec)
			: base_template_name(base_spec.base_template_name), spec(base_spec) {}
	};
	// Full deferred-template-base metadata captured at parse time.
	// Name and rich spec stay in one record to avoid parallel-container drift.
	TemplateVector<DeferredTemplateBaseEntry, 4> deferred_template_bases;
	bool vtable_defined_in_tu = false;	// True when the backend has compiled a member function body for this class in the current TU
	std::vector<const StructMemberFunction*> vtable;	 // Virtual function table (pointers to member functions)
	std::string_view vtable_symbol;	// MSVC mangled vtable symbol name (e.g., "??_7Base@@6B@"), empty if no vtable

	// Virtual base class support (Phase 3)
	std::vector<BaseClassSpecifier> virtual_bases;  // Reachable virtual base classes with offsets in this complete object

	// RTTI support (Phase 5)
	RTTITypeInfo* rtti_info = nullptr;  // Runtime type information (for polymorphic classes)

	// Nested class support (Phase 2)
	std::vector<StructTypeInfo*> nested_classes_;	  // Nested classes
	StructTypeInfo* enclosing_class_ = nullptr;		// Enclosing class (if this is nested)

	// Nested enum support - tracks enum TypeIndex values for enums declared inside this struct
	std::vector<TypeIndex> nested_enum_indices_;

	// Error tracking for semantic errors detected during finalization
	std::string finalization_error_;	 // Non-empty if semantic error occurred during finalization
	StructFinalizationErrorKind finalization_error_kind_ = StructFinalizationErrorKind::None;
	SourceLocation finalization_error_location_{};

	// Cached type_index from the owning TypeInfo, set by TypeInfo::createStructInfo() /
	// TypeInfo::setStructInfo(). Avoids fragile gTypesByName lookups in isOwnTypeIndex().
	std::optional<TypeIndex> own_type_index_;

	StructTypeInfo(StringHandle n, AccessSpecifier default_acc, bool union_type,
				   NamespaceHandle ns)
		: name(n), namespace_handle(ns), default_access(default_acc), is_union(union_type) {}

	StringHandle getName() const {
		return name;
	}

	// Published named-type entity for this record; empty until the declaration
	// is published. This is semantic identity, never a spelling or TypeInfo slot.
	EntityId typeEntity() const;

	void classifyParticipation(StructEntityParticipation participation);
	void markSemaReady();
	bool isProgramEntity() const {
		return entity_participation == StructEntityParticipation::ProgramEntity ||
			entity_participation == StructEntityParticipation::NestedProgramEntity;
	}
	bool isSemaReady() const {
		return semantic_readiness == StructSemanticReadiness::SemaReady;
	}

	NamespaceHandle getNamespaceHandle() const {
		return namespace_handle;
	}

	bool isVariantMember(const StructMember& member) const {
		return is_union || member.anonymous_union_group_index.has_value();
	}

	bool isPotentiallyConstructedByDefaultConstructor(const StructMember& member) const {
		return !isVariantMember(member) || member.default_initializer.has_value();
	}

	void addMember(StringHandle member_name, TypeIndex type_index, TypeId canonical_type_id, size_t member_size, size_t member_alignment,
		AccessSpecifier access, std::optional<ASTNode> default_initializer, ReferenceQualifier reference_qualifier, size_t referenced_size_bits,
		bool is_array, std::vector<size_t> array_dimensions, bool pointee_array_declarator, int pointer_depth, std::optional<size_t> bitfield_width,
		std::optional<FunctionSignature> function_sig, bool is_no_unique_address, CVQualifier member_cv_qualifier) {
		// Apply pack alignment if specified
		// Pack alignment limits the maximum alignment of members.
		// Some dependent/template paths can transiently report 0 alignment; treat that as byte alignment.
		size_t effective_alignment = member_alignment ? member_alignment : 1;
		if (pack_alignment > 0 && pack_alignment < member_alignment) {
			effective_alignment = pack_alignment;
		}

		// Calculate offset with effective alignment
		// For unions, all members are at offset 0
		size_t offset = is_union ? 0 : ((toSizeT(layout_data_size) + effective_alignment - 1) & ~(effective_alignment - 1));

		bool placed_in_active_bitfield_unit = false;
		size_t bitfield_bit_offset = 0;
		size_t layout_member_size = member_size;
		if (!is_union && bitfield_width.has_value()) {
			size_t width = *bitfield_width;
			size_t storage_bits = member_size * 8;
			if (width > storage_bits) {
				width = storage_bits;
			}

			if (width == 0) {
				// Zero-width bitfield forces alignment to next allocation unit boundary
				layout_data_size = toSizeInBytes((toSizeT(layout_data_size) + effective_alignment - 1) & ~(effective_alignment - 1));
				total_size = toSizeInBytes(std::max(toSizeT(total_size), toSizeT(layout_data_size)));
				active_bitfield_unit_size = 0;
				active_bitfield_bits_used = 0;
				active_bitfield_unit_alignment = 0;
				active_bitfield_type = TypeCategory::Invalid;
				offset = toSizeT(layout_data_size);
			} else {
				bool can_pack_into_active_unit =
					active_bitfield_unit_size == member_size &&
					active_bitfield_unit_alignment == effective_alignment &&
					active_bitfield_type == type_index.category() &&
					(active_bitfield_bits_used + width) <= storage_bits;

				if (!can_pack_into_active_unit) {
					layout_data_size = toSizeInBytes((toSizeT(layout_data_size) + effective_alignment - 1) & ~(effective_alignment - 1));
					active_bitfield_unit_offset = toSizeT(layout_data_size);
					active_bitfield_unit_size = member_size;
					active_bitfield_unit_alignment = effective_alignment;
					active_bitfield_bits_used = 0;
					active_bitfield_type = type_index.category();
					layout_data_size = toSizeInBytes(toSizeT(layout_data_size) + member_size);
					total_size = toSizeInBytes(std::max(toSizeT(total_size), toSizeT(layout_data_size)));
				}

				offset = active_bitfield_unit_offset;
				bitfield_bit_offset = active_bitfield_bits_used;
				active_bitfield_bits_used += width;
			}
		} else if (!is_union) {
			if (active_bitfield_unit_size > 0) {
				size_t unit_end = active_bitfield_unit_offset + active_bitfield_unit_size;
				size_t raw_candidate_offset = active_bitfield_unit_offset + ((active_bitfield_bits_used + 7) / 8);
				size_t candidate_offset = ((raw_candidate_offset + effective_alignment - 1) / effective_alignment) * effective_alignment;
				if ((candidate_offset + member_size) <= unit_end) {
					offset = candidate_offset;
					placed_in_active_bitfield_unit = true;
				}
			}

			active_bitfield_unit_size = 0;
			active_bitfield_bits_used = 0;
			active_bitfield_unit_alignment = 0;
			active_bitfield_type = TypeCategory::Invalid;
			if (!placed_in_active_bitfield_unit) {
				offset = ((toSizeT(layout_data_size) + effective_alignment - 1) & ~(effective_alignment - 1));
			}
		}

		const StructTypeInfo* member_struct_info = nullptr;
		bool is_empty_layout_member = false;
		if (!is_union && !bitfield_width.has_value()) {
			member_struct_info = tryGetStructTypeInfo(type_index);
			is_empty_layout_member = member_struct_info && member_struct_info->isEmptyLayoutLike();
			bool needs_distinct_empty_address = member_struct_info &&
												is_empty_layout_member &&
												hasCommonLeadingEmptyTypeAtOffset(*member_struct_info, offset);
			if (needs_distinct_empty_address) {
				offset = alignLayoutSize(offset + 1, effective_alignment);
			}
			bool is_zero_size_nua_empty_member = is_no_unique_address && is_empty_layout_member;
			if (is_zero_size_nua_empty_member) {
				// [[no_unique_address]] empty members remain zero-size even when their
				// offset was bumped to keep same-type subobjects at distinct addresses.
				layout_member_size = 0;
			} else if (is_no_unique_address && member_struct_info) {
				size_t member_layout_size = toSizeT(member_struct_info->layout_data_size);
				if (member_layout_size > 0 && member_layout_size < member_size) {
					// C++20 [[no_unique_address]] permits overlapping the member's tail padding
					// with later members, so advance the placement cursor by the member's
					// dsize-like layout extent instead of its full object size.
					layout_member_size = member_layout_size;
				}
			}
		}

		if (!referenced_size_bits) {
			referenced_size_bits = member_size * 8;
		}
		if (isZeroWidthBitfield(bitfield_width)) {
			effective_alignment = 1;
		}
		members.emplace_back(member_name, type_index, canonical_type_id, offset, member_size, effective_alignment,
							 access, std::move(default_initializer), reference_qualifier,
							 referenced_size_bits, is_array, std::move(array_dimensions),
							 pointee_array_declarator, pointer_depth, bitfield_width,
							 member_cv_qualifier);
		members.back().bitfield_bit_offset = bitfield_bit_offset;
		members.back().is_no_unique_address = is_no_unique_address;
		if (function_sig.has_value()) {
			members.back().function_signature = std::move(function_sig);
		}

		// Update struct size and alignment
		if (is_union) {
			layout_data_size = toSizeInBytes(std::max(toSizeT(layout_data_size), member_size));
			total_size = toSizeInBytes(std::max(toSizeT(total_size), member_size));
		} else if (!bitfield_width.has_value()) {
			size_t data_extent = offset + layout_member_size;
			size_t object_extent = data_extent;
			if (is_no_unique_address && member_struct_info && !is_empty_layout_member) {
				object_extent = std::max(object_extent, offset + member_size);
			}
			if (is_no_unique_address && is_empty_layout_member) {
				// Zero-size [[no_unique_address]] members do not advance the placement cursor,
				// but the complete object still needs to cover any distinct address we assigned,
				// e.g. when avoiding same-type overlap.
				data_extent = toSizeT(layout_data_size);
				// `offset + 1` keeps the complete object large enough to contain the
				// byte whose address we used to distinguish this empty subobject.
				object_extent = std::max(object_extent, offset + 1);
			}
			if (placed_in_active_bitfield_unit) {
				layout_data_size = toSizeInBytes(std::max(toSizeT(layout_data_size), data_extent));
				total_size = toSizeInBytes(std::max(toSizeT(total_size), object_extent));
			} else {
				layout_data_size = toSizeInBytes(data_extent);
				total_size = toSizeInBytes(std::max(toSizeT(total_size), object_extent));
			}
		}
		if (!isZeroWidthBitfield(bitfield_width)) {
			alignment = std::max(alignment, effective_alignment);
		}
	}

	// StringHandle overload for addMemberFunction - Phase 7A
	void addMemberFunction(StringHandle function_name, ASTNode function_decl, AccessSpecifier access = AccessSpecifier::Public,
						   bool is_virtual = false, bool is_pure_virtual = false, bool is_override = false, bool is_final_func = false) {
		journalLegacyStructTypeInfoMemberFunctionsMutation(*this);
		auto& func = member_functions.emplace_back(function_name, function_decl, access, false, false);
		func.is_virtual = is_virtual;
		func.is_pure_virtual = is_pure_virtual;
		func.is_override = is_override;
		func.is_final = is_final_func;
		propagateAstProperties(func);
	}

	void addConstructor(ASTNode constructor_decl, AccessSpecifier access = AccessSpecifier::Public);

	void addDestructor(ASTNode destructor_decl, AccessSpecifier access = AccessSpecifier::Public, bool is_virtual = false) {
		StringBuilder sb;
		sb.append('~').append(StringTable::getStringView(getName()));
		StringHandle dtor_name_handle = StringTable::getOrInternStringHandle(sb.commit());
		journalLegacyStructTypeInfoMemberFunctionsMutation(*this);
		auto& dtor = member_functions.emplace_back(dtor_name_handle, destructor_decl, access, false, true);
		dtor.is_virtual = is_virtual;
		propagateAstProperties(dtor);
	}

	void addOperatorOverload(OverloadableOperator operator_kind, ASTNode function_decl, AccessSpecifier access = AccessSpecifier::Public,
							 bool is_virtual = false, bool is_pure_virtual = false, bool is_override = false, bool is_final_func = false) {
		StringBuilder sb;
		sb.append("operator").append(overloadableOperatorToString(operator_kind));
		StringHandle op_name_handle = StringTable::getOrInternStringHandle(sb.commit());
		journalLegacyStructTypeInfoMemberFunctionsMutation(*this);
		auto& func = member_functions.emplace_back(op_name_handle, function_decl, access, false, false, operator_kind);
		func.is_virtual = is_virtual;
		func.is_pure_virtual = is_pure_virtual;
		func.is_override = is_override;
		func.is_final = is_final_func;
		propagateAstProperties(func);
	}

	// Mark a constructor as deleted
	void markConstructorDeleted(DeletedConstructorFlags flags) {
		has_deleted_constructor = true;
		deleted_special_members |= flags;
	}

	// Mark an assignment operator as deleted
	void markAssignmentDeleted(bool is_move) {
		if (is_move) {
			has_deleted_move_assignment = true;
		} else {
			has_deleted_copy_assignment = true;
		}
	}

	// Mark destructor as deleted
	void markDestructorDeleted() {
		has_deleted_destructor = true;
	}

	// Check if default constructor is deleted
	bool isDefaultConstructorDeleted() const { return hasDeletedConstructorFlag(deleted_special_members, DeletedConstructorFlags::Default); }

	// Check if copy constructor is deleted
	bool isCopyConstructorDeleted() const { return hasDeletedConstructorFlag(deleted_special_members, DeletedConstructorFlags::Copy); }

	// Check if move constructor is deleted
	bool isMoveConstructorDeleted() const { return hasDeletedConstructorFlag(deleted_special_members, DeletedConstructorFlags::Move); }

	// Check if copy assignment is deleted
	bool isCopyAssignmentDeleted() const { return has_deleted_copy_assignment; }

	// Check if move assignment is deleted
	bool isMoveAssignmentDeleted() const { return has_deleted_move_assignment; }

	// Check if destructor is deleted
	bool isDestructorDeleted() const { return has_deleted_destructor; }

	// Check if finalization had errors
	bool hasFinalizationError() const { return !finalization_error_.empty(); }
	const std::string& getFinalizationError() const { return finalization_error_; }
	StructFinalizationErrorKind getFinalizationErrorKind() const { return finalization_error_kind_; }
	const SourceLocation& getFinalizationErrorLocation() const { return finalization_error_location_; }

	SizeInBits sizeInBits() const { return toBits(sizeInBytes()); }
	// Use this when later layout needs the furthest offset already reserved by either
	// ordinary member placement (`layout_data_size`) or complete-object extent tracking
	// (`total_size`) for zero-size [[no_unique_address]] empties at bumped offsets.
	size_t currentLayoutOffset() const {
		return std::max(toSizeT(total_size), toSizeT(layout_data_size));
	}

	SizeInBytes sizeInBytes() const {
		SizeInBytes size = toSizeInBytes(currentLayoutOffset());
		if (hasCompleteObjectLayout()) {
			enforceMinimumCompleteObjectSize(size, alignment);
		}
		return size;
	}

	bool hasCompleteObjectLayout() const {
		return layout_is_complete && !hasDependentOrIncompleteLayout();
	}

	SizeInBytes baseSubobjectSizeInBytes() const {
		// Base subobjects do NOT get the minimum-complete-object-size bump
		// (empty bases have size 0 as base subobjects per the Itanium ABI).
		// Use currentLayoutOffset() directly instead of sizeInBytes() which
		// applies enforceMinimumCompleteObjectSize.
		return non_virtual_size.is_set() ? non_virtual_size : toSizeInBytes(currentLayoutOffset());
	}

	static size_t alignLayoutSize(size_t size, size_t alignment_value) {
		return alignment_value == 0 ? size : ((size + alignment_value - 1) & ~(alignment_value - 1));
	}

	static bool isZeroWidthBitfield(const std::optional<size_t>& bitfield_width) {
		return bitfield_width.has_value() && *bitfield_width == 0;
	}

	bool hasDependentOrIncompleteLayout() const {
		if (has_deferred_base_classes) {
			return true;
		}

		for (const auto& member : members) {
			if (member.size == 0 && !isZeroWidthBitfield(member.bitfield_width)) {
				// [[no_unique_address]] empty members are intentionally zero-sized once
				// layout is finalized; that is not an incomplete/dependent layout.
				if (member.is_no_unique_address) {
					continue;
				}
				return true;
			}
		}

		return false;
	}

	static void enforceMinimumCompleteObjectSize(SizeInBytes& size, size_t alignment) {
		if (toSizeT(size) == 0) {
			size = toSizeInBytes(std::max<size_t>(alignment, 1));
		}
	}

	void advanceLayoutSize(size_t raw_layout_size, size_t raw_object_size, size_t min_alignment) {
		alignment = std::max(alignment, min_alignment);
		layout_data_size = toSizeInBytes(std::max(raw_layout_size, toSizeT(layout_data_size)));
		total_size = toSizeInBytes(std::max(raw_object_size, toSizeT(total_size)));
	}

	void finalizeLayoutSize(size_t raw_layout_size, size_t raw_object_size, size_t final_alignment) {
		alignment = final_alignment;
		layout_data_size = toSizeInBytes(raw_layout_size);
		total_size = toSizeInBytes(alignLayoutSize(std::max(raw_object_size, toSizeT(total_size)), alignment));
		layout_is_complete = true;
	}

	bool finalize() {
		// Build vtable first (if struct has virtual functions)
		if (!buildVTable()) {
			return false;  // Semantic error during vtable building
		}

		// Build RTTI information (after vtable, before layout)
		buildRTTI();

		// If custom alignment is specified, use it instead of natural alignment
		if (custom_alignment > 0) {
			alignment = custom_alignment;
		}

		// Add vptr if this struct has virtual functions
		if (has_vtable) {
			// vptr is at offset 0, size 8 (pointer size on x64)
			// Shift all existing members by 8 bytes
			for (auto& member : members) {
				member.offset += 8;
			}
			layout_data_size = toSizeInBytes(toSizeT(layout_data_size) + 8);
			total_size = toSizeInBytes(toSizeT(total_size) + 8);
			alignment = std::max(alignment, size_t(8));	// At least pointer alignment
		}

		// Pad struct to its alignment
		finalizeLayoutSize(toSizeT(layout_data_size), toSizeT(total_size), alignment);
		return true;
	}

	// Finalize with base classes - computes layout including base class subobjects
	// Returns false if semantic errors were detected
	bool finalizeWithBases();
	void addMembersWithAnonymousUnionGroups(std::vector<StructMember>& old_members);

	// Recalculate member offsets, size, and alignment from the current members.
	void recalculateLayout();

	bool isEmptyLayoutLike() const;
	bool hasCommonLeadingEmptyTypeAtOffset(const StructTypeInfo& candidate_info, size_t offset) const;

	// Build vtable for virtual functions (called during finalization)
	// Returns false if semantic errors were detected (e.g., overriding final function)
	bool buildVTable();

	// Rebuild virtual metadata after template member declarations are attached.
	bool rebuildVTable();

	// Update abstract flag based on pure virtual functions in vtable
	void updateAbstractFlag();

	// Build RTTI information for polymorphic classes (called during finalization)
	void buildRTTI();

	// Add a base class
	void addBaseClass(std::string_view base_name, TypeIndex base_type_index, AccessSpecifier access, bool is_virtual = false, bool is_deferred = false) {
		base_classes.emplace_back(base_name, base_type_index, access, is_virtual, 0, is_deferred);
	}

	void setDeferredTemplateBases(std::span<const DeferredTemplateBaseClassSpecifier> deferred_bases) {
		has_deferred_base_classes = !deferred_bases.empty();
		deferred_template_bases.clear();
		for (const auto& deferred_base : deferred_bases) {
			deferred_template_bases.push_back(DeferredTemplateBaseEntry(deferred_base));
		}
	}

	// Find static member by name
	const StructStaticMember* findStaticMember(StringHandle member_name) const {
		for (const auto& static_member : static_members) {
			if (static_member.getName() == member_name) {
				return &static_member;
			}
		}
		return nullptr;
	}
	StructStaticMember* findStaticMember(StringHandle member_name) {
		for (auto& static_member : static_members) {
			if (static_member.getName() == member_name) {
				return &static_member;
			}
		}
		return nullptr;
	}

	void addStaticMember(StringHandle member_name, TypeIndex type_index, size_t size, size_t member_alignment,
						 AccessSpecifier access, std::optional<ASTNode> initializer, CVQualifier cv_qual,
						 ReferenceQualifier ref_qual, int ptr_depth, bool is_array, std::span<const size_t> array_dimensions,
						 std::optional<ASTNode> declaration,
						 std::optional<SaveHandle> initializer_position, bool is_constexpr) {
		static_members.push_back(StructStaticMember(member_name, type_index, size, member_alignment, access, initializer, cv_qual, ref_qual, ptr_depth));
		if (declaration.has_value()) {
			static_members.back().setDeclaration(*declaration);
		}
		if (initializer_position.has_value()) {
			static_members.back().setInitializerPosition(*initializer_position);
		}
		static_members.back().setArrayInfo(is_array, array_dimensions);
		static_members.back().is_constexpr = is_constexpr;
	}

	void addStaticMember(StringHandle member_name, TypeIndex type_index, size_t size, size_t member_alignment,
						 AccessSpecifier access, std::optional<ASTNode> initializer, CVQualifier cv_qual,
						 ReferenceQualifier ref_qual, int ptr_depth, bool is_array, std::span<const size_t> array_dimensions,
						 std::optional<ASTNode> declaration,
						 std::optional<SaveHandle> initializer_position,
						 const TemplateDefinitionLookupContext& initializer_definition_lookup_context,
						 bool is_constexpr) {
		static_members.push_back(StructStaticMember(member_name, type_index, size, member_alignment, access, initializer, cv_qual, ref_qual, ptr_depth));
		if (declaration.has_value()) {
			static_members.back().setDeclaration(*declaration);
		}
		if (initializer_position.has_value()) {
			static_members.back().setInitializerPosition(*initializer_position);
		}
		static_members.back().setInitializerDefinitionLookupContext(initializer_definition_lookup_context);
		static_members.back().setArrayInfo(is_array, array_dimensions);
		static_members.back().is_constexpr = is_constexpr;
	}

	// Update an existing static member's initializer (used for lazy instantiation)
	// Returns true if the member was found and updated, false otherwise
	// Note: Uses linear search through static_members vector. This is acceptable because:
	// 1. Most structs have very few static members (typically 1-5)
	// 2. This function is only called once per lazy-instantiated member
	bool updateStaticMemberInitializer(StringHandle member_name, std::optional<ASTNode> initializer) {
		for (auto& static_member : static_members) {
			if (static_member.name == member_name) {
				static_member.initializer = initializer;
				static_member.normalized_init.reset();
				return true;
			}
		}
		return false;
	}

	bool updateStaticMemberInitializerWithMetadata(StringHandle member_name,
												   std::optional<ASTNode> initializer,
												   std::optional<ASTNode> declaration,
												   std::optional<SaveHandle> initializer_position) {
		for (auto& static_member : static_members) {
			if (static_member.name == member_name) {
				static_member.initializer = initializer;
				// Metadata is optional because some update paths only have initializer AST
				// while replay-capable paths also carry declaration/save-handle state.
				if (declaration.has_value()) {
					static_member.setDeclaration(*declaration);
				}
				if (initializer_position.has_value()) {
					static_member.setInitializerPosition(*initializer_position);
				}
				static_member.normalized_init.reset();
				return true;
			}
		}
		return false;
	}

	bool updateStaticMemberInitializerWithMetadata(StringHandle member_name,
												   std::optional<ASTNode> initializer,
												   std::optional<ASTNode> declaration,
												   std::optional<SaveHandle> initializer_position,
												   const TemplateDefinitionLookupContext& initializer_definition_lookup_context) {
		for (auto& static_member : static_members) {
			if (static_member.name == member_name) {
				static_member.initializer = initializer;
				// Metadata is optional because some update paths only have initializer AST
				// while replay-capable paths also carry declaration/save-handle state.
				if (declaration.has_value()) {
					static_member.setDeclaration(*declaration);
				}
				if (initializer_position.has_value()) {
					static_member.setInitializerPosition(*initializer_position);
				}
				static_member.setInitializerDefinitionLookupContext(initializer_definition_lookup_context);
				static_member.normalized_init.reset();
				return true;
			}
		}
		return false;
	}

	// Find member recursively through base classes
	std::optional<StructMember> findMemberRecursive(StringHandle member_name) const;

	// Find static member recursively through base classes
	// Returns a pair of the static member and the StructTypeInfo that defines it
	std::pair<const StructStaticMember*, const StructTypeInfo*> findStaticMemberRecursive(StringHandle member_name) const;

	// Find member function recursively through base classes.
	// Returns a pair of the first matching overload and the StructTypeInfo that defines it.
	std::pair<const StructMemberFunction*, const StructTypeInfo*> findMemberFunctionRecursive(StringHandle func_name) const;

	void set_custom_alignment(size_t align) {
		custom_alignment = align;
	}

	void set_pack_alignment(size_t align) {
		pack_alignment = align;
	}

	const StructMember* findMember(std::string_view member_name) const {
		StringHandle name_handle = StringTable::getOrInternStringHandle(member_name);
		for (const auto& member : members) {
			if (member.getName() == name_handle) {
				return &member;
			}
		}
		return nullptr;
	}

	// StringHandle overload for findMember - Phase 7A
	const StructMember* findMember(StringHandle member_name) const {
		for (const auto& member : members) {
			// Compare by handle directly for O(1) comparison
			if (member.getName() == member_name) {
				return &member;
			}
		}
		return nullptr;
	}

	// StringHandle overload for findMemberFunction - Phase 7A
	const StructMemberFunction* findMemberFunction(StringHandle func_name) const {
		for (const auto& func : member_functions) {
			// Compare by handle directly for O(1) comparison
			if (func.name == func_name) {
				return &func;
			}
		}
		return nullptr;
	}

	// Convenience overload that interns string_view
	const StructMemberFunction* findMemberFunction(std::string_view func_name) const {
		return findMemberFunction(StringTable::getOrInternStringHandle(func_name));
	}

	// Nested class support methods
	void addNestedClass(StructTypeInfo* nested) {
		if (nested) {
			nested_classes_.push_back(nested);
			nested->enclosing_class_ = this;
		}
	}

	void addNestedEnumIndex(TypeIndex enum_type_index) {
		nested_enum_indices_.push_back(enum_type_index);
	}

	std::span<const TypeIndex> getNestedEnumIndices() const {
		return nested_enum_indices_;
	}

	bool isNested() const {
		return enclosing_class_ != nullptr;
	}

	StructTypeInfo* getEnclosingClass() const {
		return enclosing_class_;
	}

	std::span<StructTypeInfo* const> getNestedClasses() const {
		return nested_classes_;
	}

	// Get fully qualified name (e.g., "Outer::Inner")
	StringHandle getQualifiedName() const {
		StringBuilder sb;
		if (enclosing_class_) {
			sb.append(StringTable::getStringView(enclosing_class_->getQualifiedName()));
			sb.append("::");
		}
		sb.append(StringTable::getStringView(getName()));
		return StringTable::getOrInternStringHandle(sb.commit());
	}

	// Find default constructor (no parameters)
	const StructMemberFunction* findDefaultConstructor() const;

	// Check if a parameter's type_index matches this struct's own type_index
	bool isOwnTypeIndex(TypeIndex param_type_index) const;

	// Auto-extract is_noexcept, is_const, is_volatile from the stored AST node
	// (FunctionDeclarationNode, ConstructorDeclarationNode, or DestructorDeclarationNode).
	// Called by addMemberFunction/addConstructor/addDestructor/addOperatorOverload so
	// callers never need to propagate these properties manually.
	static void propagateAstProperties(StructMemberFunction& mf);

	// Shared core: find a single copy or move constructor.
	// want_move=false  → lvalue-reference (copy ctor)
	// want_move=true   → rvalue-reference (move ctor)
	// include_implicit → whether compiler-generated ctors participate
	// Handles default arguments: a ctor like Foo(const Foo&, int=0) qualifies.
	const StructMemberFunction* findSameTypeConstructorCore(
		bool want_move,
		bool include_implicit) const;

	// Find copy constructor (takes const Type& or Type&).
	// By default this only returns user-declared constructors; pass
	// include_implicit=true to also consider implicitly generated special members.
	const StructMemberFunction* findCopyConstructor(bool include_implicit = false) const;

	// Find move constructor (takes Type&&).
	// By default this only returns user-declared constructors; pass
	// include_implicit=true to also consider implicitly generated special members.
	const StructMemberFunction* findMoveConstructor(bool include_implicit = false) const;

	// Collect constructor candidates matching argument count.
	OverloadVector<const StructMemberFunction*, 4>
	getConstructorsByParameterCount(size_t parameter_count, bool skip_implicit) const;

	// Find destructor
	const StructMemberFunction* findDestructor() const {
		for (const auto& func : member_functions) {
			if (func.is_destructor) {
				return &func;
			}
		}
		return nullptr;
	}

	// Check if any constructor exists (user-defined)
	bool hasAnyConstructor() const {
		for (const auto& func : member_functions) {
			if (func.is_constructor) {
				return true;
			}
		}
		return false;
	}

	bool isAggregate() const {
		if (hasUserDeclaredConstructor() || has_vtable || !virtual_bases.empty()) {
			return false;
		}
		for (const auto& member : members) {
			if (member.access != AccessSpecifier::Public) {
				return false;
			}
		}
		for (const auto& base_class : base_classes) {
			if (base_class.access != AccessSpecifier::Public || base_class.is_virtual) {
				return false;
			}
		}
		return true;
	}

	bool hasConstructor() const {
		// Check for explicit constructors OR if we need to generate a trivial default constructor
		return findDefaultConstructor() != nullptr || needs_default_constructor;
	}

	bool hasCopyConstructor() const {
		return findCopyConstructor() != nullptr;
	}

	bool hasMoveConstructor() const {
		return findMoveConstructor() != nullptr;
	}

	// Find copy assignment operator (operator= taking const Type& or Type& parameter).
	// By default this only returns user-declared operators; pass include_implicit=true
	// to also consider implicitly generated special members.
	const StructMemberFunction* findCopyAssignmentOperator(bool include_implicit = false) const;

	// Find move assignment operator (operator= taking Type&& parameter).
	// By default this only returns user-declared operators; pass include_implicit=true
	// to also consider implicitly generated special members.
	const StructMemberFunction* findMoveAssignmentOperator(bool include_implicit = false) const;

	bool hasCopyAssignmentOperator() const {
		return findCopyAssignmentOperator() != nullptr;
	}

	bool hasMoveAssignmentOperator() const {
		return findMoveAssignmentOperator() != nullptr;
	}

	bool hasDestructor() const {
		return findDestructor() != nullptr;
	}

	// Check if the class has any user-defined constructor
	bool hasUserDefinedConstructor() const;
	bool hasUserDeclaredConstructor() const;

	// Check if any member has a default initializer (e.g., "int x = 5;")
	// This is important because implicit default constructors must be called
	// to initialize these members.
	bool hasDefaultMemberInitializers() const {
		for (const auto& member : members) {
			if (member.default_initializer.has_value()) {
				return true;
			}
		}
		return false;
	}

	// Check if the class has a user-defined destructor
	// Note: In FlashCpp's type system, destructors are only stored in member_functions
	// if explicitly declared by the user, so hasDestructor() == hasUserDefinedDestructor()
	bool hasUserDefinedDestructor() const {
		return hasDestructor();
	}

	// Check if this is a standard-layout type
	bool isStandardLayout() const {
		// Standard layout requires:
		// 1. No virtual functions or virtual base classes
		// 2. All non-static data members have the same access control
		// 3. No non-static data members of reference type
		if (has_vtable)
			return false;
		if (members.empty())
			return true;

		AccessSpecifier first_access = members[0].access;
		for (const auto& member : members) {
			if (member.access != first_access) {
				return false;
			}
		}
		return true;
	}
};

// Enumerator information
struct Enumerator {
	StringHandle name;
	long long value;	 // Enumerator value (always an integer)

	Enumerator(StringHandle n, long long v)
		: name(n), value(v) {}

	StringHandle getName() const {
		return name;
	}
};

// Enum type information
struct EnumTypeInfo {
	StringHandle name;
	const EnumDeclarationNode* declaration_node = nullptr;
	bool is_scoped;					// true for enum class, false for enum
	TypeCategory underlying_type;	  // Underlying type category (default: Int)
	SizeInBits underlying_size;	  // Size in bits of underlying type
	std::vector<Enumerator> enumerators;

	EnumTypeInfo(StringHandle n, bool scoped, TypeCategory underlying, SizeInBits size)
		: name(n), is_scoped(scoped), underlying_type(underlying), underlying_size(size) {}

	// Convenience: default underlying type is Int/32-bit
	explicit EnumTypeInfo(StringHandle n, bool scoped)
		: EnumTypeInfo(n, scoped, TypeCategory::Int, SizeInBits{32}) {}

	StringHandle getName() const {
		return name;
	}

	SizeInBits sizeInBits() const { return underlying_size; }
	SizeInBytes sizeInBytes() const { return toBytesCeil(underlying_size); }

	void addEnumerator(StringHandle enumerator_name, long long value) {
		enumerators.emplace_back(enumerator_name, value);
	}

	const Enumerator* findEnumerator(StringHandle name_str) const {
		for (const auto& enumerator : enumerators) {
			if (enumerator.getName() == name_str) {
				return &enumerator;
			}
		}
		return nullptr;
	}

	long long getEnumeratorValue(StringHandle name_str) const {
		const Enumerator* e = findEnumerator(name_str);
		return e ? e->value : 0;
	}
};

// Bundles a namespace and an unqualified identifier so they always travel together.
// Used by TypeInfo to track the source namespace of template instantiations.
// This models namespace qualification only; it is not suitable for nested class/member-owner
// names like "ns::Outer::Inner" where part of the qualification may be class scope rather than
// namespace scope.
struct QualifiedIdentifier {
	NamespaceHandle namespace_handle;  // hierarchical namespace, GLOBAL_NAMESPACE for global
	StringHandle identifier_handle;	// unqualified name, e.g. "vector"

	bool valid() const { return identifier_handle.handle != 0; }
	bool hasNamespace() const { return namespace_handle.isValid() && !namespace_handle.isGlobal(); }

	// Construct from a StringHandle — resolves to string_view and delegates.
	static QualifiedIdentifier fromQualifiedName(
		StringHandle name,
		NamespaceHandle current_ns) {
		return fromQualifiedName(StringTable::getStringView(name), current_ns);
	}

	// Construct from a possibly-qualified name like "std::vector".
	// current_ns is the namespace the code is being parsed in — used to resolve
	// unqualified names so the namespace context is never lost.
	static QualifiedIdentifier fromQualifiedName(
		std::string_view name,
		NamespaceHandle current_ns) {
		QualifiedIdentifier result;
		size_t pos = name.rfind("::");
		if (pos != std::string_view::npos) {
			std::string_view ns_part = name.substr(0, pos);
			// Walk namespace path components (supports nested like "std::chrono")
			NamespaceHandle ns = NamespaceRegistry::GLOBAL_NAMESPACE;
			size_t start = 0;
			while (start < ns_part.size()) {
				size_t sep = ns_part.find("::", start);
				std::string_view component = (sep == std::string_view::npos)
												 ? ns_part.substr(start)
												 : ns_part.substr(start, sep - start);
				ns = gNamespaceRegistry.getOrCreateNamespace(ns,
															 StringTable::getOrInternStringHandle(component));
				start = (sep == std::string_view::npos) ? ns_part.size() : sep + 2;
			}
			result.namespace_handle = ns;
			result.identifier_handle = StringTable::getOrInternStringHandle(name.substr(pos + 2));
		} else {
			result.namespace_handle = current_ns;
			result.identifier_handle = StringTable::getOrInternStringHandle(name);
		}
		return result;
	}
};

// Extract the simple class/template base name used for same-type matching.
// Strips any leading namespace qualification and any trailing '$...' suffix
// that encodes pattern / instantiation metadata in registered type names.
inline std::string_view simpleBaseName(std::string_view name) {
	if (size_t pos = name.rfind("::"); pos != std::string_view::npos) {
		name.remove_prefix(pos + 2);
	}
	if (size_t pos = name.find('$'); pos != std::string_view::npos) {
		name = name.substr(0, pos);
	}
	return name;
}

// C++20 [temp.local]: two spellings name the same injected-class-name identity
// when their simple base names match (ignore namespace qualification and any
// compiler `$hash` specialization suffix).
inline bool namesSameInjectedClassIdentity(std::string_view left, std::string_view right) {
	return simpleBaseName(left) == simpleBaseName(right);
}

inline bool namesSameInjectedClassIdentity(StringHandle left, StringHandle right) {
	if (!left.isValid() || !right.isValid()) {
		return false;
	}
	return namesSameInjectedClassIdentity(
		StringTable::getStringView(left),
		StringTable::getStringView(right));
}

// Phase 4: Explicit placeholder kind replaces string-level heuristics (e.g., name.find("::"))
// for detecting dependent placeholder categories.  Every TypeInfo created as a
// dependent placeholder stamps one of these values so that SFINAE viability checks,
// alias resolution, expression substitution, and lazy member lookup can branch on
// typed state instead of inspecting the name for "::".
enum class DependentPlaceholderKind : uint8_t {
	// Not a dependent placeholder — either a fully materialized type or not
	// an incomplete instantiation at all.
	None = 0,

	// A template instantiation whose arguments are dependent (e.g., vector<T>)
	// but which does NOT involve a nested member access.
	DependentArgs,

	// A dependent qualified member-type placeholder (e.g., enable_if<B>::type,
	// Op<T>::value_type).  The name contains "::" because it encodes
	// "Base::member", but that should be tested via this flag, not string ops.
	DependentMemberType,

	// A registered type-like template parameter declared with an ellipsis.
	TemplateParameterPack,
};

// Phase 5: Placeholder for binding storage in InstantiationContext
// (Will be replaced with actual struct later after TypeInfo is defined)

struct TypeInfo {
	TypeInfo() = default;
	TypeInfo(StringHandle name, TypeIndex idx, int fallback_size_bits)
		: name_(name), type_index_(idx), registered_type_index_(idx), fallback_size_bits_(fallback_size_bits) {
	}

	StringHandle name_;	// Pure StringHandle — qualified name baked in (e.g., "ns::Foo")
	NamespaceHandle namespace_handle_;  // Namespace this type was declared in (default: INVALID = not yet set)
	TypeIndex type_index_;
	TypeIndex registered_type_index_;

	// True if this type was created with unresolved template args (set directly at placeholder creation sites)
	bool is_incomplete_instantiation_ = false;

	// Phase 4: explicit placeholder classification — replaces string heuristics.
	DependentPlaceholderKind placeholder_kind_ = DependentPlaceholderKind::None;

	// True if this TypeInfo entry was registered via register_type_alias (typedef / using alias)
	bool is_type_alias_ = false;

	// Pointers into gStructTypeInfos / gEnumTypeInfos cold arenas (nullptr = none).
	// Keeps StructTypeInfo / EnumTypeInfo payloads out of every TypeInfo row.
	StructTypeInfo* struct_info_ = nullptr;
	EnumTypeInfo* enum_info_ = nullptr;

	// Generic fallback size in bits for aliases, incomplete types, and forward declarations.
	// Struct layout remains authoritative in StructTypeInfo::total_size.
	int fallback_size_bits_ = 0;	// Changed from unsigned char to int for large types

	// For aliases, preserve the original aliased type specifier so consumers can
	// recover array/pointer/reference metadata by following the alias chain.
	std::unique_ptr<TypeSpecifierNode> alias_type_spec_;

	// Preserve dependent decltype operands so deferred alias/template
	// materialization can re-evaluate them after substitution.
	std::optional<ASTNode> deferred_decltype_expression_;

	// For template instantiations: store metadata to avoid name parsing
	// If base_template_ is valid, this type is a template instantiation
	QualifiedIdentifier base_template_;	// e.g., {std, "vector"} for std::vector<int>

	// Lightweight storage for template argument type indices (avoids TemplateTypeArg dependency)
	// For type arguments: stores TypeIndex (index into gTypeInfo)
	// For non-type arguments: stores the value directly (supports int64_t, double, StringHandle)
	struct TemplateArgInfoColdPayload {
		std::optional<FunctionSignature> function_signature;
		std::optional<ASTNode> dependent_expr;
		// Canonical enclosing specialization for a template-owned template-template
		// argument. Kept out of the hot TemplateArgInfo because it is rare.
		TypeId template_owner_specialization{};
	};

	struct TemplateArgInfo {
		static constexpr uint32_t kNoColdPayload = UINT32_MAX;

		TypeIndex type_index;		// Carries both gTypeInfo slot and TypeCategory
		TemplateVector<CVQualifier, 4> pointer_cv_qualifiers;
		size_t pointer_depth;		  // Pointer indirection level
		CVQualifier cv_qualifier;  // cv-qualifiers on the argument
		ReferenceQualifier ref_qualifier;
		std::variant<int64_t, double, StringHandle> value;	// For non-type arguments
		bool is_value;		   // true if this is a non-type argument
		bool is_pack;
		bool is_array;
		bool pointee_array_declarator = false;
		// [dcl.array]/1: an omitted outermost bound (T[][N]) is not a missing
		// extent. The known inner extents stay in array_dimensions.
		bool has_unsized_outer_array_dimension = false;
		FlashCpp::NonTypeValueIdentityKind nttp_kind = FlashCpp::NonTypeValueIdentityKind::Integral;
		TemplateVector<size_t, 2> array_dimensions;  // All dimension sizes (e.g., {3, 4} for T[3][4])
		TemplateVector<StringHandle, 2> array_dimension_parameter_names; // Direct dependent bound for each dimension, if any
		std::vector<DeclaratorComponent> ordered_declarator;
		StringHandle dependent_name;	 // Name of the dependent template parameter (for inner deduction)
		bool is_template_template_arg;  // true if this is a template template argument
		StringHandle template_name;  // Name of the template for template-template arguments
		// Published primary identity for template-template arguments; spelling
		// remains a lookup key only.
		TemplateDeclId template_decl_id{};
		MemberPointerKind member_pointer_kind;  // Distinguish member function vs data pointers
		StringHandle member_class_name;  // Declaring class for pointer-to-member types
		const StructDeclarationNode* injected_class_declaration = nullptr;
		// Explicit NTTP identity fields — keep the TemplateTypeArg↔TemplateArgInfo roundtrip
		// lossless without inferring the kind from TypeCategory or ref_qualifier.
		// Only meaningful when is_value == true.
		CanonicalValueBinding class_value_binding{};
		StringHandle nttp_entity_name;                 // Entity name for pointer/reference/function-pointer NTTPs
		EntityId nttp_object_target{};                 // Published target identity for non-null object pointers
		TypeId nttp_address_source{};          // Target function type or source member pointer value, selected by nttp_kind
		StringHandle nttp_member_name;                 // Member name for member-pointer NTTPs
		int64_t nttp_pointer_offset;                   // Object-pointer element offset or member-pointer value offset
		FlashCpp::StructuralClassValue* structural_value = nullptr;
		// Source expression identity shared by dependent and non-integral Spec
		// arguments.
		// Concrete integral import uses the converted type/value instead.
		ExprId nttp_expr{};

		// Index into gTemplateArgInfoColdPayloads for rare fat fields (~function sig / dependent expr).
		uint32_t cold_payload_index_ = kNoColdPayload;

		TemplateArgInfo();
		TemplateArgInfo(const TemplateArgInfo& other);
		TemplateArgInfo(TemplateArgInfo&& other) noexcept;
		TemplateArgInfo& operator=(const TemplateArgInfo& other);
		TemplateArgInfo& operator=(TemplateArgInfo&& other) noexcept;
		~TemplateArgInfo() = default;

		const std::optional<FunctionSignature>& function_signature() const;
		std::optional<FunctionSignature>& function_signature();
		const std::optional<ASTNode>& dependent_expr() const;
		std::optional<ASTNode>& dependent_expr();
		TypeId template_owner_specialization() const;
		void set_template_owner_specialization(TypeId type);
		void resetColdPayload();

		// Backward-compatible accessor: returns the first (outermost) array dimension if the type
		// is a 1-D or multi-dimensional array, or nullopt if it is not an array.
		// NOTE: For multi-dimensional arrays this is intentionally lossy — it returns only the first
		// dimension and drops the rest.  Callers that need all dimensions must use array_dimensions directly.
		std::optional<size_t> array_size() const {
			return array_dimensions.empty() ? std::nullopt : std::optional<size_t>(array_dimensions[0]);
		}

		// Category accessor (delegates to type_index.category())
		TypeCategory category() const noexcept { return type_index.category(); }
		// TypeCategory accessor (replaces legacy Type accessor)
		TypeCategory typeEnum() const noexcept { return type_index.category(); }

		// Helper methods for value access
		int64_t intValue() const { return FlashCpp::get_if<int64_t>(value); }
		double doubleValue() const { return FlashCpp::get_if<double>(value); }
		StringHandle stringValue() const { return FlashCpp::get_if<StringHandle>(value); }
	};

	using TemplateArgInfoVector = FlashCpp::OutOfLineVector<TemplateArgInfo>;
	using TemplateArgInfoSingleVector = TemplateVector<TemplateArgInfo, 1>;

	struct DependentQualifiedNameRecord {
		enum class OwnerKind : uint8_t {
			TemplateParameter,
			DependentInstantiation,
			CurrentInstantiation,
			UnknownSpecialization
		};

		struct Member {
			StringHandle name;
			FlashCpp::OutOfLineVector<TemplateArgInfo> template_arguments;
			bool has_template_arguments;
			bool has_template_keyword;

			Member()
				: has_template_arguments(false),
				  has_template_keyword(false) {}

			Member(const Member&) = default;
			Member(Member&&) noexcept = default;
			Member& operator=(const Member&) = default;
			Member& operator=(Member&&) noexcept = default;
		};

		OwnerKind owner_kind;
		StringHandle owner_name;
		TypeIndex owner_type;
		const StructDeclarationNode* current_instantiation_declaration = nullptr;
		FlashCpp::OutOfLineVector<TemplateArgInfo> owner_template_arguments;
		FlashCpp::OutOfLineVector<Member> member_chain;
		bool names_current_instantiation;

		template <typename Range>
		static FlashCpp::OutOfLineVector<TemplateArgInfo> makeTemplateArgStorage(Range&& range) {
			return FlashCpp::OutOfLineVector<TemplateArgInfo>(std::make_move_iterator(range.begin()), std::make_move_iterator(range.end()));
		}

		DependentQualifiedNameRecord()
			: owner_kind(OwnerKind::UnknownSpecialization),
			  names_current_instantiation(false) {}

		DependentQualifiedNameRecord(const DependentQualifiedNameRecord&) = default;
		DependentQualifiedNameRecord(DependentQualifiedNameRecord&&) noexcept = default;
		DependentQualifiedNameRecord& operator=(const DependentQualifiedNameRecord&) = default;
		DependentQualifiedNameRecord& operator=(DependentQualifiedNameRecord&&) noexcept = default;
	};

 // Canonical template environment owned by instantiated types.
 // Stores parameter identities, diagnostic names, and concrete arguments so
 // later phases can resolve template bindings without registry-name lookup.
 // For nested types inside a template instantiation, `parent` points to the
 // enclosing type's context.
	static constexpr uint32_t kNoTemplateArgs = UINT32_MAX;

	struct InstantiationContext {
		struct Binding {
			StringHandle name;
			TypeIndex parameter_type_index;
			TemplateArgInfoSingleVector args;
			uint8_t kind = 0; // TemplateParameterKind as uint8
			bool is_pack = false;
		};

		TemplateVector<Binding, 4> bindings;
		const InstantiationContext* parent = nullptr; // Enclosing type's context (for nesting)

		// Legacy fields for compatibility (populated in parallel during transition)
		TemplateParamNameVector param_names; // Template parameter names (e.g., "T", "U")
		uint32_t param_args_index = kNoTemplateArgs;

		const TemplateArgInfoVector& param_args() const;

		// Phase 5 accessors
		bool hasInstantiationContextBindings() const { return !bindings.empty(); }
		size_t getInstantiationContextBindingsCount() const { return bindings.size(); }
	};

	// Keeps TemplateArgInfoVector (~1.2KB) out of every TypeInfo row.
	uint32_t template_args_index_ = kNoTemplateArgs;

	// Index into gDependentQualifiedNameRecords. UINT32_MAX = none.
	// Keeps the fat DependentQualifiedNameRecord (~6KB) out of every TypeInfo row.
	static constexpr uint32_t kNoDependentQualifiedName = UINT32_MAX;
	uint32_t dependent_qualified_name_index_ = kNoDependentQualifiedName;

	// Index into gInstantiationContexts. UINT32_MAX = none.
	// Keeps InstantiationContext out of every TypeInfo row.
	static constexpr uint32_t kNoInstantiationContext = UINT32_MAX;
	uint32_t instantiation_context_index_ = kNoInstantiationContext;

	StringHandle name() const {
		return name_;
	};

	// Namespace this type was declared in
	NamespaceHandle namespaceHandle() const { return namespace_handle_; }
	void setNamespaceHandle(NamespaceHandle ns) {
		journalLegacyTypeInfoInPlaceMutation(*this);
		namespace_handle_ = ns;
	}

	// Helper methods for template instantiations
	bool isTemplateInstantiation() const { return base_template_.valid(); }
	// True when this TypeInfo claims a class-template specialization identity
	// (or an incomplete placeholder registered under that identity) but does not
	// yet own published StructTypeInfo. Such entries must not suppress real
	// [temp.inst] completion — they are upgraded in place.
	//
	// Mid-flight Struct instantiations (category == Struct, StructInfo not yet
	// attached) must return false here so the type-map cache hit can suppress
	// recursive re-entry while the first instantiation finishes.
	bool needsClassTemplateLayoutCompletion() const {
		if (getStructInfo() != nullptr || category() == TypeCategory::Struct) {
			return false;
		}
		if (is_incomplete_instantiation_ ||
			placeholder_kind_ != DependentPlaceholderKind::None) {
			return true;
		}
		if (isTemplateInstantiation() && category() == TypeCategory::UserDefined) {
			return true;
		}
		// Some stubs are registered under the final `$hash` instantiation name
		// without stamping template-instantiation metadata yet.
		if (category() == TypeCategory::UserDefined && name_.isValid()) {
			std::string_view type_name = StringTable::getStringView(name_);
			if (type_name.find('$') != std::string_view::npos) {
				return true;
			}
		}
		return false;
	}
	StringHandle baseTemplateName() const { return base_template_.identifier_handle; }
	NamespaceHandle sourceNamespace() const { return base_template_.namespace_handle; }
	// Published primary of a class-template instantiation, including dependent
	// placeholders that have no declaration node yet. It is a declaration
	// identity, never a spelling, generated `$hash`, AST address or type slot.
	// The owner arguments stay on the template-instantiation metadata; a
	// dependent argument cannot compose a concrete canonical value and fails
	// closed at import, so only the primary is published here.
	TemplateDeclId published_class_primary_{};
	TemplateDeclId publishedClassTemplatePrimary() const { return published_class_primary_; }
	void setPublishedClassTemplatePrimary(TemplateDeclId id) {
		journalLegacyTypeInfoInPlaceMutation(*this);
		published_class_primary_ = id;
	}
	const TemplateArgInfoVector& templateArgs() const;
	void clearTemplateArgs();
	bool hasDependentQualifiedName() const;
	const DependentQualifiedNameRecord* dependentQualifiedName() const;
	void clearDependentQualifiedName();
	void setDependentQualifiedName(DependentQualifiedNameRecord record);

	// Access the type-owned instantiation context (may be null).
	const InstantiationContext* instantiationContext() const;
	bool hasInstantiationContext() const { return instantiation_context_index_ != kNoInstantiationContext; }
	void clearInstantiationContext() {
		journalLegacyTypeInfoInPlaceMutation(*this);
		instantiation_context_index_ = kNoInstantiationContext;
	}
	const TemplateArgInfo* findLegacyInstantiationArgByName(std::string_view param_name) const {
		for (const auto* inst_ctx = instantiationContext(); inst_ctx; inst_ctx = inst_ctx->parent) {
			const auto& args = inst_ctx->param_args();
			size_t param_count = inst_ctx->param_names.size();
			if (args.size() < param_count) {
				param_count = args.size();
			}
			for (size_t param_index = 0; param_index < param_count; ++param_index) {
				if (StringTable::getStringView(inst_ctx->param_names[param_index]) == param_name) {
					return &args[param_index];
				}
			}
		}
		return nullptr;
	}
	TypeIndex registeredTypeIndex() const { return registered_type_index_.is_valid() ? registered_type_index_ : type_index_; }
	const TypeSpecifierNode* aliasTypeSpecifier() const { return alias_type_spec_.get(); }
	const ASTNode* deferredDecltypeExpression() const {
		return deferred_decltype_expression_.has_value() ? &*deferred_decltype_expression_ : nullptr;
	}

	void setTemplateInstantiationInfo(QualifiedIdentifier base_template, TemplateArgInfoVector args, TemplateDeclId published_primary);

	void clearAliasTypeSpecifier();
	void setAliasTypeSpecifier(const TypeSpecifierNode& type_spec);
	void clearDeferredDecltypeExpression();
	void setDeferredDecltypeExpression(const ASTNode& expr);

	// Set the type-owned instantiation context for template instantiations.
	void setInstantiationContext(TemplateParamNameVector param_names,
								 TemplateArgInfoVector param_args,
								 const InstantiationContext* parent);
	void setInstantiationContext(TemplateParamNameVector param_names,
								 TemplateVector<TypeIndex, 4> parameter_type_indices,
								 TemplateArgInfoVector param_args,
								 const InstantiationContext* parent);
	void setInstantiationContextFromEnvironment(const TemplateEnvironment& environment, std::span<const TemplateParameterNode> params,
		const InstantiationContext* parent);

	// Returns the TypeCategory embedded in type_index_.
	TypeCategory category() const {
		return type_index_.category();
	}

	// Helper methods for struct types
	bool isStruct() const { return category() == TypeCategory::Struct; }
	bool hasStructInfo() const { return struct_info_ != nullptr; }
	const StructTypeInfo* getStructInfo() const { return struct_info_; }
	StructTypeInfo* getStructInfo() { return struct_info_; }

	// Pre-allocate StructTypeInfo in gStructTypeInfos. Does NOT publish via
	// struct_info_ — call attachStructInfo() once the payload is complete so
	// incomplete types stay invisible to lookup (e.g. member typedefs during
	// template instantiation).
	StructTypeInfo& emplaceStructInfo(StringHandle n, AccessSpecifier default_acc, bool union_type,
									  NamespaceHandle ns);
	// Publish an arena-allocated StructTypeInfo on this TypeInfo.
	void attachStructInfo(StructTypeInfo& info);
	// emplaceStructInfo + attachStructInfo — use when the payload is immediately
	// ready for lookup (or will be mutated while already published).
	StructTypeInfo& createStructInfo(StringHandle n, AccessSpecifier default_acc, bool union_type,
									 NamespaceHandle ns);
	// Move a stack-built or copied StructTypeInfo into the arena and attach it.
	void setStructInfo(StructTypeInfo info);
	// Re-bind owning TypeIndex onto constructors (safe to call after attach once
	// all constructors have been added; redundant with addConstructor when
	// own_type_index_ was already set at emplace time).
	void bindStructInfoOwnership();
	void clearStructInfo() {
		journalLegacyTypeInfoInPlaceMutation(*this);
		struct_info_ = nullptr;
	}

	// Helper methods for enum types
	bool isEnum() const { return category() == TypeCategory::Enum; }
	bool hasEnumInfo() const { return enum_info_ != nullptr; }
	const EnumTypeInfo* getEnumInfo() const { return enum_info_; }
	EnumTypeInfo* getEnumInfo() { return enum_info_; }

	// Pre-allocate EnumTypeInfo in gEnumTypeInfos and attach it.
	EnumTypeInfo& createEnumInfo(StringHandle n, bool scoped);
	// Move a stack-built or copied EnumTypeInfo into the arena and attach it.
	void setEnumInfo(EnumTypeInfo info);
	void clearEnumInfo() {
		journalLegacyTypeInfoInPlaceMutation(*this);
		enum_info_ = nullptr;
	}

	SizeInBits sizeInBits() const {
		if (const StructTypeInfo* struct_info = getStructInfo()) {
			return struct_info->sizeInBits();
		}
		if (const EnumTypeInfo* enum_info = getEnumInfo()) {
			return enum_info->sizeInBits();
		}
		return SizeInBits{fallback_size_bits_};
	}

	SizeInBytes sizeInBytes() const {
		if (const StructTypeInfo* struct_info = getStructInfo()) {
			return struct_info->sizeInBytes();
		}
		SizeInBits bits = sizeInBits();
		return bits.is_set() ? toBytesCeil(bits) : SizeInBytes{};
	}

	bool hasStoredSize() const {
		return sizeInBits().is_set();
	}

	// Classification helpers delegated through type_index_.
	TypeCategory typeEnum() const { return category(); }
	TypeCategory resolvedType() const { return category(); }
	// isStructLike: true when this type (or the underlying type of an alias)
	// is Struct or UserDefined.  register_type_alias stores the underlying
	// TypeIndex (not the alias slot), so category() already returns the
	// underlying category for aliases — no separate alias branch needed.
	bool isStructLike() const { return is_struct_type(category()); }
	bool isVoid() const { return category() == TypeCategory::Void; }
	bool isPrimitive() const { return is_primitive_type(category()); }
	bool needsTypeIndex() const { return needs_type_index(category()); }
	bool isTemplatePlaceholder() const { return category() == TypeCategory::Template; }
	bool isTypeAlias() const { return is_type_alias_; }

	// Phase 4: explicit placeholder queries (replace string heuristics like name.find("::"))
	bool isDependentMemberType() const { return placeholder_kind_ == DependentPlaceholderKind::DependentMemberType; }
	bool isDependentPlaceholder() const { return placeholder_kind_ != DependentPlaceholderKind::None; }
	bool isTemplateParameterPack() const { return placeholder_kind_ == DependentPlaceholderKind::TemplateParameterPack; }
};

using TemplateArgInfoVector = TypeInfo::TemplateArgInfoVector;
using TemplateArgInfoSingleVector = TypeInfo::TemplateArgInfoSingleVector;

struct TemplateEnvironmentSnapshotNode;
void journalOuterTemplateBindingRewrite(void* owner, TemplateParamNameVector& names, TemplateArgInfoVector& args,
	const TemplateEnvironmentSnapshotNode*& snapshot_node);
void journalOuterTemplateBindingRewrite(void* owner, TemplateParamNameVector& names, TemplateArgInfoVector& args);

// Cold arena for DependentQualifiedNameRecord. Indices are stable; chunks stay packed
// for linear/scattered reads without a unique_ptr malloc per record.
uint32_t storeDependentQualifiedNameRecord(TypeInfo::DependentQualifiedNameRecord record);
const TypeInfo::DependentQualifiedNameRecord* getDependentQualifiedNameRecord(uint32_t index);
size_t getDependentQualifiedNameRecordCount();

// Cold arena for TypeInfo template-argument lists (TemplateArgInfoVector).
uint32_t storeTypeInfoTemplateArgs(TemplateArgInfoVector args);
const TemplateArgInfoVector& getTypeInfoTemplateArgs(uint32_t index);
size_t getTypeInfoTemplateArgsCount();

// Cold arena for rare TemplateArgInfo payloads (function signature / dependent expr).
uint32_t storeTemplateArgInfoColdPayload(TypeInfo::TemplateArgInfoColdPayload payload);
const TypeInfo::TemplateArgInfoColdPayload* getTemplateArgInfoColdPayload(uint32_t index);
TypeInfo::TemplateArgInfoColdPayload* getTemplateArgInfoColdPayloadMut(uint32_t index);
uint32_t cloneTemplateArgInfoColdPayload(uint32_t index);
size_t getTemplateArgInfoColdPayloadCount();

// Cold arena for TypeInfo::InstantiationContext.
uint32_t storeInstantiationContext(TypeInfo::InstantiationContext ctx);
const TypeInfo::InstantiationContext* getInstantiationContext(uint32_t index);
TypeInfo::InstantiationContext* getInstantiationContextMut(uint32_t index);
size_t getInstantiationContextCount();

// Cold arenas for StructTypeInfo / EnumTypeInfo payloads.
size_t getStructTypeInfoCount();
size_t getEnumTypeInfoCount();

// Returned by add_user_type / add_function_type / add_struct_type / add_enum_type /
// register_type_alias so callers can capture both the TypeInfo reference AND the
// freshly-minted TypeIndex (with category already embedded) in one call.
struct TypeCreationResult {
	TypeInfo& info;
	TypeIndex index;
	// Implicit conversion to TypeInfo& for backward-compat with sites that do:
	//   TypeInfo& x = add_struct_type(...);
	operator TypeInfo&() const noexcept { return info; }
};

// Custom hash and equality for heterogeneous lookup with string_view
struct StringHash {
	// No transparent lookup - all keys must be StringHandle
	size_t operator()(StringHandle sh) const {
		// Use identity hash - the handle value is already well-distributed
		return std::hash<uint32_t>{}(sh.handle);
	}
};

struct StringEqual {
	// No transparent lookup - all keys must be StringHandle
	bool operator()(StringHandle lhs, StringHandle rhs) const {
		return lhs.handle == rhs.handle;
	}
};

// --- Type table accessor API (Milestone 6 / Option D Step 0) ---
// Use these instead of accessing gTypeInfo / gTypesByName / gNativeTypes directly.
const TypeInfo& getTypeInfo(TypeIndex idx);		// read-only; asserts idx in range
TypeInfo& getTypeInfoMut(TypeIndex idx);	 // mutable; asserts idx in range
const TypeInfo* tryGetTypeInfo(TypeIndex idx);	   // nullable lookup; returns nullptr for invalid/out-of-range
TypeInfo* tryGetTypeInfoMut(TypeIndex idx); // nullable lookup; returns nullptr for invalid/out-of-range
const TypeInfo* findTypeByName(StringHandle name); // returns nullptr if not found
const TypeInfo* findNativeType(TypeCategory cat);  // returns nullptr if not found
TypeIndex nativeTypeIndex(TypeCategory cat);	 // real gTypeInfo slot for native types; TypeIndex{0,cat} for non-native
size_t getTypeInfoCount();				   // replaces gTypeInfo.size()

// Native-test reset for the legacy type-table storage. Production code uses
// the accessor API above rather than manipulating the backing containers.
void clearLegacyTypeTablesForTesting();

// Candidate-local publication journal for the legacy type registry. Rollback
// restores pre-existing TypeInfo rows touched through getTypeInfoMut,
// tryGetTypeInfoMut, or the TypeInfo mutator API, then removes newly published
// rows and name/native bindings. Direct field writes that bypass those entry
// points remain outside this boundary. Nesting is LIFO. A committed child is
// still undone by an outer rollback.
using LegacyTypeRegistryJournalMark = size_t;
LegacyTypeRegistryJournalMark beginLegacyTypeRegistryJournal();
void validateLegacyTypeRegistryJournal(LegacyTypeRegistryJournalMark mark);
void commitLegacyTypeRegistryJournal(LegacyTypeRegistryJournalMark mark);
void rollbackLegacyTypeRegistryJournal(LegacyTypeRegistryJournalMark mark);

bool isExactComparisonCategoryType(TypeIndex type_index);

// Map accessors — use these instead of the extern globals
std::unordered_map<StringHandle, TypeInfo*, StringHash, StringEqual>& getTypesByNameMap();
const std::unordered_map<TypeCategory, const TypeInfo*>& getNativeTypesMap();

// Bind a published class EntityId onto a member-pointer TypeSpecifierNode.
// Spelling is only a temporary name-lookup key; canonical identity stays EntityId.
// Defined in AstNodeTypes.cpp; parser call sites invoke this after set_member_class_name.
class TypeSpecifierNode;
void tryBindPublishedMemberClassEntity(TypeSpecifierNode& type_spec);
// Convert the legacy declaration-owner index to canonical identity here, at
// the syntax boundary, before member-pointer overload ranking.
void tryBindPublishedMemberClassEntity(
	TypeSpecifierNode& type_spec,
	TypeIndex member_owner_type_index);

// Bind a published class EntityId onto a named struct TypeSpecifierNode.
// Uses type_index / injected-class metadata only as a temporary bridge.
void tryBindPublishedTypeEntity(TypeSpecifierNode& type_spec);

// Find a published Struct/Enum TypeInfo by EntityId (declaration binding only;
// spelling is never used as identity).
const TypeInfo* tryFindTypeInfoByEntityId(EntityId entity);

// Print allocation stats for gTypeInfo, gTypesByName, and gNativeTypes to the General/Info log
void setTypeTableStatsEnabled(bool enabled);
void printTypeTableStats();

struct CanonicalTypeAlias {
	TypeIndex type_index{};

	// Constructor: TypeIndex must already have the correct category embedded.
	explicit CanonicalTypeAlias(TypeIndex idx)
		: type_index(idx) {}

	// Returns the TypeCategory for backward compat.
	TypeCategory typeEnum() const { return type_index.category(); }

	// Returns the TypeIndex (identity now since category is always embedded).
	TypeIndex resolvedTypeIndex() const noexcept { return type_index; }
};

// Canonicalize chained typedef / using aliases represented as TypeCategory::UserDefined.
// Follows UserDefined -> UserDefined -> concrete type chains, but preserves the
// original unresolved state when the chain does not bottom out in a concrete type
// (placeholder / parse-time fallback cases).
inline CanonicalTypeAlias canonicalize_type_alias(TypeIndex type_index) {
	const size_t typeInfoCount = getTypeInfoCount();
	if (!type_index.is_valid()) {
		return CanonicalTypeAlias{type_index};
	}
	const TypeInfo* initial_type_info = tryGetTypeInfo(type_index);
	const bool starts_from_alias_slot = initial_type_info && initial_type_info->isTypeAlias();
	if (!starts_from_alias_slot &&
		(type_index.category() != TypeCategory::UserDefined && type_index.category() != TypeCategory::TypeAlias)) {
		return CanonicalTypeAlias{type_index};
	}

	const TypeIndex original_type_index = type_index;
	TypeIndex current_type_index = type_index;
	size_t depthLimit = typeInfoCount;
	while (current_type_index.is_valid() &&
		   depthLimit-- > 0) {
		const TypeInfo& type_info = getTypeInfo(current_type_index);
		if (type_info.isTypeAlias()) {
			if (!type_info.type_index_.is_valid()) {
				TypeIndex resolved = nativeTypeIndex(type_info.typeEnum());
				if (!resolved.is_valid()) {
					resolved = current_type_index.withCategory(type_info.typeEnum());
				}
				return CanonicalTypeAlias{resolved};
			}
			if (type_info.type_index_ == current_type_index) {
				break;
			}
			current_type_index = type_info.type_index_;
			continue;
		}
		if (!type_info.isVoid() && type_info.category() != TypeCategory::UserDefined) {
			TypeIndex resolved = type_info.type_index_;
			if (resolved.category() == TypeCategory::Invalid)
				resolved = resolved.withCategory(type_info.category());
			return CanonicalTypeAlias{resolved};
		}
		if ((type_info.category() != TypeCategory::UserDefined &&
			 type_info.category() != TypeCategory::TypeAlias) ||
			!type_info.type_index_.is_valid() ||
			type_info.type_index_ == current_type_index) {
			break;
		}
		current_type_index = type_info.type_index_;
	}

	return CanonicalTypeAlias{original_type_index};
}

// Convenience — resolves type alias from a TypeIndex alone.
inline TypeCategory resolve_type_alias(TypeIndex type_index) {
	return canonicalize_type_alias(type_index).typeEnum();
}

// Normalizes a conversion-operator target type into the canonical TypeIndex used
// for lookup. This accepts both fully-populated TypeIndex values and legacy
// category-only values (index 0, category set) that still appear in codegen/sema
// call sites for primitive types, and it resolves alias chains for named types.
inline TypeIndex canonicalize_conversion_target_type(TypeIndex type_index) {
	if (!type_index.is_valid()) {
		if (type_index.category() != TypeCategory::Invalid) {
			return nativeTypeIndex(type_index.category());
		}
		return {};
	}
	if (type_index.category() == TypeCategory::Invalid) {
		if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
			type_index = type_index.withCategory(type_info->category());
		}
		if (type_index.category() == TypeCategory::Invalid) {
			return {};
		}
	}
	return canonicalize_type_alias(type_index).resolvedTypeIndex();
}

inline TypeIndex canonicalize_conversion_target_type(TypeIndex type_index, TypeCategory fallback_category) {
	TypeIndex canonical_type = canonicalize_conversion_target_type(type_index);
	if (!canonical_type.is_valid() && fallback_category != TypeCategory::Invalid) {
		return nativeTypeIndex(fallback_category);
	}
	return canonical_type;
}

TypeCreationResult add_user_type(StringHandle name, int size_in_bits, NamespaceHandle ns = NamespaceHandle{});

TypeCreationResult add_struct_type(StringHandle name, NamespaceHandle ns = NamespaceHandle{});

TypeCreationResult add_enum_type(StringHandle name, NamespaceHandle ns = NamespaceHandle{});

void initialize_native_types();

// Helper functions for adding types from parser/template instantiation code
// (Step 4: replaces direct gTypeInfo.emplace_back() at external call sites)

// For adding template parameter type placeholders (Type::Template or Type::UserDefined kind)
TypeInfo& add_template_param_type(StringHandle name, TypeCategory kind, uint32_t size_bits);

// For adding a concrete instantiated type with known size (registers in gTypesByName too)
TypeInfo& add_instantiated_type(StringHandle name, TypeCategory kind, uint32_t size_bits);

// For adding an alias entry that copies type info from another TypeInfo
TypeInfo& add_type_alias_copy(StringHandle name, TypeIndex source_type_index, uint32_t size_bits);
TypeInfo& add_type_alias_copy(StringHandle name, TypeIndex source_type_index, uint32_t size_bits, const TypeSpecifierNode& alias_type_spec);
TypeInfo& add_type_alias_copy(StringHandle name, TypeIndex source_type_index, uint32_t size_bits, const TypeSpecifierNode& alias_type_spec, const TypeInfo& semantic_source_type_info);
TypeInfo& add_type_alias_copy(StringHandle name, const TypeInfo& source_type_info, uint32_t size_bits);
void update_type_alias_copy(TypeInfo& alias_type_info, TypeIndex source_type_index, uint32_t size_bits, const TypeSpecifierNode* alias_type_spec, const TypeInfo* semantic_source_type_info);

// For adding an empty/uninitialized TypeInfo entry (caller fills in fields manually)
TypeCreationResult add_empty_type_entry();

// Iteration support — use instead of range-for over gTypeInfo
template <typename Fn>
inline void forEachTypeInfo(Fn&& fn) {
	for (size_t i = 0; i < getTypeInfoCount(); ++i) {
		fn(getTypeInfo(TypeIndex{i}));
	}
}

// Get the natural alignment for a type (in bytes)
// This follows the x64 Windows ABI alignment rules
inline size_t get_type_alignment(TypeCategory cat, size_t type_size_bytes) {
	switch (cat) {
	case TypeCategory::Void:
		return 1;
	case TypeCategory::Bool:
	case TypeCategory::Char:
	case TypeCategory::UnsignedChar:
	case TypeCategory::Char8:
		return 1;
	case TypeCategory::Short:
	case TypeCategory::UnsignedShort:
	case TypeCategory::Char16:
		return 2;
	case TypeCategory::WChar:
			// wchar_t is 16-bit on LLP64 (Windows) → alignment 2
			// wchar_t is 32-bit on LP64 (Linux) → alignment 4
		return (g_target_data_model == TargetDataModel::LLP64) ? 2 : 4;
	case TypeCategory::Int:
	case TypeCategory::UnsignedInt:
	case TypeCategory::Float:
	case TypeCategory::Char32:
		return 4;
	case TypeCategory::Long:
	case TypeCategory::UnsignedLong:
			// long is 32-bit on LLP64 (Windows) → alignment 4
			// long is 64-bit on LP64 (Linux) → alignment 8
		return (g_target_data_model == TargetDataModel::LLP64) ? 4 : 8;
	case TypeCategory::LongLong:
	case TypeCategory::UnsignedLongLong:
	case TypeCategory::Double:
		return 8;
	case TypeCategory::LongDouble:
			// On x64 Windows, long double is 8 bytes (same as double)
		return 8;
	case TypeCategory::Struct:
			// For structs, alignment is determined by the struct's alignment field
			// This should be passed separately
		return type_size_bytes;
	default:
			// For other types, use the size as alignment (up to 8 bytes max on x64)
		return std::min(type_size_bytes, size_t(8));
	}
}

// Type utilities — TypeCategory overloads are in AstNodeTypes_TypeSystem.h
int get_integer_rank(TypeCategory type);
int get_floating_point_rank(TypeCategory type);

// Get the size of 'long' in bits based on the target data model
inline int get_long_size_bits() {
	return (g_target_data_model == TargetDataModel::LLP64) ? 32 : 64;
}

// wchar_t is 16-bit unsigned on Windows (LLP64), 32-bit signed on Linux (LP64)
inline int get_wchar_size_bits() {
	return (g_target_data_model == TargetDataModel::LLP64) ? 16 : 32;
}

int get_type_size_bits(TypeCategory cat);  // primary implementation — full switch on TypeCategory
TypeCategory promote_integer_type(TypeCategory type);
TypeCategory get_common_type(TypeCategory left, TypeCategory right);

// Pointer level information - stores CV-qualifiers for each pointer level
// Example: const int* const* volatile
//   - Level 0 (base): const int
//   - Level 1: const pointer to (const int)
//   - Level 2: volatile pointer to (const pointer to const int)
struct PointerLevel {
	CVQualifier cv_qualifier = CVQualifier::None;

	PointerLevel() = default;
	explicit PointerLevel(CVQualifier cv) : cv_qualifier(cv) {}
};

using TypeSpecifierRewriteJournalHook = void (*)(TypeSpecifierNode&);
inline TypeSpecifierRewriteJournalHook gTypeSpecifierRewriteJournalHook = nullptr;

inline void journalTypeSpecifierRewrite(TypeSpecifierNode& node) {
	if (gTypeSpecifierRewriteJournalHook != nullptr) {
		gTypeSpecifierRewriteJournalHook(node);
	}
}

class TypeSpecifierNode {
public:
	TypeSpecifierNode() = default;

	// TypeIndex-first constructor — preferred for new code.
	TypeSpecifierNode(TypeIndex type_index, TypeQualifier qualifier, SizeInBits sizeInBits,
					  const Token& token, CVQualifier cv_qualifier)
		: size_(sizeInBits), qualifier_(qualifier), cv_qualifier_(cv_qualifier), token_(token), type_index_(type_index) {}

	// TypeCategory constructor — for primitive types without a gTypeInfo index.
	TypeSpecifierNode(TypeCategory cat, TypeQualifier qualifier, SizeInBits sizeInBits,
					  const Token& token, CVQualifier cv_qualifier)
		: size_(sizeInBits), qualifier_(qualifier), cv_qualifier_(cv_qualifier), token_(token), type_index_(TypeIndex{0, cat}) {}

	// Constructor for struct types with TypeIndex
	TypeSpecifierNode(TypeIndex type_index, SizeInBits sizeInBits,
					  const Token& token, CVQualifier cv_qualifier, ReferenceQualifier reference_qualifier)
		: size_(sizeInBits), qualifier_(TypeQualifier::None), cv_qualifier_(cv_qualifier), token_(token), type_index_(type_index), reference_qualifier_(reference_qualifier) {}

	// Compatibility overloads for legacy int-based callers.
	TypeSpecifierNode(TypeIndex type_index, TypeQualifier qualifier, int sizeInBits,
					  const Token& token, CVQualifier cv_qualifier)
		: TypeSpecifierNode(type_index, qualifier, SizeInBits{sizeInBits}, token, cv_qualifier) {}
	TypeSpecifierNode(TypeCategory cat, TypeQualifier qualifier, int sizeInBits,
					  const Token& token, CVQualifier cv_qualifier)
		: TypeSpecifierNode(cat, qualifier, SizeInBits{sizeInBits}, token, cv_qualifier) {}
	TypeSpecifierNode(TypeIndex type_index, int sizeInBits,
					  const Token& token, CVQualifier cv_qualifier, ReferenceQualifier reference_qualifier)
		: TypeSpecifierNode(type_index, SizeInBits{sizeInBits}, token, cv_qualifier, reference_qualifier) {}

	// Returns the TypeCategory for this type specifier.
	TypeCategory category() const { return type_index_.category(); }
	// Legacy accessor — returns Type enum for backward compat during migration.
	TypeCategory type() const { return type_index_.category(); }
	SizeInBits sizeBits() const { return size_; }
	int size_in_bits() const { return size_.value; }
	void set_size_in_bits(SizeInBits size_in_bits) {
		journalTypeSpecifierRewrite(*this);
		size_ = size_in_bits;
	}
	void set_size_in_bits(int size_in_bits) {
		journalTypeSpecifierRewrite(*this);
		size_ = SizeInBits{size_in_bits};
	}
	auto qualifier() const { return qualifier_; }
	auto cv_qualifier() const { return cv_qualifier_; }
	CVQualifier top_level_cv_qualifier() const {
		return pointer_levels_.empty()
			? cv_qualifier_
			: pointer_levels_.back().cv_qualifier;
	}
	void set_cv_qualifier(CVQualifier cv) {
		journalTypeSpecifierRewrite(*this);
		cv_qualifier_ = cv;
	}
	// Adds a cv-qualifier using bitwise OR - safe to call multiple times with same qualifier
	// (e.g., parsing "T const volatile" or accidentally "T const const" will just set the bits)
	void add_cv_qualifier(CVQualifier cv) {
		journalTypeSpecifierRewrite(*this);
		cv_qualifier_ = static_cast<CVQualifier>(static_cast<uint8_t>(cv_qualifier_) | static_cast<uint8_t>(cv));
	}
	// [dcl.typedef]: cv on a type name that denotes a pointer or member pointer
	// qualifies that object. Keep the ordered declarator and its projection in sync.
	void addCvToDenotedType(CVQualifier cv) {
		if (cv == CVQualifier::None) {
			return;
		}
		const bool ordered = has_ordered_declarator();
		const bool is_pointer_object = ordered
			? declarator_components_.front().kind == DeclaratorComponentKind::Pointer ||
				declarator_components_.front().kind == DeclaratorComponentKind::MemberObjectPointer ||
				declarator_components_.front().kind == DeclaratorComponentKind::MemberFunctionPointer
			: !pointer_levels_.empty() && !is_array_object() && !has_function_signature();
		if (!is_pointer_object || is_reference()) {
			add_cv_qualifier(cv);
			return;
		}
		journalTypeSpecifierRewrite(*this);
		if (has_ordered_declarator()) {
			declarator_components_.front().cv_qualifier |= cv;
		}
		if (!pointer_levels_.empty()) {
			pointer_levels_.back().cv_qualifier |= cv;
		}
	}
	auto type_index() const { return type_index_; }
	bool is_const() const { return (static_cast<uint8_t>(cv_qualifier_) & static_cast<uint8_t>(CVQualifier::Const)) != 0; }
	bool is_volatile() const { return (static_cast<uint8_t>(cv_qualifier_) & static_cast<uint8_t>(CVQualifier::Volatile)) != 0; }

	// Legacy flat-projection queries. Use runtime_pointer_depth() for runtime
	// value representation and declarator_components() for exact declarator shape.
	bool is_pointer() const { return !pointer_levels_.empty(); }
	size_t pointer_depth() const { return pointer_levels_.empty() ? 0 : pointer_levels_.size(); }
	std::span<const PointerLevel> pointer_levels() const { return pointer_levels_; }
	// Temporary compatibility view for consumers migrating from the flat
	// declarator representation. New consumers use declarator_components().
	std::span<const PointerLevel> legacy_declarator_pointer_wrappers() const {
		return pointer_levels_;
	}
	TypeSpecifierNode without_innermost_legacy_pointer_wrapper() const {
		TypeSpecifierNode result = *this;
		if (!result.pointer_levels_.empty()) {
			result.pointer_levels_.pop_back();
		}
		return result;
	}
	void limit_pointer_depth(size_t max_depth) {
		journalTypeSpecifierRewrite(*this);
		pointer_levels_.resize(std::min(max_depth, pointer_levels_.size()));
	}
	void add_pointer_level(CVQualifier cv = CVQualifier::None) {
		journalTypeSpecifierRewrite(*this);
		pointer_levels_.push_back(PointerLevel(cv));
	}
	// [dcl.ptr], [dcl.typedef]: `using Row = int[2]; Row*` points at that array.
	// A ptr-operator on an array object makes the array the pointee.
	void add_pointer_to_denoted_type(CVQualifier cv) {
		if (has_ordered_declarator()) {
			prepend_ordered_declarator_component(DeclaratorComponent::pointer(cv));
			return;
		}
		if (is_array_object()) {
			set_pointee_array_declarator(true);
		}
		add_pointer_level(cv);
	}
	DeclaratorComponent memberPointerDeclaratorComponent(bool is_function, CVQualifier cv) const {
		return has_member_class_type_id() ? DeclaratorComponent::memberPointer(member_class_type_id(), is_function, cv)
			: DeclaratorComponent::memberPointer(member_class_entity(), is_function, cv);
	}
	void add_pointer_levels(int pointer_depth) {
		journalTypeSpecifierRewrite(*this);
		while (pointer_depth) {
			pointer_levels_.push_back(PointerLevel(CVQualifier::None));
			--pointer_depth;
		}
	}
	void remove_pointer_level() {
		journalTypeSpecifierRewrite(*this);
		if (!pointer_levels_.empty())
			pointer_levels_.pop_back();
	}
	void copy_pointer_levels_from(const TypeSpecifierNode& other) {
		journalTypeSpecifierRewrite(*this);
		pointer_levels_ = other.pointer_levels_;
	}
	// Append an outer declarator's pointer wrappers while keeping every level's cv.
	// Substitution must not rebuild a pointer chain from a depth count: that drops
	// per-level cv, so `T* const*` would become `int**` for T = int.
	void append_pointer_levels_from(const TypeSpecifierNode& other) {
		journalTypeSpecifierRewrite(*this);
		pointer_levels_.insert(pointer_levels_.end(), other.pointer_levels_.begin(), other.pointer_levels_.end());
	}

	bool has_ordered_declarator() const { return !declarator_components_.empty(); }
	std::span<const DeclaratorComponent> declarator_components() const {
		return declarator_components_;
	}
	bool has_same_ordered_declarator(const TypeSpecifierNode& other) const {
		if (has_ordered_declarator() && other.has_ordered_declarator()) {
			return std::ranges::equal(
				declarator_components_,
				other.declarator_components_);
		}
		if (!has_ordered_declarator() && !other.has_ordered_declarator()) {
			return true;
		}
		const TypeSpecifierNode& ordered =
			has_ordered_declarator() ? *this : other;
		const TypeSpecifierNode& legacy =
			has_ordered_declarator() ? other : *this;
		if (!ordered.ordered_declarator_has_legacy_projection() ||
			ordered.reference_qualifier_ != legacy.reference_qualifier_ ||
			ordered.is_array_ != legacy.is_array_ ||
			ordered.pointee_array_declarator_ != legacy.pointee_array_declarator_ ||
			ordered.has_unsized_outer_array_dimension_ !=
				legacy.has_unsized_outer_array_dimension_ ||
			!std::ranges::equal(ordered.array_dimensions_, legacy.array_dimensions_) ||
			ordered.pointer_levels_.size() != legacy.pointer_levels_.size()) {
			return false;
		}
		for (size_t index = 0; index < ordered.pointer_levels_.size(); ++index) {
			if (ordered.pointer_levels_[index].cv_qualifier !=
				legacy.pointer_levels_[index].cv_qualifier) {
				return false;
			}
		}
		return true;
	}
	// Centralized runtime-aware pointer-shape comparison for consumers that
	// still bridge ordered and legacy declarators. Ordered declarators compare
	// their full ordered spine through has_same_ordered_declarator(); legacy
	// declarators compare flat pointer levels. Mixed ordered/legacy pairs fall
	// back to the flat projection comparison already performed by
	// has_same_ordered_declarator().
	bool has_same_pointer_shape(const TypeSpecifierNode& other) const {
		if (runtime_pointer_depth() != other.runtime_pointer_depth()) {
			return false;
		}
		if (!has_ordered_declarator() || !other.has_ordered_declarator()) {
			if (pointer_depth() != other.pointer_depth()) {
				return false;
			}
			for (size_t index = 0; index < pointer_depth(); ++index) {
				if (pointer_levels_[index].cv_qualifier != other.pointer_levels_[index].cv_qualifier) {
					return false;
				}
			}
		}
		return true;
	}
	bool ordered_declarator_has_legacy_projection() const {
		return !has_ordered_declarator() || declarator_has_legacy_projection_;
	}
	// Runtime pointer depth of a value-level object. For a projectable
	// declarator this is the flat pointer depth. For a non-projectable ordered
	// spine it counts the leading Pointer wrappers; an array or callable
	// outermost wrapper is not a pointer object and yields zero so callers can
	// fail closed instead of reading the wrong flat size.
	size_t runtime_pointer_depth() const {
		if (!has_ordered_declarator()) {
			return pointer_levels_.size();
		}
		size_t depth = 0;
		for (const DeclaratorComponent& component : declarator_components_) {
			if (component.kind != DeclaratorComponentKind::Pointer) {
				break;
			}
			++depth;
		}
		return depth;
	}
	// Pointer depth of the element type of an array declarator. For a legacy
	// (non-ordered) declarator this is the flat pointer depth. For an ordered
	// declarator the outer array components are stripped first, so an
	// interleaved array of pointers reports the element's pointer depth even
	// when the array itself has no leading pointer component.
	size_t elementPointerDepth() const {
		if (!has_ordered_declarator()) {
			return pointer_levels_.size();
		}
		size_t index = 0;
		while (index < declarator_components_.size() &&
			(declarator_components_[index].kind == DeclaratorComponentKind::Array ||
			 declarator_components_[index].kind == DeclaratorComponentKind::UnknownBoundArray)) {
			++index;
		}
		size_t depth = 0;
		while (index < declarator_components_.size() &&
			(declarator_components_[index].kind == DeclaratorComponentKind::Pointer ||
			 declarator_components_[index].kind == DeclaratorComponentKind::MemberObjectPointer ||
			 declarator_components_[index].kind == DeclaratorComponentKind::MemberFunctionPointer)) {
			++depth;
			++index;
		}
		return depth;
	}
	bool hasPointerElement() const {
		return elementPointerDepth() > 0;
	}
	void set_ordered_declarator(std::vector<DeclaratorComponent> components) {
		journalTypeSpecifierRewrite(*this);
		declarator_components_ = std::move(components);
		rebuild_legacy_declarator_projection();
	}
	void rebindOrderedMemberOwner(EntityId source_entity, TypeId source_type, TypeId target_type) {
		journalTypeSpecifierRewrite(*this);
		if (!source_entity || !source_type || !target_type) throw InternalError("member owner rebinding requires published identities");
		for (DeclaratorComponent& component : declarator_components_) {
			if (component.memberOwnerEntity() != source_entity && component.memberOwnerType() != source_type) continue;
			component = DeclaratorComponent::memberPointer(target_type,
				component.kind == DeclaratorComponentKind::MemberFunctionPointer, component.cv_qualifier);
		}
		rebuild_legacy_declarator_projection();
	}
	void clear_ordered_declarator() {
		journalTypeSpecifierRewrite(*this);
		declarator_components_.clear();
		declarator_has_legacy_projection_ = true;
	}
	void clear_declarator_shape() {
		journalTypeSpecifierRewrite(*this);
		pointer_levels_.clear();
		reference_qualifier_ = ReferenceQualifier::None;
		is_array_ = false;
		array_dimensions_.clear();
		pointee_array_declarator_ = false;
		has_unsized_outer_array_dimension_ = false;
		declarator_components_.clear();
		declarator_has_legacy_projection_ = true;
	}
	bool remove_outermost_ordered_declarator_component() {
		if (declarator_components_.empty()) {
			return false;
		}
		journalTypeSpecifierRewrite(*this);
		declarator_components_.erase(declarator_components_.begin());
		rebuild_legacy_declarator_projection();
		return true;
	}
	void prepend_ordered_declarator_component(DeclaratorComponent component) {
		journalTypeSpecifierRewrite(*this);
		declarator_components_.insert(declarator_components_.begin(), component);
		rebuild_legacy_declarator_projection();
	}
	void require_legacy_declarator_projection(std::string_view consumer) const {
		if (!ordered_declarator_has_legacy_projection()) {
			throw InternalError(std::string("interleaved declarator reached unmigrated ") +
				std::string(consumer));
		}
	}

	// Reference support
	bool is_reference() const { return reference_qualifier_ != ReferenceQualifier::None; }
	bool is_rvalue_reference() const { return reference_qualifier_ == ReferenceQualifier::RValueReference; }
	bool is_lvalue_reference() const { return reference_qualifier_ == ReferenceQualifier::LValueReference; }
	ReferenceQualifier reference_qualifier() const { return reference_qualifier_; }
	void set_reference_qualifier(ReferenceQualifier qual) {
		journalTypeSpecifierRewrite(*this);
		reference_qualifier_ = qual;
	}

	// Function pointer support
	bool is_function_pointer() const { return type_index_.category() == TypeCategory::FunctionPointer; }
	bool is_member_function_pointer() const { return type_index_.category() == TypeCategory::MemberFunctionPointer; }
	bool is_member_object_pointer() const { return type_index_.category() == TypeCategory::MemberObjectPointer; }
	// Pointer-to-data-member in any representation: the MemberObjectPointer
	// category (cast/NTTP forms), the flat declarator projection (pointee
	// category, a single pointer level, and a member class), or an ordered
	// declarator whose outermost component is the member pointer.
	bool is_member_object_pointer_type() const {
		if (type_index_.category() == TypeCategory::MemberObjectPointer) {
			return true;
		}
		if (has_ordered_declarator() && !declarator_components_.empty()) {
			return declarator_components_.front().kind ==
				DeclaratorComponentKind::MemberObjectPointer;
		}
		return has_member_class() &&
			type_index_.category() != TypeCategory::MemberFunctionPointer &&
			runtime_pointer_depth() == 1;
	}
	void clear_function_signature() {
		journalTypeSpecifierRewrite(*this);
		function_signature_.reset();
	}
	void set_function_signature(const FunctionSignature& sig) {
		journalTypeSpecifierRewrite(*this);
		function_signature_ = sig;
		if (type_index_.category() != TypeCategory::MemberFunctionPointer ||
			!member_class_name_.has_value() ||
			!member_class_name_->isValid() ||
			function_signature_->class_name.isValid()) {
			return;
		}
		// An outer Function component wraps the member pointer as its return
		// type, so its signature is a free-function signature even though the
		// compatibility category still comes from the base alias.
		for (const DeclaratorComponent& component : declarator_components_) {
			if (component.kind == DeclaratorComponentKind::Function) {
				return;
			}
			if (component.kind == DeclaratorComponentKind::MemberFunctionPointer) {
				break;
			}
		}
		function_signature_->class_name = *member_class_name_;
	}
	const FunctionSignature& function_signature() const { return *function_signature_; }
	bool has_function_signature() const { return function_signature_.has_value(); }

	// Array support (for type trait checking)
	bool is_array() const { return is_array_; }
	// True when the declared entity itself owns inline array storage. A
	// parenthesized pointer-to-array (T (*p)[N]) and a reference-to-array
	// (T (&r)[N]) are scalar objects whose pointee carries the bounds, so they
	// are not array objects even though array bounds are recorded.
	bool is_array_object() const {
		return is_array_ && !has_pointee_array_declarator() && !is_reference();
	}
	// True for an array object or reference-to-array with exactly one stored
	// extent and no pointer-to-array wrapper, such as T[N]. Multidimensional and
	// unsized outer arrays keep their existing conversion paths.
	bool has_single_array_extent() const {
		return is_array_ && !pointee_array_declarator_ && !has_unsized_outer_array_dimension_ && array_dimensions_.size() == 1;
	}
	// True for a sized array object with more than one stored extent, such as
	// T[N][M]. Unsized outer arrays and pointer-to-array wrappers keep their
	// existing conversion paths.
	bool has_multiple_array_extents() const {
		return is_array_ && !pointee_array_declarator_ && !has_unsized_outer_array_dimension_ && array_dimensions_.size() > 1;
	}
	// True when the declared entity is a reference whose referred-to type is an
	// array (T (&r)[N...]). Such an entity stores the array's address.
	bool is_reference_to_array() const {
		return is_reference() && is_array_ && !has_pointee_array_declarator();
	}
	void set_array(bool is_array, std::optional<size_t> array_size = std::nullopt) {
		journalTypeSpecifierRewrite(*this);
		is_array_ = is_array;
		array_dimensions_.clear();
		has_unsized_outer_array_dimension_ = false;
		if (array_size.has_value()) {
			array_dimensions_.push_back(*array_size);
		}
	}
	// C++20 [dcl.ptr]/1, [dcl.arr]/1: a parenthesized declarator such as
	// T (*p)[N] binds the array suffix inside the pointer declarator, so the
	// declared entity p is a scalar pointer whose pointee is "array of N T".
	// The declared entity itself is not an array object.
	bool has_pointee_array_declarator() const { return pointee_array_declarator_; }
	void set_pointee_array_declarator(bool has_pointee_array_declarator) {
		journalTypeSpecifierRewrite(*this);
		pointee_array_declarator_ = has_pointee_array_declarator;
		if (has_pointee_array_declarator) {
			is_array_ = false;
			has_unsized_outer_array_dimension_ = false;
		}
	}
	void markPointeeArrayAsArrayObject() {
		journalTypeSpecifierRewrite(*this);
		pointee_array_declarator_ = false;
		is_array_ = true;
	}
	// Stores the pointee bounds carried by a pointer-to-array declarator
	// without changing the object-ness of the declared entity.
	void set_pointee_array_dimensions(std::span<const size_t> dims) {
		journalTypeSpecifierRewrite(*this);
		array_dimensions_.assign(dims.begin(), dims.end());
	}
	// Multidimensional array support
	void add_array_dimension(size_t size) {
		journalTypeSpecifierRewrite(*this);
		is_array_ = true;
		has_unsized_outer_array_dimension_ = false;
		array_dimensions_.push_back(size);
	}
	void set_array_dimensions(std::span<const size_t> dims) {
		journalTypeSpecifierRewrite(*this);
		is_array_ = !dims.empty();
		has_unsized_outer_array_dimension_ = false;
		array_dimensions_.assign(dims.begin(), dims.end());
	}
	void remove_outermost_array_dimension() {
		if (array_dimensions_.empty()) {
			return;
		}
		journalTypeSpecifierRewrite(*this);
		array_dimensions_.erase(array_dimensions_.begin());
	}
	bool has_unsized_outer_array_dimension() const { return has_unsized_outer_array_dimension_; }
	void set_unsized_outer_array_dimension(bool has_unsized_outer_array_dimension) {
		journalTypeSpecifierRewrite(*this);
		has_unsized_outer_array_dimension_ = has_unsized_outer_array_dimension;
		// [dcl.ptr]/1: an unknown outer bound on the pointee of a
		// parenthesized declarator (T (*)[][N]) does not make the declared
		// entity an array object, so it must not flip is_array_.
		if (has_unsized_outer_array_dimension_ && !pointee_array_declarator_) {
			is_array_ = true;
		}
	}
	// Returns the first (outermost) dimension size for backwards compatibility
	std::optional<size_t> array_size() const {
		if (array_dimensions_.empty())
			return std::nullopt;
		return array_dimensions_[0];
	}
	// Returns all array dimensions (e.g., [2][3][4] returns {2, 3, 4})
	std::span<const size_t> array_dimensions() const { return array_dimensions_; }
	size_t array_dimension_count() const { return array_dimensions_.size(); }

	// Pack expansion support (for variadic templates like Args...)
	bool is_pack_expansion() const { return is_pack_expansion_; }
	void set_pack_expansion(bool is_pack) {
		journalTypeSpecifierRewrite(*this);
		is_pack_expansion_ = is_pack;
	}

	// Scoped binding identity for a type template parameter such as T in T&&.
	// Consumers resolve this handle against the active template parameter list,
	// so replay does not depend on token spelling or a transient TypeInfo entry.
	// Canonical type identity uses TemplateDeclId + parameter index when published;
	// the StringHandle remains a lookup key only.
	bool has_template_parameter_identity() const { return template_parameter_name_.isValid(); }
	StringHandle template_parameter_name() const { return template_parameter_name_; }
	void set_template_parameter_identity(StringHandle name) {
		journalTypeSpecifierRewrite(*this);
		clear_dependent_name_type();
		template_parameter_name_ = name;
	}
	void clear_template_parameter_identity() {
		journalTypeSpecifierRewrite(*this);
		template_parameter_name_ = {};
		clear_template_parameter_decl();
	}
	bool has_template_parameter_decl() const { return static_cast<bool>(template_decl_id_); }
	TemplateDeclId template_decl_id() const { return template_decl_id_; }
	uint32_t template_parameter_index() const { return template_parameter_index_; }
	void set_template_parameter_decl(TemplateDeclId template_decl, uint32_t parameter_index) {
		journalTypeSpecifierRewrite(*this);
		clear_dependent_name_type();
		clear_template_specialization();
		template_decl_id_ = template_decl;
		template_parameter_index_ = parameter_index;
	}
	void clear_template_parameter_decl() {
		journalTypeSpecifierRewrite(*this);
		template_decl_id_ = {};
		template_parameter_index_ = 0;
	}

	// Class-template specialization stamp: published primary TemplateDeclId plus
	// ordered Type / converted-value or expression NTTP / published-primary-template / active
	// template-template-parameter arguments.
	// Adapter imports these into CanonicalTemplateArgument lists. Packs stay unstamped.
	// Persistent storage is an ordered kind vector plus dense TypeSpecifierNode,
	// SpecNonTypeArgument, and TemplateDeclId payload vectors. A joint variant would reserve a
	// TypeSpecifierNode-sized slot for every opaque ExprId/TemplateDeclId argument;
	// deriving each payload offset from the preceding kinds is cheaper than that
	// footprint. Keep TypeSpecifierNode values inline rather than heap-indirect.
	// After type args import as TypeIds, collapse this representation to
	// CanonicalTemplateArgument. Transient parser collection may use a variant.
	bool has_template_specialization() const {
		return static_cast<bool>(specialization_template_decl_);
	}
	bool is_alias_template_specialization() const {
		return specialization_is_alias_template_;
	}
	TemplateDeclId specialization_template_decl() const {
		return specialization_template_decl_;
	}
	// Canonical owner for a member class-template specialization. Kept separate
	// from the member's own argument list so the adapter can compose
	// memberTemplateSpecialization(member_primary, owner, arguments).
	bool has_specialization_owner() const {
		return static_cast<bool>(specialization_owner_type_id_);
	}
	TypeId specialization_owner_type_id() const {
		return specialization_owner_type_id_;
	}
	void set_specialization_owner_type_id(TypeId owner_type_id) {
		journalTypeSpecifierRewrite(*this);
		if (!owner_type_id) {
			throw InternalError("type specifier: invalid specialization owner TypeId");
		}
		specialization_owner_type_id_ = owner_type_id;
	}
	size_t specialization_arg_count() const {
		return specialization_arg_kinds_.size();
	}
	bool specialization_arg_is_type(size_t index) const {
		if (index >= specialization_arg_kinds_.size()) {
			throw InternalError("type specifier: specialization arg index out of range");
		}
		return specialization_arg_kinds_[index] == SpecTemplateArgKind::Type;
	}
	bool specialization_arg_is_value(size_t index) const {
		if (index >= specialization_arg_kinds_.size()) {
			throw InternalError("type specifier: specialization arg index out of range");
		}
		return specialization_arg_kinds_[index] == SpecTemplateArgKind::Value;
	}
	bool specialization_arg_is_template(size_t index) const {
		if (index >= specialization_arg_kinds_.size()) {
			throw InternalError("type specifier: specialization arg index out of range");
		}
		return specialization_arg_kinds_[index] == SpecTemplateArgKind::Template;
	}
	bool specialization_arg_is_dependent_template(size_t index) const {
		if (index >= specialization_arg_kinds_.size()) {
			throw InternalError("type specifier: specialization arg index out of range");
		}
		return specialization_arg_kinds_[index] == SpecTemplateArgKind::DependentTemplate;
	}
	const TypeSpecifierNode& specialization_arg_type(size_t index) const {
		if (!specialization_arg_is_type(index)) {
			throw InternalError("type specifier: expected type specialization argument");
		}
		size_t type_index = 0;
		for (size_t i = 0; i < index; ++i) {
			if (specialization_arg_kinds_[i] == SpecTemplateArgKind::Type) {
				++type_index;
			}
		}
		return specialization_type_args_[type_index];
	}
	TypeSpecifierNode& specialization_arg_type(size_t index) {
		journalTypeSpecifierRewrite(*this);
		if (!specialization_arg_is_type(index)) {
			throw InternalError("type specifier: expected type specialization argument");
		}
		size_t type_index = 0;
		for (size_t i = 0; i < index; ++i) {
			if (specialization_arg_kinds_[i] == SpecTemplateArgKind::Type) {
				++type_index;
			}
		}
		return specialization_type_args_[type_index];
	}
	ExprId specialization_arg_expr(size_t index) const {
		if (index >= specialization_arg_kinds_.size() || specialization_arg_kinds_[index] != SpecTemplateArgKind::NonType) {
			throw InternalError("type specifier: expected expression specialization argument");
		}
		return specializationNttpPayload(index).expression();
	}
	TypeId specialization_arg_value(size_t index) const {
		if (!specialization_arg_is_value(index)) {
			throw InternalError("type specifier: expected typed-value specialization argument");
		}
		return specializationNttpPayload(index).value();
	}
	TemplateDeclId specialization_arg_template(size_t index) const {
		if (!specialization_arg_is_template(index)) {
			throw InternalError("type specifier: expected template specialization argument");
		}
		size_t template_index = 0;
		for (size_t i = 0; i < index; ++i) {
			if (specialization_arg_kinds_[i] == SpecTemplateArgKind::Template) {
				++template_index;
			}
		}
		return specialization_template_args_[template_index];
	}
	TypeId specialization_arg_template_owner(size_t index) const {
		if (!specialization_arg_is_template(index)) {
			throw InternalError("type specifier: expected template specialization argument");
		}
		size_t template_index = 0;
		for (size_t i = 0; i < index; ++i) {
			if (specialization_arg_kinds_[i] == SpecTemplateArgKind::Template) {
				++template_index;
			}
		}
		return template_index < specialization_template_arg_owners_.size()
			? specialization_template_arg_owners_[template_index] : TypeId{};
	}
	void set_template_specialization_arg_owner(size_t index, TypeId owner) {
		if (!specialization_arg_is_template(index)) {
			throw InternalError("type specifier: expected template specialization argument");
		}
		journalTypeSpecifierRewrite(*this);
		size_t template_index = 0;
		for (size_t i = 0; i < index; ++i) {
			if (specialization_arg_kinds_[i] == SpecTemplateArgKind::Template) {
				++template_index;
			}
		}
		if (specialization_template_arg_owners_.size() <= template_index) {
			specialization_template_arg_owners_.resize(template_index + 1);
		}
		specialization_template_arg_owners_[template_index] = owner;
	}
	SpecDependentTemplateArg specialization_arg_dependent_template(size_t index) const {
		if (!specialization_arg_is_dependent_template(index)) {
			throw InternalError("type specifier: expected dependent template specialization argument");
		}
		size_t template_index = 0;
		for (size_t i = 0; i < index; ++i) {
			if (specialization_arg_kinds_[i] == SpecTemplateArgKind::DependentTemplate) {
				++template_index;
			}
		}
		return specialization_dependent_template_args_[template_index];
	}
	// Type-payload view (type slots only, in left-to-right type order). Prefer
	// specialization_arg_* for mixed Spec walks.
	std::span<const TypeSpecifierNode> specialization_type_args() const {
		return specialization_type_args_;
	}
	void set_template_specialization(
		TemplateDeclId primary,
		std::vector<TypeSpecifierNode> type_args) {
		journalTypeSpecifierRewrite(*this);
		if (!primary) {
			throw InternalError("type specifier: invalid specialization TemplateDeclId");
		}
		clear_template_parameter_identity();
		clear_dependent_name_type();
		specialization_template_decl_ = primary;
		specialization_is_alias_template_ = false;
		specialization_owner_type_id_ = {};
		specialization_arg_kinds_.assign(type_args.size(), SpecTemplateArgKind::Type);
		specialization_type_args_ = std::move(type_args);
		specialization_nttp_args_.clear();
		specialization_template_args_.clear();
		specialization_dependent_template_args_.clear();
	}
	void set_member_template_specialization(
		TemplateDeclId primary,
		TypeId owner_type_id,
		std::vector<TypeSpecifierNode> type_args) {
		journalTypeSpecifierRewrite(*this);
		set_template_specialization(primary, std::move(type_args));
		set_specialization_owner_type_id(owner_type_id);
	}
	void set_alias_template_specialization(
		TemplateDeclId primary,
		std::vector<TypeSpecifierNode> type_args) {
		journalTypeSpecifierRewrite(*this);
		set_template_specialization(primary, std::move(type_args));
		specialization_is_alias_template_ = true;
	}
	void set_alias_template_specialization_mixed(
		TemplateDeclId primary,
		std::vector<SpecTemplateArgKind> arg_kinds,
		std::vector<TypeSpecifierNode> type_args,
		std::vector<SpecNonTypeArgument> nttp_args,
		std::vector<TemplateDeclId> template_args,
		std::vector<SpecDependentTemplateArg> dependent_template_args) {
		journalTypeSpecifierRewrite(*this);
		set_template_specialization_mixed(
			primary,
			std::move(arg_kinds),
			std::move(type_args),
			std::move(nttp_args),
			std::move(template_args),
			std::move(dependent_template_args));
		specialization_is_alias_template_ = true;
	}
	void set_template_specialization_mixed(
		TemplateDeclId primary,
		std::vector<SpecTemplateArgKind> arg_kinds,
		std::vector<TypeSpecifierNode> type_args,
		std::vector<SpecNonTypeArgument> nttp_args,
		std::vector<TemplateDeclId> template_args,
		std::vector<SpecDependentTemplateArg> dependent_template_args) {
		journalTypeSpecifierRewrite(*this);
		if (!primary) {
			throw InternalError("type specifier: invalid specialization TemplateDeclId");
		}
		size_t type_count = 0;
		size_t nttp_count = 0;
		size_t template_count = 0;
		size_t dependent_template_count = 0;
		for (const SpecTemplateArgKind kind : arg_kinds) {
			if (kind == SpecTemplateArgKind::Type) {
				++type_count;
			} else if (kind == SpecTemplateArgKind::NonType || kind == SpecTemplateArgKind::Value) {
				++nttp_count;
			} else if (kind == SpecTemplateArgKind::Template) {
				++template_count;
			} else if (kind == SpecTemplateArgKind::DependentTemplate) {
				++dependent_template_count;
			} else {
				throw InternalError("type specifier: invalid specialization arg kind");
			}
		}
		if (type_count != type_args.size() || nttp_count != nttp_args.size() ||
			template_count != template_args.size() ||
			dependent_template_count != dependent_template_args.size()) {
			throw InternalError("type specifier: specialization arg payload mismatch");
		}
		size_t value_index = 0;
		for (const SpecTemplateArgKind kind : arg_kinds) {
			if (kind == SpecTemplateArgKind::NonType && !nttp_args[value_index++].expression()) {
				throw InternalError("type specifier: empty specialization NTTP ExprId");
			}
			if (kind == SpecTemplateArgKind::Value && !nttp_args[value_index++].value()) {
				throw InternalError("type specifier: empty specialization typed value");
			}
		}
		for (const TemplateDeclId template_decl : template_args) {
			if (!template_decl) {
				throw InternalError("type specifier: empty specialization TemplateDeclId");
			}
		}
		for (const SpecDependentTemplateArg dependent_template_arg : dependent_template_args) {
			if (!dependent_template_arg.template_decl) {
				throw InternalError("type specifier: empty dependent specialization TemplateDeclId");
			}
		}
		clear_template_parameter_identity();
		clear_dependent_name_type();
		specialization_template_decl_ = primary;
		specialization_is_alias_template_ = false;
		specialization_owner_type_id_ = {};
		specialization_arg_kinds_ = std::move(arg_kinds);
		specialization_type_args_ = std::move(type_args);
		specialization_nttp_args_ = std::move(nttp_args);
		specialization_template_args_ = std::move(template_args);
		specialization_template_arg_owners_.clear();
		specialization_dependent_template_args_ = std::move(dependent_template_args);
	}
	void clear_template_specialization() {
		journalTypeSpecifierRewrite(*this);
		specialization_template_decl_ = {};
		specialization_is_alias_template_ = false;
		specialization_owner_type_id_ = {};
		specialization_arg_kinds_.clear();
		specialization_type_args_.clear();
		specialization_nttp_args_.clear();
		specialization_template_args_.clear();
		specialization_template_arg_owners_.clear();
		specialization_dependent_template_args_.clear();
	}

	// Opaque bridge for a canonical dependent-name base in the owning context.
	// Production stamps plain chains and type-only member template-ids rooted in
	// published type parameters; tip may be DependentName or DependentTemplateMember.
	// No spelling recovery from flat TypeIndex names. ExpressionSubstitutor may
	// restamp through CanonicalTypeTable::substitute and tryResolveDependentTip
	// when the stamp survives legacy TypeIndex substitution. Collapsed concrete
	// tips project Builtin/Record/Enum onto TypeIndex then clear this binding.
	bool has_dependent_name_type() const { return static_cast<bool>(dependent_name_type_); }
	TypeId dependent_name_type() const { return dependent_name_type_; }
	void set_dependent_name_type(TypeId type) {
		journalTypeSpecifierRewrite(*this);
		if (!type) {
			throw InternalError("type specifier: invalid dependent-name TypeId");
		}
		clear_template_parameter_identity();
		clear_template_specialization();
		dependent_name_type_ = type;
	}
	void clear_dependent_name_type() {
		journalTypeSpecifierRewrite(*this);
		dependent_name_type_ = {};
	}

	bool has_injected_class_declaration() const {
		return injected_class_declaration_ != nullptr;
	}
	const StructDeclarationNode* injected_class_declaration() const {
		return injected_class_declaration_;
	}
	void set_injected_class_declaration(const StructDeclarationNode* declaration) {
		journalTypeSpecifierRewrite(*this);
		injected_class_declaration_ = declaration;
	}
	void clear_injected_class_declaration() {
		journalTypeSpecifierRewrite(*this);
		injected_class_declaration_ = nullptr;
	}
	void copy_binding_identity_from(const TypeSpecifierNode& other) {
		journalTypeSpecifierRewrite(*this);
		dependent_name_type_ = other.dependent_name_type_;
		template_parameter_name_ = other.template_parameter_name_;
		template_decl_id_ = other.template_decl_id_;
		template_parameter_index_ = other.template_parameter_index_;
		specialization_template_decl_ = other.specialization_template_decl_;
		specialization_owner_type_id_ = other.specialization_owner_type_id_;
		specialization_is_alias_template_ = other.specialization_is_alias_template_;
		specialization_arg_kinds_ = other.specialization_arg_kinds_;
		specialization_type_args_ = other.specialization_type_args_;
		specialization_nttp_args_ = other.specialization_nttp_args_;
		specialization_template_args_ = other.specialization_template_args_;
		specialization_template_arg_owners_ = other.specialization_template_arg_owners_;
		injected_class_declaration_ = other.injected_class_declaration_;
		member_class_entity_ = other.member_class_entity_;
		member_class_type_id_ = other.member_class_type_id_;
		type_entity_ = other.type_entity_;
		member_object_pointee_ = other.member_object_pointee_;
	}
	// Pointer-to-member support (for types like int Class::*)
	bool has_member_class() const { return member_class_name_.has_value(); }
	StringHandle member_class_name() const { return *member_class_name_; }
	void set_member_class_name(StringHandle class_name) {
		journalTypeSpecifierRewrite(*this);
		member_class_name_ = class_name;
		if (type_index_.category() == TypeCategory::MemberFunctionPointer &&
			function_signature_.has_value() &&
			class_name.isValid()) {
			function_signature_->class_name = class_name;
		}
	}
	bool has_member_class_entity() const { return static_cast<bool>(member_class_entity_); }
	EntityId member_class_entity() const { return member_class_entity_; }
	void set_member_class_entity(EntityId entity_id) {
		journalTypeSpecifierRewrite(*this);
		member_class_entity_ = entity_id;
		member_class_type_id_ = {};
	}
	bool has_member_class_type_id() const {
		return static_cast<bool>(member_class_type_id_);
	}
	TypeId member_class_type_id() const { return member_class_type_id_; }
	void set_member_class_type_id(TypeId type_id) {
		journalTypeSpecifierRewrite(*this);
		member_class_entity_ = {};
		member_class_type_id_ = type_id;
	}
	void clear_member_class_identity() {
		journalTypeSpecifierRewrite(*this);
		member_class_name_.reset();
		member_class_entity_ = {};
		member_class_type_id_ = {};
	}
	// Drop TypeId/EntityId owner authority while keeping the published spelling.
	// A pattern that only carries a spelling cannot confirm an identity inherited
	// from a substituted pointee, so that identity must not stay behind.
	void clear_member_class_authority() {
		journalTypeSpecifierRewrite(*this);
		member_class_entity_ = {};
		member_class_type_id_ = {};
	}
	// Cast and non-type-template-parameter rewrites flatten a member object
	// pointer to the MemberObjectPointer category and cannot carry the pointee
	// category in the flat type_index. The parser preserves the pre-rewrite
	// pointee specifier here as syntax; the canonical adapter imports it. The
	// address is an arena/chunked-storage slot, never semantic identity.
	bool has_member_object_pointee() const { return member_object_pointee_ != nullptr; }
	const TypeSpecifierNode& member_object_pointee() const {
		if (member_object_pointee_ == nullptr) {
			throw InternalError("type specifier: missing member object pointee");
		}
		return *member_object_pointee_;
	}
	void set_member_object_pointee(const TypeSpecifierNode* pointee) {
		journalTypeSpecifierRewrite(*this);
		member_object_pointee_ = pointee;
	}
	void clear_member_object_pointee() {
		journalTypeSpecifierRewrite(*this);
		member_object_pointee_ = nullptr;
	}
	// Published class/struct identity for the named type itself (not a member owner).
	bool has_type_entity() const { return static_cast<bool>(type_entity_); }
	EntityId type_entity() const { return type_entity_; }
	void set_type_entity(EntityId entity_id) {
		journalTypeSpecifierRewrite(*this);
		type_entity_ = entity_id;
	}
	void clear_type_entity() {
		journalTypeSpecifierRewrite(*this);
		type_entity_ = {};
	}

	void set_type_index(TypeIndex index) {
		journalTypeSpecifierRewrite(*this);
		if (template_parameter_name_.isValid() && index.index() != type_index_.index()) {
			clear_template_parameter_identity();
		}
		type_index_ = index;
	}
	void set_category(TypeCategory cat) {
		journalTypeSpecifierRewrite(*this);
		type_index_ = type_index_.withCategory(cat);
	}
	const Token& token() const { return token_; }
	bool is_global_qualified() const { return global_qualified_; }
	void set_global_qualified(bool value) {
		journalTypeSpecifierRewrite(*this);
		global_qualified_ = value;
	}
	void copy_indirection_from(const TypeSpecifierNode& other) {
		journalTypeSpecifierRewrite(*this);
		pointer_levels_ = other.pointer_levels_;
		reference_qualifier_ = other.reference_qualifier_;
		is_array_ = other.is_array_;
		array_dimensions_ = other.array_dimensions_;
		pointee_array_declarator_ = other.pointee_array_declarator_;
		has_unsized_outer_array_dimension_ = other.has_unsized_outer_array_dimension_;
		declarator_components_ = other.declarator_components_;
		declarator_has_legacy_projection_ = other.declarator_has_legacy_projection_;
		function_signature_ = other.function_signature_;
		member_class_name_ = other.member_class_name_;
		copy_binding_identity_from(other);
		// Note: is_pack_expansion_ is NOT copied - it's context-specific during parsing
		// and shouldn't be propagated during type substitution in template instantiation
	}

	// Get readable string representation
	std::string getReadableString() const;

	CVQualifier pointee_cv_for_pointer_conversion() const;
	TypeSpecifierNode adjusted_function_parameter_type() const;
	// [basic.type.qualifier], [dcl.fct]/5: the cv-qualifiers of the outermost
	// object only. A by-value parameter is initialized from the argument's
	// value, so these qualifiers do not participate in the parameter's type
	// identity, while cv below the top level (pointee cv) still does.
	TypeSpecifierNode without_top_level_cv() const;

	// Compare two type specifiers for function overload resolution.
	// Returns true if they represent the same parameter type signature.
	bool matches_signature(const TypeSpecifierNode& other) const;

private:
	void rebuild_legacy_declarator_projection() {
		journalTypeSpecifierRewrite(*this);
		pointer_levels_.clear();
		reference_qualifier_ = ReferenceQualifier::None;
		is_array_ = false;
		array_dimensions_.clear();
		pointee_array_declarator_ = false;
		has_unsized_outer_array_dimension_ = false;
		declarator_has_legacy_projection_ = true;

		size_t begin = 0;
		if (!declarator_components_.empty()) {
			const DeclaratorComponentKind outer = declarator_components_.front().kind;
			if (outer == DeclaratorComponentKind::LValueReference ||
				outer == DeclaratorComponentKind::RValueReference) {
				reference_qualifier_ =
					outer == DeclaratorComponentKind::LValueReference
						? ReferenceQualifier::LValueReference
						: ReferenceQualifier::RValueReference;
				begin = 1;
			}
		}

		// A single innermost Function component projects: the cold
		// function_signature carries its parameter list while the surrounding
		// pointer/array/reference wrappers project as usual. This covers a
		// callable object, a function pointer, a reference to a function, and an
		// array or pointer-to-array of callables. Two Function components still
		// have no representation (a nested callable return) and stay
		// non-projectable.
		size_t projectable_end = declarator_components_.size();
		if (!declarator_components_.empty() && declarator_components_.back().kind == DeclaratorComponentKind::Function) {
			projectable_end = declarator_components_.size() - 1;
		}

		size_t first_pointer = projectable_end;
		size_t first_array = projectable_end;
		for (size_t index = begin; index < projectable_end; ++index) {
			const DeclaratorComponent& component = declarator_components_[index];
			if (component.kind == DeclaratorComponentKind::Pointer) {
				first_pointer = std::min(first_pointer, index);
			} else if (component.kind == DeclaratorComponentKind::Array ||
				component.kind == DeclaratorComponentKind::UnknownBoundArray) {
				first_array = std::min(first_array, index);
			} else {
				declarator_has_legacy_projection_ = false;
				return;
			}
		}

		const bool arrays_outside_pointers = first_array < first_pointer || first_array == projectable_end;
		bool seen_pointer = false;
		bool seen_array = false;
		for (size_t index = begin; index < projectable_end; ++index) {
			const DeclaratorComponentKind kind = declarator_components_[index].kind;
			if (kind == DeclaratorComponentKind::Pointer) {
				if (!arrays_outside_pointers && seen_array) {
					declarator_has_legacy_projection_ = false;
					return;
				}
				seen_pointer = true;
			} else {
				if (arrays_outside_pointers && seen_pointer) {
					declarator_has_legacy_projection_ = false;
					return;
				}
				seen_array = true;
			}
		}

		for (size_t index = projectable_end; index-- > begin;) {
			const DeclaratorComponent& component = declarator_components_[index];
			if (component.kind == DeclaratorComponentKind::Pointer) {
				pointer_levels_.push_back(PointerLevel{component.cv_qualifier});
			}
		}
		for (size_t index = begin; index < projectable_end; ++index) {
			const DeclaratorComponent& component = declarator_components_[index];
			if (component.kind == DeclaratorComponentKind::Array) {
				array_dimensions_.push_back(static_cast<size_t>(component.payload));
			} else if (component.kind == DeclaratorComponentKind::UnknownBoundArray) {
				if (!array_dimensions_.empty()) {
					declarator_has_legacy_projection_ = false;
					return;
				}
				has_unsized_outer_array_dimension_ = true;
			}
		}
		if (!array_dimensions_.empty() || has_unsized_outer_array_dimension_) {
			if (arrays_outside_pointers) {
				is_array_ = true;
			} else {
				pointee_array_declarator_ = true;
			}
		}
	}

	SizeInBits size_{};  // Size in bits
	TypeQualifier qualifier_ = TypeQualifier::None;
	CVQualifier cv_qualifier_ = CVQualifier::None;  // CV-qualifier for the base type
	Token token_;
	TypeIndex type_index_;	   // Authoritative type identity (category + gTypeInfo index)
	std::vector<PointerLevel> pointer_levels_;  // Empty if not a pointer, one entry per * level
	ReferenceQualifier reference_qualifier_ = ReferenceQualifier::None;	// Reference qualifier (None, LValue, or RValue)
	bool is_array_ = false;		// True if this is an array type (T[N] or T[])
	std::vector<size_t> array_dimensions_;  // Array dimensions (e.g., int[2][3][4] -> {2, 3, 4})
	bool pointee_array_declarator_ = false;	 // True for T (*p)[N]: dimensions bind to the pointee ([dcl.ptr]/1)
	bool has_unsized_outer_array_dimension_ = false;	// True for parser-only shapes like T[][N]
	std::vector<DeclaratorComponent> declarator_components_;
	bool declarator_has_legacy_projection_ = true;
	std::optional<FunctionSignature> function_signature_;  // For function pointers
	bool is_pack_expansion_ = false;	 // True if this type is followed by ... (pack expansion)
	bool global_qualified_ = false;		 // Source spelling began with a leading `::`
	StringHandle template_parameter_name_; // Scoped type-template parameter binding
	TemplateDeclId template_decl_id_; // Published template owner; never StringHandle identity
	uint32_t template_parameter_index_ = 0; // Index within that template's parameter list
	TemplateDeclId specialization_template_decl_; // Primary for stamped specializations
	TypeId specialization_owner_type_id_; // Canonical owner for member class-template specializations
	bool specialization_is_alias_template_ = false; // Alias primaries retain their own dependent identity
	TypeId dependent_name_type_; // Canonical base; declarator wrappers remain syntax
	const SpecNonTypeArgument& specializationNttpPayload(size_t index) const {
		size_t offset = 0;
		for (size_t previous = 0; previous < index; ++previous) {
			const SpecTemplateArgKind kind = specialization_arg_kinds_[previous];
			offset += kind == SpecTemplateArgKind::NonType || kind == SpecTemplateArgKind::Value;
		}
		return specialization_nttp_args_[offset];
	}
	std::vector<SpecTemplateArgKind> specialization_arg_kinds_; // parallel to arg order
	std::vector<TypeSpecifierNode> specialization_type_args_; // Type payloads only
	std::vector<SpecNonTypeArgument> specialization_nttp_args_; // Expression or typed value identities
	std::vector<TemplateDeclId> specialization_template_args_; // Template payloads only
	std::vector<TypeId> specialization_template_arg_owners_; // Canonical enclosing specializations for template-owned primaries
	std::vector<SpecDependentTemplateArg> specialization_dependent_template_args_; // Dependent template payloads only
	const StructDeclarationNode* injected_class_declaration_ = nullptr;
	std::optional<StringHandle> member_class_name_;	// For pointer-to-member types (int Class::*)
	EntityId member_class_entity_; // Published record owner; never StringHandle identity
	TypeId member_class_type_id_; // Canonical class-specialization owner identity
	EntityId type_entity_; // Published named type entity; never StringHandle identity
	const TypeSpecifierNode* member_object_pointee_ = nullptr; // Preserved MOP pointee syntax
	std::string_view concept_constraint_;  // Non-empty if this was a constrained auto parameter (e.g., IsInt auto x)

public:
	// For concept constraints on auto parameters (C++20)
	bool has_concept_constraint() const { return !concept_constraint_.empty(); }
	std::string_view concept_constraint() const { return concept_constraint_; }
	void set_concept_constraint(std::string_view constraint) {
		journalTypeSpecifierRewrite(*this);
		concept_constraint_ = constraint;
	}
};

inline void appendDeclaratorShapeForSubstitution(
	const TypeSpecifierNode& type,
	std::vector<DeclaratorComponent>& components) {
	if (type.has_ordered_declarator()) {
		components.insert(
			components.end(),
			type.declarator_components().begin(),
			type.declarator_components().end());
		return;
	}
	if (type.reference_qualifier() == ReferenceQualifier::LValueReference) {
		components.push_back(DeclaratorComponent::lvalueReference());
	} else if (type.reference_qualifier() == ReferenceQualifier::RValueReference) {
		components.push_back(DeclaratorComponent::rvalueReference());
	}
	auto append_arrays = [&]() {
		if (type.array_dimensions().empty()) {
			if (type.is_array() || type.has_pointee_array_declarator() ||
				type.has_unsized_outer_array_dimension()) {
				components.push_back(DeclaratorComponent::unknownBoundArray());
			}
			return;
		}
		for (const size_t extent : type.array_dimensions()) {
			components.push_back(extent == 0
				? DeclaratorComponent::unknownBoundArray()
				: DeclaratorComponent::array(extent));
		}
	};
	auto append_pointers = [&]() {
		if (type.has_member_class() && type.runtime_pointer_depth() != 0) {
			TypeSpecifierNode member_pointer_type = type;
			tryBindPublishedMemberClassEntity(member_pointer_type);
			if (!member_pointer_type.has_member_class_entity() &&
				!member_pointer_type.has_member_class_type_id()) {
				throw InternalError(
					"member-pointer substitution has no published owner identity");
			}
			const CVQualifier member_pointer_cv =
				member_pointer_type.pointer_levels().empty()
					? CVQualifier::None
					: member_pointer_type.pointer_levels().front().cv_qualifier;
			components.push_back(member_pointer_type.has_member_class_type_id()
				? DeclaratorComponent::memberPointer(
					member_pointer_type.member_class_type_id(),
					member_pointer_type.category() == TypeCategory::MemberFunctionPointer,
					member_pointer_cv)
				: DeclaratorComponent::memberPointer(
					member_pointer_type.member_class_entity(),
					member_pointer_type.category() == TypeCategory::MemberFunctionPointer,
					member_pointer_cv));
			return;
		}
		for (size_t index = type.pointer_levels().size(); index-- > 0;) {
			components.push_back(DeclaratorComponent::pointer(
				type.pointer_levels()[index].cv_qualifier));
		}
	};
	if (type.has_pointee_array_declarator()) {
		if (type.has_member_class()) {
			append_pointers();
			append_arrays();
		} else {
			// The flat view stores pointer levels innermost first. A pointer to an
			// array keeps only the outermost level outside the array; remaining
			// levels belong to the array element, after the array suffix.
			const auto pointer_levels = type.pointer_levels();
			if (!pointer_levels.empty()) {
				components.push_back(DeclaratorComponent::pointer(pointer_levels.back().cv_qualifier));
			}
			append_arrays();
			if (pointer_levels.size() >= 2) {
				for (size_t index = pointer_levels.size() - 1; index-- > 0;) {
					components.push_back(DeclaratorComponent::pointer(pointer_levels[index].cv_qualifier));
				}
			}
		}
	} else {
		if (type.is_array() || type.has_unsized_outer_array_dimension()) {
			append_arrays();
		}
		append_pointers();
	}
}

// [dcl.typedef]: cv written on an alias applies to the aliased type as a whole.
// The first pointer-like component consumes it, a reference consumes it, and
// the remainder carries on to the terminal type. Arrays let it through. The
// caller owns the post-sink remainder rule; this helper only reports whether a
// component consumed the pending cv and mutates the component it lands on.
inline bool sinkAliasCvOntoComponents(std::vector<DeclaratorComponent>& components, CVQualifier& pending_cv) {
	bool applied_cv = false;
	for (DeclaratorComponent& component : components) {
		const bool is_pointer_like = component.kind == DeclaratorComponentKind::Pointer ||
			component.kind == DeclaratorComponentKind::MemberObjectPointer ||
			component.kind == DeclaratorComponentKind::MemberFunctionPointer;
		const bool is_reference = component.kind == DeclaratorComponentKind::LValueReference ||
			component.kind == DeclaratorComponentKind::RValueReference;
		if (!applied_cv && is_pointer_like) {
			component.cv_qualifier |= pending_cv;
			applied_cv = true;
		} else if (!applied_cv && is_reference) {
			applied_cv = true;
			pending_cv = CVQualifier::None;
		}
	}
	return applied_cv;
}

// Compose one alias level's declarator shape with the pending cv, then carry the
// alias's own cv into the next level. Shared by alias-ranked identity, the
// canonical adapter's ordered import, and alias substitution in semantics.
inline void appendOrderedAliasDeclaratorShape(std::vector<DeclaratorComponent>& components, const TypeSpecifierNode& alias,
	CVQualifier& pending_cv) {
	std::vector<DeclaratorComponent> alias_components;
	if (alias.has_ordered_declarator()) {
		alias_components.assign(alias.declarator_components().begin(), alias.declarator_components().end());
	} else {
		if (alias.reference_qualifier() == ReferenceQualifier::LValueReference) {
			alias_components.push_back(DeclaratorComponent::lvalueReference());
		} else if (alias.reference_qualifier() == ReferenceQualifier::RValueReference) {
			alias_components.push_back(DeclaratorComponent::rvalueReference());
		}
		auto append_arrays = [&]() {
			if (alias.array_dimensions().empty()) {
				if (alias.is_array() || alias.has_pointee_array_declarator() || alias.has_unsized_outer_array_dimension()) {
					alias_components.push_back(DeclaratorComponent::unknownBoundArray());
				}
				return;
			}
			for (const size_t extent : alias.array_dimensions()) {
				alias_components.push_back(extent == 0 ? DeclaratorComponent::unknownBoundArray() : DeclaratorComponent::array(extent));
			}
		};
		auto append_pointers = [&]() {
			if (alias.has_member_class() && alias.runtime_pointer_depth() != 0) {
				TypeSpecifierNode member_pointer_type = alias;
				tryBindPublishedMemberClassEntity(member_pointer_type);
				const CVQualifier member_cv = member_pointer_type.pointer_levels().empty() ?
					CVQualifier::None : member_pointer_type.pointer_levels().front().cv_qualifier;
				const bool is_function = member_pointer_type.category() == TypeCategory::MemberFunctionPointer;
				alias_components.push_back(member_pointer_type.has_member_class_type_id()
					? DeclaratorComponent::memberPointer(member_pointer_type.member_class_type_id(), is_function, member_cv)
					: DeclaratorComponent::memberPointer(EntityId{}, is_function, member_cv));
				return;
			}
			for (size_t index = alias.pointer_levels().size(); index-- > 0;) {
				alias_components.push_back(DeclaratorComponent::pointer(alias.pointer_levels()[index].cv_qualifier));
			}
		};
		if (alias.has_pointee_array_declarator()) {
			append_pointers();
			append_arrays();
		} else {
			if (alias.is_array() || alias.has_unsized_outer_array_dimension()) {
				append_arrays();
			}
			append_pointers();
		}
	}
	const bool applied_cv = sinkAliasCvOntoComponents(alias_components, pending_cv);
	components.insert(components.end(), alias_components.begin(), alias_components.end());
	pending_cv = applied_cv ? alias.cv_qualifier() : static_cast<CVQualifier>(pending_cv | alias.cv_qualifier());
}

inline void promoteDeclaratorShapeToOrdered(TypeSpecifierNode& type) {
	if (type.has_ordered_declarator()) {
		return;
	}
	std::vector<DeclaratorComponent> components;
	components.reserve(type.pointer_depth() + type.array_dimensions().size() + 1);
	appendDeclaratorShapeForSubstitution(type, components);
	if (components.empty()) {
		return;
	}
	type.clear_declarator_shape();
	type.set_ordered_declarator(std::move(components));
}

// Alias targets keep their existing flat array/callable representation until
// those consumers migrate. Plain pointer/reference alias targets promote so
// substitution preserves the modifier order, which is required to distinguish
// a pointer-to-reference from a valid reference-to-pointer.
inline void promoteAliasTargetDeclaratorShape(TypeSpecifierNode& target) {
	if (target.has_ordered_declarator() || target.is_array() ||
		target.has_pointee_array_declarator() ||
		target.has_unsized_outer_array_dimension() ||
		target.has_function_signature() || target.has_member_class()) {
		return;
	}
	if (target.runtime_pointer_depth() == 0 && !target.is_reference()) {
		return;
	}
	promoteDeclaratorShapeToOrdered(target);
}

// C++20 [dcl.ptr]/[dcl.ref]: a pointer component immediately outside a
// reference component denotes a pointer to reference and is ill-formed.
inline bool orderedDeclaratorFormsPointerToReference(const TypeSpecifierNode& type) {
	if (!type.has_ordered_declarator()) {
		return false;
	}
	const std::span<const DeclaratorComponent> components = type.declarator_components();
	for (size_t index = 0; index + 1 < components.size(); ++index) {
		if (components[index].kind != DeclaratorComponentKind::Pointer) {
			continue;
		}
		const DeclaratorComponentKind inner = components[index + 1].kind;
		if (inner == DeclaratorComponentKind::LValueReference ||
			inner == DeclaratorComponentKind::RValueReference) {
			return true;
		}
	}
	return false;
}

inline void promoteDeclaratorShapeToOrdered(
	TypeSpecifierNode& type,
	std::span<const ASTNode> array_bound_expressions) {
	if (type.has_ordered_declarator()) {
		return;
	}
	std::vector<DeclaratorComponent> components;
	components.reserve(type.pointer_depth() + type.array_dimensions().size() + 1);
	appendDeclaratorShapeForSubstitution(type, components);
	if (!array_bound_expressions.empty()) {
		std::vector<DeclaratorComponent> components_with_bounds;
		components_with_bounds.reserve(
			components.size() + array_bound_expressions.size());
		bool replaced_array_components = false;
		for (const DeclaratorComponent& component : components) {
			if (component.kind != DeclaratorComponentKind::Array &&
				component.kind != DeclaratorComponentKind::UnknownBoundArray) {
				components_with_bounds.push_back(component);
				continue;
			}
			if (replaced_array_components) {
				continue;
			}
			for (size_t dimension_index = 0;
				dimension_index < array_bound_expressions.size();
				++dimension_index) {
				if (!array_bound_expressions[dimension_index].has_value()) {
					components_with_bounds.push_back(
						DeclaratorComponent::unknownBoundArray());
					continue;
				}
				const size_t dimension = dimension_index < type.array_dimensions().size()
					? type.array_dimensions()[dimension_index]
					: 0;
				components_with_bounds.push_back(
					DeclaratorComponent::array(dimension));
			}
			replaced_array_components = true;
		}
		if (!replaced_array_components) {
			throw InternalError(
				"alias array bounds have no declarator array component");
		}
		components = std::move(components_with_bounds);
	}
	if (components.empty()) {
		return;
	}
	type.clear_declarator_shape();
	type.set_ordered_declarator(std::move(components));
}

template <typename BoundEvaluator>
inline bool resolveOrderedDeclaratorArrayBounds(
	TypeSpecifierNode& type,
	std::span<const ASTNode> array_bound_expressions,
	BoundEvaluator&& evaluate_bound) {
	if (!type.has_ordered_declarator()) {
		return false;
	}
	std::vector<DeclaratorComponent> components(
		type.declarator_components().begin(),
		type.declarator_components().end());
	size_t array_component_index = 0;
	for (DeclaratorComponent& component : components) {
		if (component.kind != DeclaratorComponentKind::Array &&
			component.kind != DeclaratorComponentKind::UnknownBoundArray) {
			continue;
		}
		const bool needs_bound = component.kind == DeclaratorComponentKind::Array && component.payload == 0;
		if (array_component_index == array_bound_expressions.size()) {
			// A composed alias can have concrete inner bounds from its element type.
			if (needs_bound) {
				return false;
			}
			continue;
		}
		const ASTNode& bound_expression = array_bound_expressions[array_component_index++];
		if (!needs_bound) {
			continue;
		}
		if (!bound_expression.has_value()) {
			// A missing bound record leaves the extent unresolved; the caller keeps
			// its unencodable fallback instead of aborting the compiler.
			return false;
		}
		const std::optional<size_t> bound = evaluate_bound(bound_expression);
		if (!bound.has_value() || *bound == 0) {
			return false;
		}
		component.payload = static_cast<uint64_t>(*bound);
	}
	if (array_component_index != array_bound_expressions.size()) {
		return false;
	}
	type.set_ordered_declarator(std::move(components));
	return true;
}

// A member-pointer owner is semantic identity, not pointee sugar. Carry the
// published spelling and authority from an outer pattern onto a substituted
// type so a dependent pointee cannot turn `T Owner::*` into a plain pointer.
//
// The pattern is authoritative when it publishes a TypeId or EntityId. A
// spelling-only pattern cannot confirm an identity that arrived with the
// substituted pointee, so that identity is dropped instead of surviving as a
// stale owner. When the target already names the same owner, its identity is
// the best available evidence and is kept. A pattern without any member class
// leaves the target alone: there the owner came from the substituted argument
// itself and is legitimately part of the result.
inline void applyMemberClassIdentityForSubstitution(TypeSpecifierNode& target, const TypeSpecifierNode& pattern) {
	if (!pattern.has_member_class()) {
		return;
	}
	const bool target_already_names_pattern = target.has_member_class() && target.member_class_name() == pattern.member_class_name();
	target.set_member_class_name(pattern.member_class_name());
	assert(target.has_member_class());
	if (pattern.has_member_class_type_id()) {
		target.set_member_class_type_id(pattern.member_class_type_id());
		return;
	}
	if (pattern.has_member_class_entity()) {
		target.set_member_class_entity(pattern.member_class_entity());
		return;
	}
	if (!target_already_names_pattern) {
		target.clear_member_class_authority();
	}
}

inline void applyOuterDeclaratorShapeForSubstitution(
	TypeSpecifierNode& target,
	const TypeSpecifierNode& pattern) {
	std::vector<DeclaratorComponent> components;
	components.reserve(
		pattern.declarator_components().size() +
		target.declarator_components().size() +
		target.pointer_depth() + target.array_dimensions().size() + 1);
	appendDeclaratorShapeForSubstitution(pattern, components);
	std::vector<DeclaratorComponent> substituted_components;
	substituted_components.reserve(components.capacity());
	appendDeclaratorShapeForSubstitution(target, substituted_components);
	components.insert(
		components.end(),
		substituted_components.begin(),
		substituted_components.end());
	while (components.size() > 1 &&
		(components[0].kind == DeclaratorComponentKind::LValueReference ||
		 components[0].kind == DeclaratorComponentKind::RValueReference) &&
		(components[1].kind == DeclaratorComponentKind::LValueReference ||
		 components[1].kind == DeclaratorComponentKind::RValueReference)) {
		if (components[0].kind == DeclaratorComponentKind::LValueReference ||
			components[1].kind == DeclaratorComponentKind::LValueReference) {
			components[0] = DeclaratorComponent::lvalueReference();
		} else {
			components[0] = DeclaratorComponent::rvalueReference();
		}
		components.erase(components.begin() + 1);
	}
	target.clear_declarator_shape();
	target.set_ordered_declarator(std::move(components));
	target.add_cv_qualifier(pattern.cv_qualifier());
	if (pattern.has_injected_class_declaration()) {
		target.set_injected_class_declaration(
			pattern.injected_class_declaration());
	}
	if (pattern.has_function_signature() && !target.has_function_signature()) {
		target.set_function_signature(pattern.function_signature());
	}
	applyMemberClassIdentityForSubstitution(target, pattern);
}

// A parameter spelling that already carries projected array extents denotes the
// bound argument, not an outer array wrapper: the source extents end with the
// bound argument's own extents. Appending the source extents to the bound
// argument's extents would square the shape, so the caller keeps the source
// shape instead of appending.
inline bool templateParameterArrayShapeIsProjected(const TypeSpecifierNode& target, const TypeSpecifierNode& source) {
	if (source.has_ordered_declarator() || target.has_ordered_declarator() ||
		source.has_pointee_array_declarator() || target.has_pointee_array_declarator()) {
		return false;
	}
	std::span<const size_t> source_dimensions = source.array_dimensions();
	if (source_dimensions.empty() && !source.has_unsized_outer_array_dimension()) {
		return false;
	}
	std::span<const size_t> target_dimensions = target.array_dimensions();
	if (target_dimensions.size() > source_dimensions.size()) {
		return false;
	}
	const size_t offset = source_dimensions.size() - target_dimensions.size();
	for (size_t index = 0; index < target_dimensions.size(); ++index) {
		if (target_dimensions[index] != source_dimensions[offset + index]) {
			return false;
		}
	}
	return true;
}

// The source shape already contains the bound argument's extents, so it is the
// complete substituted array shape.
inline void copyProjectedParameterArrayShape(TypeSpecifierNode& target, const TypeSpecifierNode& source) {
	target.set_array_dimensions(source.array_dimensions());
	if (source.has_unsized_outer_array_dimension()) {
		target.set_unsized_outer_array_dimension(true);
	}
}

TypeSpecifierNode typeSpecifierFromStructMemberProjection(const StructMember& member);

inline FunctionType makeFunctionTypeFromSpecifier(const TypeSpecifierNode& type_spec) {
	FunctionType type;
	type.type_index = type_spec.type_index();
	type.type_entity = type_spec.type_entity();
	type.cv_qualifier = type_spec.cv_qualifier();
	type.reference_qualifier = type_spec.reference_qualifier();
	type.array_dimensions.assign(type_spec.array_dimensions().begin(), type_spec.array_dimensions().end());
	type.pointee_array_declarator = type_spec.has_pointee_array_declarator();
	type.has_unsized_outer_array_dimension = type_spec.has_unsized_outer_array_dimension();
	type.is_pack_expansion = type_spec.is_pack_expansion();
	if (type_spec.has_template_parameter_identity()) {
		type.template_parameter_name = type_spec.template_parameter_name();
	}
	if (type_spec.has_template_parameter_decl()) {
		type.template_parameter_decl = type_spec.template_decl_id();
		type.template_parameter_index = type_spec.template_parameter_index();
	}
	type.injected_class_declaration = type_spec.injected_class_declaration();
	type.pointer_qualifiers.reserve(type_spec.pointer_levels().size());
	for (const PointerLevel& pointer_level : type_spec.pointer_levels()) {
		type.pointer_qualifiers.push_back(pointer_level.cv_qualifier);
	}
	if (type_spec.has_ordered_declarator() && !type_spec.ordered_declarator_has_legacy_projection()) {
		type.ordered_declarator_components.assign(type_spec.declarator_components().begin(), type_spec.declarator_components().end());
	}
	if (type_spec.has_member_class()) {
		type.member_class_name = type_spec.member_class_name();
	}
	if (type_spec.has_function_signature()) {
		type.callable_signature = allocatePersistentFunctionSignature(type_spec.function_signature());
	}
	return type;
}

// Return the structured name carried by a type specifier. Direct template
// parameters keep their scoped binding on the node; other dependent types use
// their registered semantic TypeInfo identity.
inline StringHandle getStructuredTypeName(const TypeSpecifierNode& type_spec) {
	if (type_spec.has_template_parameter_identity()) {
		return type_spec.template_parameter_name();
	}
	if (const TypeInfo* type_info = tryGetTypeInfo(type_spec.type_index())) {
		return type_info->name();
	}
	return {};
}

inline void TypeInfo::clearAliasTypeSpecifier() {
	journalLegacyTypeInfoInPlaceMutation(*this);
	alias_type_spec_.reset();
}

inline void TypeInfo::setAliasTypeSpecifier(const TypeSpecifierNode& type_spec) {
	journalLegacyTypeInfoInPlaceMutation(*this);
	alias_type_spec_ = std::make_unique<TypeSpecifierNode>(type_spec);
}

inline void TypeInfo::clearDeferredDecltypeExpression() {
	journalLegacyTypeInfoInPlaceMutation(*this);
	deferred_decltype_expression_.reset();
}

inline void TypeInfo::setDeferredDecltypeExpression(const ASTNode& expr) {
	journalLegacyTypeInfoInPlaceMutation(*this);
	deferred_decltype_expression_ = expr;
}

struct ResolvedAliasTypeInfo {
	TypeIndex type_index{};
	CVQualifier cv_qualifier = CVQualifier::None;
	size_t pointer_depth = 0;
	ReferenceQualifier reference_qualifier = ReferenceQualifier::None;
	bool pointee_array_declarator = false;
	bool has_ordered_declarator = false;
	std::vector<DeclaratorComponent> ordered_declarator;
	// Alias-contributed declarator components with each alias level's cv already
	// sunk onto that level's first pointer-like or reference component. The base
	// cv left after the same sinking is cv_qualifier_after_sinking. These stay
	// populated for legacy flat aliases too, where ordered_declarator does not
	// publish and the per-level pointer cv would otherwise be lost.
	std::vector<DeclaratorComponent> declarator_components;
	CVQualifier cv_qualifier_after_sinking = CVQualifier::None;
	std::optional<FunctionSignature> function_signature;
	std::optional<StringHandle> member_class_name;
	TypeId member_class_type_id{};
	EntityId member_class_entity{};
	std::vector<size_t> array_dimensions;
	// [dcl.array]/1: the alias chain applied an omitted outermost array bound.
	// Kept separately from array_dimensions so T[] stays distinct from T.
	bool has_unsized_outer_array_dimension = false;
	const TypeInfo* terminal_type_info = nullptr;
	// A chain such as `using A = T[5]` resolves to the placeholder row for `T`.
	// The row carries no structural identity, so the parameter facts are kept
	// from the alias target specifier: the denoted shape is `T` plus the
	// collected wrappers. Consumers that materialize a specifier from this
	// resolution stamp them so the shape remains importable and substitutable
	// instead of reading the placeholder's spelling.
	// The name is a lookup key only: ExpressionSubstitutor's substitution map
	// and the `has_template_parameter_identity()` gate are spelling-keyed.
	// Declaration identity is the TemplateDeclId and index pair below.
	StringHandle template_parameter_name{};
	TemplateDeclId template_parameter_decl{};
	uint32_t template_parameter_index = 0;

	TypeCategory typeEnum() const { return type_index.category(); }
	bool isArray() const {
		return !pointee_array_declarator && (!array_dimensions.empty() || has_unsized_outer_array_dimension);
	}
	size_t runtimePointerDepth() const {
		if (!has_ordered_declarator || ordered_declarator.empty()) {
			return pointer_depth;
		}
		size_t index = 0;
		while (index < ordered_declarator.size() &&
			(ordered_declarator[index].kind == DeclaratorComponentKind::Array ||
			 ordered_declarator[index].kind == DeclaratorComponentKind::UnknownBoundArray)) {
			++index;
		}
		size_t depth = 0;
		while (index < ordered_declarator.size() &&
			(ordered_declarator[index].kind == DeclaratorComponentKind::Pointer ||
			 ordered_declarator[index].kind == DeclaratorComponentKind::MemberObjectPointer ||
			 ordered_declarator[index].kind == DeclaratorComponentKind::MemberFunctionPointer)) {
			++depth;
			++index;
		}
		return depth;
	}
	bool has_member_class_owner() const {
		return static_cast<bool>(member_class_type_id) ||
			static_cast<bool>(member_class_entity) ||
			member_class_name.has_value();
	}
};

inline bool aliasTypeSpecProjectsMemberPointerOwner(
	const TypeSpecifierNode& alias_type_spec) {
	if (alias_type_spec.has_member_class_type_id() ||
		alias_type_spec.has_member_class_entity()) {
		return true;
	}
	return alias_type_spec.is_member_object_pointer() ||
		alias_type_spec.is_member_function_pointer();
}

// Project alias-chain member-pointer owner identity onto a use-site specifier.
// TypeId/EntityId are authority; spelling is only the has_member_class() bridge
// and a fallback bind key when the alias stored name alone.
inline void applyResolvedAliasMemberOwner(
	TypeSpecifierNode& type_spec,
	const ResolvedAliasTypeInfo& resolved) {
	if (!resolved.has_member_class_owner()) {
		return;
	}
	if (type_spec.has_member_class_type_id() || type_spec.has_member_class_entity()) {
		return;
	}
	if (resolved.member_class_name.has_value() && !type_spec.has_member_class()) {
		type_spec.set_member_class_name(*resolved.member_class_name);
	}
	if (resolved.member_class_type_id) {
		type_spec.set_member_class_type_id(resolved.member_class_type_id);
		return;
	}
	if (resolved.member_class_entity) {
		type_spec.set_member_class_entity(resolved.member_class_entity);
		return;
	}
	if (type_spec.has_member_class()) {
		tryBindPublishedMemberClassEntity(type_spec);
	}
}

// A resolved `using A = T[5]` denotes the template parameter with wrappers, not
// the opaque placeholder row its chain terminates on. Project the parameter
// identity kept by resolveAliasTypeInfo so import and substitution keep the
// structural `T` instead of the row's spelling. The setters below clear a
// dependent-name or specialization stamp, so a target that already publishes
// one is a contradiction rather than something to discard silently.
inline void applyResolvedAliasTemplateParameter(TypeSpecifierNode& type_spec, const ResolvedAliasTypeInfo& resolved) {
	if (!resolved.template_parameter_name.isValid() && !resolved.template_parameter_decl) {
		return;
	}
	if (type_spec.has_template_specialization() || type_spec.has_dependent_name_type()) {
		throw InternalError("resolved alias template-parameter stamp would clear a structural type stamp");
	}
	if (resolved.template_parameter_name.isValid()) {
		type_spec.set_template_parameter_identity(resolved.template_parameter_name);
	}
	if (resolved.template_parameter_decl) {
		type_spec.set_template_parameter_decl(resolved.template_parameter_decl, resolved.template_parameter_index);
	}
}

// Follow a TypeAlias chain until a non-alias terminal type is reached while
// accumulating alias-applied indirection, reference collapsing, function
// signatures, and array extents in outermost-to-innermost order.
inline ResolvedAliasTypeInfo resolveAliasTypeInfo(TypeIndex type_index) {
	ResolvedAliasTypeInfo resolved;
	resolved.type_index = type_index;
	if (!type_index.is_valid()) {
		return resolved;
	}
	std::vector<DeclaratorComponent> alias_declarator_components;
	bool has_ordered_alias_declarator = false;
	CVQualifier sunk_pending_cv = CVQualifier::None;
	std::vector<DeclaratorComponent> sunk_alias_declarator_components;
	auto finalize = [&]() {
		resolved.declarator_components = std::move(sunk_alias_declarator_components);
		resolved.cv_qualifier_after_sinking = sunk_pending_cv;
		if (has_ordered_alias_declarator) {
			resolved.has_ordered_declarator = true;
			resolved.ordered_declarator = std::move(alias_declarator_components);
		}
		return resolved;
	};

	auto appendArrayDimensions = [](std::vector<size_t>& dims, std::span<const size_t> suffix) {
		if (suffix.empty()) {
			return;
		}
		dims.insert(dims.end(), suffix.begin(), suffix.end());
	};

	TypeIndex current_type_index = type_index;
	size_t depth_limit = getTypeInfoCount();
	while (current_type_index.is_valid() && depth_limit-- > 0) {
		const TypeInfo* type_info = tryGetTypeInfo(current_type_index);
		if (!type_info) {
			break;
		}

		resolved.terminal_type_info = type_info;
		if (type_info->isTypeAlias()) {
			if (const TypeSpecifierNode* alias_type_spec = type_info->aliasTypeSpecifier()) {
				has_ordered_alias_declarator |=
					alias_type_spec->has_ordered_declarator();
				appendDeclaratorShapeForSubstitution(
					*alias_type_spec,
					alias_declarator_components);
				appendOrderedAliasDeclaratorShape(
					sunk_alias_declarator_components,
					*alias_type_spec,
					sunk_pending_cv);
				resolved.cv_qualifier |= alias_type_spec->cv_qualifier();
				resolved.pointer_depth += alias_type_spec->pointer_depth();
				if (alias_type_spec->reference_qualifier() == ReferenceQualifier::LValueReference) {
					resolved.reference_qualifier = ReferenceQualifier::LValueReference;
				} else if (resolved.reference_qualifier == ReferenceQualifier::None &&
						   alias_type_spec->reference_qualifier() == ReferenceQualifier::RValueReference) {
					resolved.reference_qualifier = ReferenceQualifier::RValueReference;
				}
				if (!resolved.function_signature.has_value() && alias_type_spec->has_function_signature()) {
					resolved.function_signature = alias_type_spec->function_signature();
				}
				resolved.pointee_array_declarator |=
					alias_type_spec->has_pointee_array_declarator();
				if (aliasTypeSpecProjectsMemberPointerOwner(*alias_type_spec)) {
					if (!resolved.member_class_name.has_value() &&
						alias_type_spec->has_member_class()) {
						resolved.member_class_name =
							alias_type_spec->member_class_name();
					}
					if (!resolved.member_class_type_id &&
						alias_type_spec->has_member_class_type_id()) {
						resolved.member_class_type_id =
							alias_type_spec->member_class_type_id();
					}
					if (!resolved.member_class_entity &&
						alias_type_spec->has_member_class_entity()) {
						resolved.member_class_entity =
							alias_type_spec->member_class_entity();
					}
				}
				if (alias_type_spec->is_array() ||
					alias_type_spec->has_pointee_array_declarator()) {
					appendArrayDimensions(resolved.array_dimensions, alias_type_spec->array_dimensions());
					if (alias_type_spec->has_unsized_outer_array_dimension()) {
						resolved.has_unsized_outer_array_dimension = true;
					}
				}
				// The chain terminates on the placeholder row for a template
				// parameter, which carries no structural identity. Keep the
				// parameter facts from the level whose target names it; the
				// innermost such level wins because the walk ends there.
				if (alias_type_spec->has_template_parameter_decl()) {
					resolved.template_parameter_decl = alias_type_spec->template_decl_id();
					resolved.template_parameter_index = alias_type_spec->template_parameter_index();
				}
				if (alias_type_spec->has_template_parameter_identity()) {
					resolved.template_parameter_name = alias_type_spec->template_parameter_name();
				}
			}
		}

		TypeIndex next_type_index = type_info->type_index_;
		if (type_info->isTypeAlias()) {
			if (const TypeSpecifierNode* alias_type_spec = type_info->aliasTypeSpecifier()) {
				TypeIndex alias_spec_type_index = alias_type_spec->type_index();
				if (!alias_spec_type_index.is_valid() &&
					alias_type_spec->category() != TypeCategory::Invalid) {
					alias_spec_type_index = nativeTypeIndex(alias_type_spec->category());
				}
				// Prefer a concrete materialized alias specifier over a stale
				// placeholder target left in TypeInfo::type_index_ (e.g. Auto
				// registered before the dependent member alias was resolved).
				// Do not call typeIndexContainsDependentPlaceholder here — it
				// recurses through resolveAliasTypeInfo.
				auto is_placeholder_like_category = [](TypeCategory cat) {
					return isPlaceholderAutoType(cat) ||
						   cat == TypeCategory::Template ||
						   cat == TypeCategory::Invalid;
				};
				auto stored_target_unusable = [&](TypeIndex stored) {
					if (!stored.is_valid() ||
						stored.index() == current_type_index.index() ||
						is_placeholder_like_category(stored.category())) {
						return true;
					}
					if (const TypeInfo* stored_info = tryGetTypeInfo(stored)) {
						if (is_placeholder_like_category(stored_info->typeEnum()) ||
							stored_info->isDependentPlaceholder()) {
							return true;
						}
					}
					return false;
				};
				const bool alias_spec_usable =
					alias_spec_type_index.is_valid() &&
					!is_placeholder_like_category(alias_type_spec->category());
				if (alias_spec_usable && stored_target_unusable(next_type_index)) {
					next_type_index =
						alias_spec_type_index.withCategory(alias_type_spec->category());
				} else if (alias_spec_type_index.is_valid() &&
					(!next_type_index.is_valid() ||
					 next_type_index.index() == current_type_index.index())) {
					next_type_index =
						alias_spec_type_index.withCategory(alias_type_spec->category());
				}
			}
		}

		if (!type_info->isTypeAlias() ||
			!next_type_index.is_valid() ||
			next_type_index.index() == current_type_index.index()) {
			if (type_info->isTypeAlias() && !next_type_index.is_valid() && type_info->typeEnum() != TypeCategory::Invalid) {
				TypeIndex canonical_type_index = nativeTypeIndex(type_info->typeEnum());
				resolved.type_index = canonical_type_index.is_valid()
										  ? canonical_type_index
										  : current_type_index.withCategory(type_info->typeEnum());
			} else {
				resolved.type_index = current_type_index.withCategory(type_info->typeEnum());
			}
			return finalize();
		}

		current_type_index = next_type_index;
	}

	if (const TypeInfo* type_info = tryGetTypeInfo(current_type_index)) {
		resolved.terminal_type_info = type_info;
		resolved.type_index = current_type_index.withCategory(type_info->typeEnum());
	}
	return finalize();
}

// [dcl.array], [dcl.ptr]: `Row* p[N]` with `using Row = int[2]` is an array of
// pointers to that array. One flat bounds list cannot hold both extents, so
// the interleaved shape is an ordered declarator. The base identity is the
// array element; the alias's stored size must not be applied again.
inline bool tryFormArrayOfPointerToArray(TypeSpecifierNode& type, std::span<const size_t> outer_extents) {
	if (outer_extents.empty() || type.has_ordered_declarator() || type.runtime_pointer_depth() == 0 || type.is_array_object()) {
		return false;
	}
	for (const size_t extent : outer_extents) {
		if (extent == 0) {
			return false;
		}
	}
	const bool use_site_has_array = type.has_pointee_array_declarator() || type.is_array() ||
		type.has_unsized_outer_array_dimension();
	const ResolvedAliasTypeInfo alias = resolveAliasTypeInfo(type.type_index());
	const bool alias_has_array = alias.has_ordered_declarator || !alias.array_dimensions.empty() ||
		alias.pointee_array_declarator;
	if (!use_site_has_array && !alias_has_array) {
		return false;
	}
	std::vector<DeclaratorComponent> components;
	components.reserve(outer_extents.size() + type.pointer_depth() + alias.array_dimensions.size() + 1);
	for (const size_t extent : outer_extents) {
		components.push_back(DeclaratorComponent::array(extent));
	}
	appendDeclaratorShapeForSubstitution(type, components);
	if (!use_site_has_array) {
		if (alias.has_ordered_declarator) {
			components.insert(components.end(), alias.ordered_declarator.begin(), alias.ordered_declarator.end());
		} else {
			for (const size_t extent : alias.array_dimensions) {
				if (extent == 0) {
					return false;
				}
				components.push_back(DeclaratorComponent::array(extent));
			}
		}
	}
	if (alias.type_index.is_valid()) {
		type.set_type_index(alias.type_index);
	}
	type.set_ordered_declarator(std::move(components));
	return true;
}

inline CVQualifier TypeSpecifierNode::pointee_cv_for_pointer_conversion() const {
	const size_t depth = pointer_depth();
	if (depth == 0) {
		return CVQualifier::None;
	}
	CVQualifier pointee_cv = depth == 1 ? cv_qualifier_ : pointer_levels_[depth - 2].cv_qualifier;
	if (depth != 1 || token_.handle() == StringHandle{}) {
		return pointee_cv;
	}

	auto type_it = getTypesByNameMap().find(token_.handle());
	if (type_it == getTypesByNameMap().end() || !type_it->second || !type_it->second->isTypeAlias()) {
		return pointee_cv;
	}

	const ResolvedAliasTypeInfo alias_info =
		resolveAliasTypeInfo(type_it->second->registeredTypeIndex().withCategory(type_it->second->typeEnum()));
	if (alias_info.pointer_depth != depth) {
		return pointee_cv;
	}

	TypeIndex alias_resolved_index = alias_info.type_index;
	if (alias_resolved_index.category() == TypeCategory::Invalid) {
		alias_resolved_index = alias_resolved_index.withCategory(alias_info.typeEnum());
	}
	TypeIndex spec_resolved_index = canonicalize_type_alias(type_index_).resolvedTypeIndex();
	if (alias_resolved_index.is_valid() && spec_resolved_index.is_valid() &&
		alias_resolved_index != spec_resolved_index) {
		return pointee_cv;
	}

	return alias_info.cv_qualifier;
}

inline TypeSpecifierNode TypeSpecifierNode::without_top_level_cv() const {
	TypeSpecifierNode adjusted = *this;
	if (adjusted.has_ordered_declarator() && !adjusted.ordered_declarator_has_legacy_projection()) {
		DeclaratorComponent& outer = adjusted.declarator_components_.front();
		if (outer.kind == DeclaratorComponentKind::LValueReference || outer.kind == DeclaratorComponentKind::RValueReference) {
			return adjusted;
		}
		if (outer.kind == DeclaratorComponentKind::Pointer) {
			outer.cv_qualifier = CVQualifier::None;
		}
		adjusted.rebuild_legacy_declarator_projection();
		return adjusted;
	}
	if (adjusted.reference_qualifier_ != ReferenceQualifier::None) {
		return adjusted;
	}
	if (adjusted.pointer_levels_.empty()) {
		// An array type has no top-level qualifiers of its own: cv written on
		// it qualifies the element type, so it is not removed here.
		if (!adjusted.is_array()) {
			adjusted.cv_qualifier_ = CVQualifier::None;
		}
		return adjusted;
	}

	// The top-level cv of a pointer object is the outermost pointer's own cv;
	// every pointee cv stays on its type. Only at depth one is the pointee cv the
	// base cv, which the alias path resolves through the base's spelling. At
	// depth two or more folding the "pointee cv" onto the base would move an inner
	// pointer's cv onto the pointee and drop the pointee's own cv.
	if (adjusted.pointer_levels_.size() == 1) {
		adjusted.cv_qualifier_ = adjusted.pointee_cv_for_pointer_conversion();
	}
	adjusted.pointer_levels_.back().cv_qualifier = CVQualifier::None;
	if (adjusted.has_ordered_declarator() &&
		adjusted.declarator_components_.front().kind == DeclaratorComponentKind::Pointer) {
		adjusted.declarator_components_.front().cv_qualifier = CVQualifier::None;
		adjusted.rebuild_legacy_declarator_projection();
	}
	return adjusted;
}

inline TypeSpecifierNode TypeSpecifierNode::adjusted_function_parameter_type() const {
	if (has_ordered_declarator() && !ordered_declarator_has_legacy_projection()) {
		const DeclaratorComponentKind outer_kind = declarator_components_.front().kind;
		if (outer_kind == DeclaratorComponentKind::Array || outer_kind == DeclaratorComponentKind::UnknownBoundArray) {
			// [dcl.fct]/5: an array parameter adjusts to a pointer to its
			// element type. Decay the outer ordered component instead of
			// dropping the non-projectable spine and passing the array through.
			TypeSpecifierNode adjusted = *this;
			adjusted.declarator_components_.erase(adjusted.declarator_components_.begin());
			adjusted.prepend_ordered_declarator_component(DeclaratorComponent::pointer(CVQualifier::None));
			return adjusted;
		}
	}
	return without_top_level_cv();
}

inline bool TypeSpecifierNode::matches_signature(const TypeSpecifierNode& other) const {
	const TypeSpecifierNode self = adjusted_function_parameter_type();
	const TypeSpecifierNode other_adjusted = other.adjusted_function_parameter_type();
	if (!self.has_same_ordered_declarator(other_adjusted)) {
		return false;
	}

	struct EffectiveSignatureType {
		TypeIndex type_index{};
		TypeCategory category = TypeCategory::Invalid;
		size_t pointer_depth = 0;
		CVQualifier cv_qualifier = CVQualifier::None;
		ReferenceQualifier reference_qualifier = ReferenceQualifier::None;
		std::string_view token_value;
	};

	auto makeEffectiveSignatureType = [](const TypeSpecifierNode& type_spec) {
		EffectiveSignatureType effective;
		const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(type_spec.type_index_);
		effective.type_index = resolved_alias.type_index.is_valid()
			? resolved_alias.type_index.withCategory(resolved_alias.typeEnum())
			: type_spec.type_index_.withCategory(type_spec.type_index_.category());
		effective.category = effective.type_index.category();
		if (effective.category == TypeCategory::Invalid) {
			effective.category = type_spec.type_index_.category();
		}
		effective.pointer_depth = type_spec.runtime_pointer_depth() + resolved_alias.runtimePointerDepth();
		effective.cv_qualifier = type_spec.cv_qualifier_ | resolved_alias.cv_qualifier;
		effective.reference_qualifier = type_spec.reference_qualifier_ != ReferenceQualifier::None
			? type_spec.reference_qualifier_
			: resolved_alias.reference_qualifier;
		effective.token_value = type_spec.token_.value();
		return effective;
	};

	const EffectiveSignatureType self_effective = makeEffectiveSignatureType(self);
	const EffectiveSignatureType other_effective = makeEffectiveSignatureType(other_adjusted);

	if (self_effective.category != other_effective.category) {
		return false;
	}
	if (needs_type_index(self_effective.category)) {
		if (self_effective.type_index.is_valid() && other_effective.type_index.is_valid() &&
			self_effective.type_index != other_effective.type_index) {
			return false;
		}
		if ((!self_effective.type_index.is_valid() || !other_effective.type_index.is_valid()) &&
			self_effective.token_value != other_effective.token_value) {
			return false;
		}
	}

	// For function signature matching, top-level CV qualifiers on value types are ignored.
	// CV qualifiers below the top level still matter for pointers/references.
	const bool has_indirection =
		self_effective.pointer_depth != 0 || self_effective.reference_qualifier != ReferenceQualifier::None;
	if (has_indirection && self_effective.cv_qualifier != other_effective.cv_qualifier) {
		return false;
	}

	// Check reference qualifiers
	if (self_effective.reference_qualifier != other_effective.reference_qualifier)
		return false;

	// Check pointer depth and qualifiers at each level. Ordered declarators
	// already compared their complete spine, so only legacy or mixed pairs need
	// the flat projection here.
	if (self_effective.pointer_depth != other_effective.pointer_depth)
		return false;
	if (!self.has_ordered_declarator() || !other_adjusted.has_ordered_declarator()) {
		const size_t shared_explicit_pointer_depth = std::min(self.pointer_levels_.size(), other_adjusted.pointer_levels_.size());
		for (size_t i = 0; i < shared_explicit_pointer_depth; ++i) {
			if (self.pointer_levels_[i].cv_qualifier != other_adjusted.pointer_levels_[i].cv_qualifier)
				return false;
		}
	}

	return true;
}

// Internal recursive worker behind templateArgInfoContainsDependentPlaceholder().
// The explicit depth limit keeps malformed/self-referential type graphs from
// recursing forever while the public wrapper chooses a traversal budget.
inline bool templateArgInfoContainsDependentPlaceholderImpl(const TypeInfo::TemplateArgInfo& arg_info, size_t depth_limit);

inline size_t getDependentPlaceholderTraversalBudget() {
	// Use a fixed safe recursion budget so pathological graphs cannot scale stack
	// usage with translation-unit size. Valid template/type nesting should remain
	// far below this limit.
	return 256;
}

inline bool typeInfoStillUsesDependentPlaceholderImpl(const TypeInfo& type_info, size_t depth_limit) {
	if (depth_limit == 0) {
		// Exhausting the traversal budget means we could not prove the type is fully
		// concrete. Treat it as still dependent so late materialization/codegen does
		// not commit a potentially malformed instantiation. Invalid TypeIndex values
		// below remain non-dependent because they do not represent traversable type
		// structure at all.
		return true;
	}
	if (type_info.isDependentPlaceholder()) {
		return true;
	}
	if (!type_info.isTemplateInstantiation()) {
		return false;
	}

	for (const auto& nested_arg : type_info.templateArgs()) {
		if (templateArgInfoContainsDependentPlaceholderImpl(nested_arg, depth_limit - 1)) {
			return true;
		}
	}
	return false;
}

inline bool typeIndexContainsDependentPlaceholder(TypeIndex type_index, size_t depth_limit) {
	if (depth_limit == 0) {
		return true;
	}
	if (!type_index.is_valid()) {
		return false;
	}

	if (const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(type_index);
		resolved_alias.terminal_type_info != nullptr) {
		return typeInfoStillUsesDependentPlaceholderImpl(
			*resolved_alias.terminal_type_info,
			depth_limit);
	}
	return false;
}

inline bool typeIndexContainsDependentPlaceholder(TypeIndex type_index) {
	return typeIndexContainsDependentPlaceholder(type_index, getDependentPlaceholderTraversalBudget());
}

inline bool templateArgInfoContainsDependentPlaceholderImpl(const TypeInfo::TemplateArgInfo& arg_info, size_t depth_limit) {
	if (depth_limit == 0) {
		return true;
	}
	if (arg_info.dependent_name.isValid() || arg_info.dependent_expr().has_value()) {
		return true;
	}
	return typeIndexContainsDependentPlaceholder(arg_info.type_index, depth_limit);
}

inline bool templateArgInfoContainsDependentPlaceholder(const TypeInfo::TemplateArgInfo& arg_info) {
	return templateArgInfoContainsDependentPlaceholderImpl(arg_info, getDependentPlaceholderTraversalBudget());
}

inline bool typeSpecStillUsesDependentPlaceholder(const TypeSpecifierNode& type_spec) {
	// Placeholder Auto / decltype(auto) on a function signature is unresolved whether
	// or not a TypeIndex slot exists. A valid Auto index often means a dependent alias
	// target was registered before materialization and never rewritten — that must not
	// reach IR. (Abbreviated-template `auto` parameters are substituted away before
	// codegen; intentional undeduced auto returns are gated by the same check until
	// deduce_and_update_auto_return_type rewrites them.)
	// A parser-created TypeSpecifierNode can also retain the identity of a template
	// parameter after its TypeIndex has been normalized to a concrete-looking
	// category. For ordinary types this remains the canonical dependence marker
	// until substitution rewrites the node. Callable wrappers can retain that
	// identity after their structured signature has been substituted, so inspect
	// the signature and TypeIndex below before deciding they are still dependent.
	if ((type_spec.has_template_parameter_identity() &&
			!type_spec.has_function_signature()) ||
		isPlaceholderAutoType(type_spec.type())) {
		return true;
	}
	if (typeIndexContainsDependentPlaceholder(type_spec.type_index())) {
		return true;
	}
	if (type_spec.is_pack_expansion()) {
		return true;
	}
	if (!type_spec.has_function_signature()) {
		return false;
	}

	auto function_type_is_dependent = [&](const FunctionType& root_type, auto&& self, size_t depth_limit) -> bool {
		if (depth_limit == 0) {
			return true;
		}
		if (root_type.template_parameter_name.isValid() || root_type.template_parameter_decl || root_type.is_pack_expansion ||
			typeIndexContainsDependentPlaceholder(root_type.type_index, depth_limit)) {
			return true;
		}
		if (!root_type.callable_signature) {
			return false;
		}
		const FunctionSignature& nested_signature = *root_type.callable_signature;
		if (nested_signature.noexcept_expression.has_value()) {
			return true;
		}
		if (nested_signature.hasStructuredTypes() && self(nested_signature.return_type(), self, depth_limit - 1)) {
			return true;
		}
		for (const FunctionType& parameter_type : nested_signature.parameter_types()) {
			if (self(parameter_type, self, depth_limit - 1)) {
				return true;
			}
		}
		if (typeIndexContainsDependentPlaceholder(nested_signature.return_type_index, depth_limit - 1)) {
			return true;
		}
		for (TypeIndex parameter_type_index : nested_signature.parameter_type_indices) {
			if (typeIndexContainsDependentPlaceholder(parameter_type_index, depth_limit - 1)) {
				return true;
			}
		}
		return false;
	};

	const FunctionSignature& signature = type_spec.function_signature();
	if (signature.noexcept_expression.has_value()) {
		return true;
	}
	const size_t depth_limit = getDependentPlaceholderTraversalBudget();
	if (signature.hasStructuredTypes() && function_type_is_dependent(signature.return_type(), function_type_is_dependent, depth_limit)) {
		return true;
	}
	for (const FunctionType& parameter_type : signature.parameter_types()) {
		if (function_type_is_dependent(parameter_type, function_type_is_dependent, depth_limit)) {
			return true;
		}
	}
	if (typeIndexContainsDependentPlaceholder(signature.return_type_index, depth_limit)) {
		return true;
	}
	for (TypeIndex parameter_type_index : signature.parameter_type_indices) {
		if (typeIndexContainsDependentPlaceholder(parameter_type_index, depth_limit)) {
			return true;
		}
	}
	return false;
}

inline TypeIndex getCanonicalConversionTargetType(const TypeSpecifierNode& type_spec) {
	TypeIndex target_type_index = type_spec.type_index();
	if (!target_type_index.is_valid() && type_spec.type() != TypeCategory::Invalid) {
		target_type_index = nativeTypeIndex(type_spec.type());
	}
	return canonicalize_conversion_target_type(target_type_index);
}

// Placeholder-type deduction helper shared by parser and semantic analysis.
// Plain `auto` follows template-argument-deduction-style stripping of top-level
// references/cv for value returns, while `decltype(auto)` preserves the exact
// type category and qualifiers of the deduced expression.
inline TypeSpecifierNode finalizePlaceholderTypeDeduction(TypeCategory placeholder_cat, TypeSpecifierNode deduced_type) {
	assert(isPlaceholderAutoType(placeholder_cat));
	if (placeholder_cat != TypeCategory::Auto) {
		return deduced_type;
	}

	deduced_type.set_reference_qualifier(ReferenceQualifier::None);
	if (deduced_type.runtime_pointer_depth() == 0 && !deduced_type.is_array()) {
		deduced_type.set_cv_qualifier(CVQualifier::None);
	}
	return deduced_type;
}

// C++20 [conv.array]/1 context for placeholder deduction. Value `auto` decays
// an array initializer; reference declarators bind the array itself.
enum class PlaceholderArrayDeduction : uint8_t {
	PreserveArray,
	DecayToPointer
};

inline void applyArrayToPointerDecay(TypeSpecifierNode& deduced_type) {
	if (deduced_type.has_ordered_declarator() && !deduced_type.declarator_components().empty()) {
		const DeclaratorComponentKind outer = deduced_type.declarator_components().front().kind;
		if (outer == DeclaratorComponentKind::Array || outer == DeclaratorComponentKind::UnknownBoundArray) {
			deduced_type.remove_outermost_ordered_declarator_component();
			deduced_type.prepend_ordered_declarator_component(DeclaratorComponent::pointer(CVQualifier::None));
		}
		return;
	}
	if (deduced_type.has_pointee_array_declarator() || !deduced_type.is_array()) {
		return;
	}
	const bool has_inner_extents = deduced_type.array_dimensions().size() > 1;
	deduced_type.set_reference_qualifier(ReferenceQualifier::None);
	deduced_type.add_pointer_level();
	if (has_inner_extents) {
		deduced_type.remove_outermost_array_dimension();
		deduced_type.set_pointee_array_declarator(true);
		// Preserve the row's element pointer inside the array suffix. The flat
		// representation cannot distinguish that pointer from the new outer one.
		promoteDeclaratorShapeToOrdered(deduced_type);
	} else {
		deduced_type.set_array_dimensions({});
	}
}

// C++20 [conv.func]/1: a value initialized from a function lvalue stores a
// function pointer. `auto` deduction keeps the dereferenced function type, so
// convert it here before the local variable reaches lowering.
inline void applyFunctionToPointerDecay(TypeSpecifierNode& deduced_type) {
	if (deduced_type.category() != TypeCategory::Function || !deduced_type.has_function_signature()) {
		return;
	}
	TypeSpecifierNode decayed(
		nativeTypeIndex(TypeCategory::FunctionPointer),
		get_type_size_bits(TypeCategory::FunctionPointer),
		deduced_type.token(),
		CVQualifier::None,
		ReferenceQualifier::None);
	decayed.set_function_signature(deduced_type.function_signature());
	deduced_type = std::move(decayed);
}

// Record an expression value category on the type decltype and overload
// ranking read. An ordered spine keeps that category as its outermost
// component; canonical import ignores a flat qualifier once components exist.
inline void attachExpressionValueCategory(TypeSpecifierNode& type, ReferenceQualifier category) {
	if (category == ReferenceQualifier::None) {
		return;
	}
	type.set_reference_qualifier(category);
	if (!type.has_ordered_declarator() || type.declarator_components().empty()) {
		return;
	}
	const DeclaratorComponentKind outer = type.declarator_components().front().kind;
	const bool category_already_outermost =
		(category == ReferenceQualifier::LValueReference && outer == DeclaratorComponentKind::LValueReference) ||
		(category == ReferenceQualifier::RValueReference && outer == DeclaratorComponentKind::RValueReference);
	if (category_already_outermost) {
		return;
	}
	if (outer == DeclaratorComponentKind::LValueReference || outer == DeclaratorComponentKind::RValueReference) {
		type.remove_outermost_ordered_declarator_component();
	}
	type.prepend_ordered_declarator_component(category == ReferenceQualifier::RValueReference ?
		DeclaratorComponent::rvalueReference() : DeclaratorComponent::lvalueReference());
}

// Apply placeholder deduction for a variable declarator.
// - `decltype(auto)` keeps the exact deduced expression type.
// - value `auto` strips top-level reference/cv from the expression type and
//   applies the array-to-pointer conversion to an array initializer.
// - reference declarators retain referred-to cv, combine declarator cv, and
//   apply forwarding-reference collapsing (`auto&`, `const auto&`, `auto&&`).
inline TypeSpecifierNode applyPlaceholderDeclaratorDeduction(
	TypeCategory placeholder_cat,
	const TypeSpecifierNode& declarator_type,
	TypeSpecifierNode deduced_expr_type,
	PlaceholderArrayDeduction array_deduction) {
	assert(isPlaceholderAutoType(placeholder_cat));
	if (placeholder_cat == TypeCategory::DeclTypeAuto) {
		return deduced_expr_type;
	}

	const ReferenceQualifier declarator_ref = declarator_type.reference_qualifier();
	if (array_deduction == PlaceholderArrayDeduction::DecayToPointer && declarator_ref == ReferenceQualifier::None) {
		applyArrayToPointerDecay(deduced_expr_type);
		applyFunctionToPointerDecay(deduced_expr_type);
	}
	const ReferenceQualifier initializer_ref = deduced_expr_type.reference_qualifier();
	const CVQualifier initializer_cv = deduced_expr_type.cv_qualifier();
	TypeSpecifierNode result = finalizePlaceholderTypeDeduction(placeholder_cat, deduced_expr_type);
	if (declarator_ref == ReferenceQualifier::LValueReference || (declarator_ref == ReferenceQualifier::RValueReference &&
		initializer_ref == ReferenceQualifier::LValueReference)) {
		result.set_reference_qualifier(ReferenceQualifier::LValueReference);
	} else {
		result.set_reference_qualifier(declarator_ref);
	}
	if (declarator_ref != ReferenceQualifier::None) {
		result.set_cv_qualifier(static_cast<CVQualifier>(static_cast<uint8_t>(initializer_cv) | static_cast<uint8_t>(declarator_type.cv_qualifier())));
	} else if (declarator_type.cv_qualifier() != CVQualifier::None) {
		result.set_cv_qualifier(declarator_type.cv_qualifier());
	}
	if (result.has_ordered_declarator() && !result.declarator_components().empty() && (result.is_reference() || result.is_rvalue_reference())) {
		const DeclaratorComponentKind outer = result.declarator_components().front().kind;
		if (outer != DeclaratorComponentKind::LValueReference && outer != DeclaratorComponentKind::RValueReference) {
			result.prepend_ordered_declarator_component(result.is_rvalue_reference()
				? DeclaratorComponent::rvalueReference() : DeclaratorComponent::lvalueReference());
		}
	}
	return result;
}

// Defined in AstNodeTypes.cpp. An ordered declarator's component payload only
// names the wrapper at each level; every array extent comes from the canonical
// array shape. Returns 0 when the shape cannot be imported canonically or has
// no object size, so sizeof rejects it instead of reading a second store.
int getCanonicalOrderedDeclaratorSizeBits(const TypeSpecifierNode& type_spec);

// Compute the size in bits of the value type described by a TypeSpecifierNode.
// Per C++20 [expr.sizeof], this returns the object representation size for complete types.
// For Struct/UserDefined: authoritative lookup via toBits(StructTypeInfo::total_size).value,
//   falling back to TypeInfo::fallback_size_bits_ for typedefs/aliases.
// For scalars: delegates to get_type_size_bits().
// Final fallback: type_spec.size_in_bits() (set during parsing).
// Returns 0 only for genuinely incomplete or void types.
inline int getTypeSpecSizeBits(const TypeSpecifierNode& type_spec) {
	if (type_spec.has_ordered_declarator()) {
		return getCanonicalOrderedDeclaratorSizeBits(type_spec);
	}
	// Pointers are always 64 bits on x64 regardless of the pointee type
	if (type_spec.runtime_pointer_depth() > 0) {
		return 64;
	}
	TypeCategory t = type_spec.type();
	TypeIndex idx = type_spec.type_index();
	if (idx.is_valid()) {
		const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(idx);
		if (const TypeInfo* ti = resolved_alias.terminal_type_info) {
			if (const StructTypeInfo* struct_info = ti->getStructInfo()) {
				// Incomplete class layouts have no object size for sizeof/array bounds.
				if (!struct_info->hasCompleteObjectLayout()) {
					return 0;
				}
			}
			if (ti->hasStoredSize()) {
				return ti->sizeInBits().value;
			}
		}
		TypeIndex canonical_index = resolved_alias.type_index;
		if (canonical_index.is_valid()) {
			TypeCategory canonical_type = canonical_index.category();
			if (!needs_type_index(canonical_type)) {
				int bits = get_type_size_bits(canonical_type);
				if (bits > 0) {
					return bits;
				}
			}
		}
	}
	if (!needs_type_index(t)) {
		int bits = get_type_size_bits(t);
		if (bits > 0)
			return bits;
	}
	// Fallback: the parser may have stored the correct size directly
	int stored = static_cast<int>(type_spec.size_in_bits());
	if (stored > 0)
		return stored;
	return 0;
}

// Unified helper: creates a TypeInfo for a type alias, copies pointer_depth,
// reference_qualifier, and function_signature from the TypeSpecifierNode, then
// registers it in gTypesByName.  Returns a reference for callers that need to
// do additional work (e.g. namespace-qualified registration).
TypeCreationResult register_type_alias(StringHandle name, const TypeSpecifierNode& type_spec, NamespaceHandle ns = NamespaceHandle{});

void journalDeclarationNodeRewrite(DeclarationNode& node);

class DeclarationNode {
public:
	DeclarationNode() = default;
	DeclarationNode(const TypeSpecifierNode& type_node, Token identifier)
		: type_node_(type_node), identifier_(std::move(identifier)), custom_alignment_(0), is_parameter_pack_(false), is_unsized_array_(false) {}
	DeclarationNode(ASTNode type_node, Token identifier)
		: DeclarationNode(type_node.as<TypeSpecifierNode>(), std::move(identifier)) {}
	DeclarationNode(const TypeSpecifierNode& type_node, Token identifier, std::optional<ASTNode> array_size)
		: type_node_(type_node), identifier_(std::move(identifier)), custom_alignment_(0), is_parameter_pack_(false), is_unsized_array_(false) {
		if (array_size.has_value()) {
			array_dimensions_.push_back(*array_size);
		}
	}
	DeclarationNode(ASTNode type_node, Token identifier, std::optional<ASTNode> array_size)
		: DeclarationNode(type_node.as<TypeSpecifierNode>(), std::move(identifier), std::move(array_size)) {}
	// Multidimensional array constructor
	DeclarationNode(const TypeSpecifierNode& type_node, Token identifier, std::vector<ASTNode> array_dimensions)
		: type_node_(type_node), identifier_(std::move(identifier)), array_dimensions_(std::move(array_dimensions)), custom_alignment_(0), is_parameter_pack_(false), is_unsized_array_(false) {}
	DeclarationNode(ASTNode type_node, Token identifier, std::vector<ASTNode> array_dimensions)
		: DeclarationNode(type_node.as<TypeSpecifierNode>(), std::move(identifier), std::move(array_dimensions)) {}

	ASTNode type_node() const { return ASTNode(&type_node_); }
	TypeSpecifierNode& type_specifier_node() {
		journalDeclarationNodeRewrite(*this);
		return type_node_;
	}
	const TypeSpecifierNode& type_specifier_node() const { return type_node_; }
	void set_type_node(const TypeSpecifierNode& type_node) {
		journalDeclarationNodeRewrite(*this);
		type_node_ = type_node;
	}
	const Token& identifier_token() const { return identifier_; }
	void set_identifier_token(Token token) {
		journalDeclarationNodeRewrite(*this);
		identifier_ = std::move(token);
	}
	// Identity: published class OwnerId of the out-of-line declarator owner.
	// Empty when the owner is dependent or its declaration has not been
	// published yet.
	OwnerId qualified_declarator_owner_id() const { return qualified_declarator_owner_id_; }
	void set_qualified_declarator_owner_id(OwnerId owner_id) {
		journalDeclarationNodeRewrite(*this);
		qualified_declarator_owner_id_ = owner_id;
	}
	bool has_qualified_declarator_owner_id() const { return static_cast<bool>(qualified_declarator_owner_id_); }
	// Lookup key and diagnostic spelling only. This is interned spelling into
	// the type table, never declaration, entity, or type identity; the OwnerId
	// above is the identity.
	void set_qualified_declarator_owner(StringHandle owner) {
		journalDeclarationNodeRewrite(*this);
		qualified_declarator_owner_ = owner;
	}
	StringHandle qualified_declarator_owner() const { return qualified_declarator_owner_; }
	bool has_qualified_declarator_owner() const { return qualified_declarator_owner_.isValid(); }
	uint32_t line_number() const { return identifier_.line(); }
	bool is_array() const { return !array_dimensions_.empty() || is_unsized_array_; }
	// True when the declaration carries array extents outside a pointer
	// declarator: an array object or a reference-to-array. Use this where the
	// extents themselves matter (for example substituting a dependent bound),
	// regardless of whether the entity owns inline storage or stores an
	// address. A pointer-to-array declarator such as T (*p)[N] binds N inside
	// the pointer and returns false here.
	bool has_outer_array_extents() const {
		return is_array() && !type_node_.has_pointee_array_declarator();
	}
	// Historical name: true when the declaration carries array extents outside
	// a pointer declarator (array object or reference-to-array). Most code uses
	// this to mean "has array bounds", so it stays reference-inclusive.
	bool is_array_object() const {
		return has_outer_array_extents();
	}
	// True when the declared entity itself owns inline array storage. A
	// reference-to-array (T (&r)[N]) stores the referenced array's address
	// instead, so it returns false here. Use this where layout or frame storage
	// depends on the entity owning its elements.
	bool owns_inline_array_storage() const {
		return has_outer_array_extents() && !type_node_.is_reference();
	}
	// True when subscripting this entity indexes an array object's elements,
	// including extents retained on either the declaration or the type node.
	bool denotes_array_object() const {
		return owns_inline_array_storage() || type_node_.is_array_object();
	}
	// True when the declared entity is a reference to an array. The reference
	// stores the array's address, so subscripts index the referred-to array.
	bool denotes_reference_to_array() const {
		return (type_node_.is_reference() || type_node_.is_rvalue_reference()) &&
			(is_array() || type_node_.is_array() || type_node_.has_pointee_array_declarator());
	}
	// Returns the first (outermost) dimension for backwards compatibility
	const std::optional<ASTNode> array_size() const {
		if (array_dimensions_.empty())
			return std::nullopt;
		return array_dimensions_[0];
	}
	// Multidimensional array support
	std::span<const ASTNode> array_dimensions() const { return array_dimensions_; }
	size_t array_dimension_count() const { return array_dimensions_.size(); }
	void add_array_dimension(ASTNode dim) {
		journalDeclarationNodeRewrite(*this);
		array_dimensions_.push_back(dim);
	}
	void set_array_dimensions(std::vector<ASTNode> dims) {
		journalDeclarationNodeRewrite(*this);
		array_dimensions_ = std::move(dims);
	}

	// Unsized array support (e.g., int arr[] = {1, 2, 3})
	bool is_unsized_array() const { return is_unsized_array_; }
	void set_unsized_array(bool unsized) {
		journalDeclarationNodeRewrite(*this);
		is_unsized_array_ = unsized;
	}
	bool is_noreturn_attribute() const { return (attribute_flags_ & 1u) != 0; }
	void set_noreturn_attribute(bool is_noreturn) {
		journalDeclarationNodeRewrite(*this);
		attribute_flags_ = static_cast<uint8_t>((attribute_flags_ & ~1u) | static_cast<uint8_t>(is_noreturn));
	}

	// Alignment support
	size_t custom_alignment() const { return custom_alignment_; }
	void set_custom_alignment(size_t alignment) {
		journalDeclarationNodeRewrite(*this);
		custom_alignment_ = alignment;
	}

	// Parameter pack support (for variadic function templates)
	bool is_parameter_pack() const { return is_parameter_pack_; }
	void set_parameter_pack(bool is_pack) {
		journalDeclarationNodeRewrite(*this);
		is_parameter_pack_ = is_pack;
	}

	// Default value support (for function parameters with default arguments)
	bool has_default_value() const { return default_value_.has_value(); }
	const ASTNode& default_value() const { return default_value_.value(); }
	void set_default_value(ASTNode value) {
		journalDeclarationNodeRewrite(*this);
		default_value_ = value;
	}

	// Copies declaration metadata (excluding type node and identifier token).
	void copyMetadataFrom(const DeclarationNode& other) {
		journalDeclarationNodeRewrite(*this);
		custom_alignment_ = other.custom_alignment_;
		is_parameter_pack_ = other.is_parameter_pack_;
		is_unsized_array_ = other.is_unsized_array_;
		attribute_flags_ = other.attribute_flags_;
		array_dimensions_ = other.array_dimensions_;
		default_value_ = other.default_value_;
		qualified_declarator_owner_id_ = other.qualified_declarator_owner_id_;
		qualified_declarator_owner_ = other.qualified_declarator_owner_;
		lexical_scope_id_ = other.lexical_scope_id_;
	}

	// Pre-computed external symbol name support (e.g. GNU __asm__("symbol") labels)
	void set_mangled_name(std::string_view name) {
		journalDeclarationNodeRewrite(*this);
		mangled_name_ = StringTable::getOrInternStringHandle(name);
	}
	std::string_view mangled_name() const { return mangled_name_.view(); }
	StringHandle mangled_name_handle() const { return mangled_name_; }
	bool has_mangled_name() const { return mangled_name_.isValid(); }

	// Lexical scope at which this declaration was registered in SymbolTable.
	ScopeId lexical_scope_id() const { return lexical_scope_id_; }
	void set_lexical_scope_id(ScopeId scope_id) {
		journalDeclarationNodeRewrite(*this);
		lexical_scope_id_ = scope_id;
	}
	bool has_lexical_scope_id() const { return static_cast<bool>(lexical_scope_id_); }

private:
	TypeSpecifierNode type_node_;
	Token identifier_;
	std::vector<ASTNode> array_dimensions_;	// For array declarations like int arr[2][3][4]
	size_t custom_alignment_;			  // Custom alignment from alignas(n), 0 = use natural alignment
	bool is_parameter_pack_;			 // True for parameter packs like Args... args
	bool is_unsized_array_;				// True for unsized arrays like int arr[] = {1, 2, 3}
	uint8_t attribute_flags_ = 0; // Bit 0: noreturn on the declarator-id, never part of its function type.
	std::optional<ASTNode> default_value_;  // Default argument value for function parameters
	// Identity of the out-of-line declarator owner; empty for dependent owners.
	OwnerId qualified_declarator_owner_id_;
	// Lookup key and diagnostic spelling only; never identity.
	StringHandle qualified_declarator_owner_;
	StringHandle mangled_name_;
	ScopeId lexical_scope_id_;
};

enum class IdentifierBinding : uint8_t {
	Unresolved,		// Not yet resolved (default, templates, deferred)
	Local,			// Local variable or function parameter
	Global,			// Global variable (file scope / namespace scope)
	StaticLocal,		 // static local variable inside a function
	StaticMember,	  // static data member of a struct/class
	NonStaticMember,	 // non-static data member (implicit this->member)
	CapturedByValue,	 // Lambda [x] capture
	CapturedByRef,	   // Lambda [&x] capture
	CapturedThis,	  // Lambda [this] capture
	CapturedCopyThis, // Lambda [*this] capture
	EnumConstant,	  // Enumerator value
	Function,		  // Function name (not a variable; overload resolution deferred)
	TemplateParameter, // Non-type or type template parameter reference (new)
};

class IdentifierNode {
public:
	explicit IdentifierNode(Token identifier) : identifier_(identifier) {}

	std::string_view name() const { return identifier_.value(); }
	StringHandle nameHandle() const { return identifier_.handle(); }
	StringHandle getOrInternNameHandle() const {
		StringHandle handle = identifier_.handle();
		if (!handle.isValid()) {
			handle = StringTable::getOrInternStringHandle(identifier_.value());
		}
		return handle;
	}
	const Token& identifier_token() const { return identifier_; }
	std::optional<Token> try_get_parent_token() { return parent_token_; }

	IdentifierBinding binding() const { return binding_; }
	void set_binding(IdentifierBinding b) {
		journalLegacyAstOwnerRewrite(*this);
		binding_ = b;
	}
	StringHandle resolved_name() const { return resolved_name_; }
	void set_resolved_name(StringHandle h) {
		journalLegacyAstOwnerRewrite(*this);
		resolved_name_ = h;
	}
	bool is_resolved() const { return binding_ != IdentifierBinding::Unresolved; }

private:
	Token identifier_;
	std::optional<Token> parent_token_;
	IdentifierBinding binding_ = IdentifierBinding::Unresolved;
	StringHandle resolved_name_; // mangled/qualified name for static locals, static members, globals
};

// Compute the minimum number of required arguments for a parameter list.
// Parameters with default values at the end reduce the minimum.
// Used to detect copy/move constructors with trailing defaults
// (e.g. Foo(const Foo&, int = 0) has min-required == 1).
template <typename ParamContainer>
inline size_t computeMinRequiredArgs(const ParamContainer& params) {
	size_t min_required = params.size();
	for (size_t i = params.size(); i > 0; --i) {
		if (!params[i - 1].template is<DeclarationNode>() ||
			!params[i - 1].template as<DeclarationNode>().has_default_value()) {
			break;
		}
		--min_required;
	}
	return min_required;
}

// Qualified identifier node for namespace::identifier chains
class QualifiedIdentifierNode;
void journalQualifiedIdentifierRewrite(QualifiedIdentifierNode& node);

class QualifiedIdentifierNode {
public:
	explicit QualifiedIdentifierNode(NamespaceHandle namespace_handle, Token identifier)
		: namespace_handle_(namespace_handle), identifier_(identifier) {}

	NamespaceHandle namespace_handle() const { return namespace_handle_; }
	std::string_view name() const { return identifier_.value(); }
	StringHandle nameHandle() const { return identifier_.handle(); }
	const Token& identifier_token() const { return identifier_; }
	bool hasDependentQualifiedName() const {
		return dependent_qualified_name_index_ != TypeInfo::kNoDependentQualifiedName;
	}
	const TypeInfo::DependentQualifiedNameRecord* dependentQualifiedName() const {
		return getDependentQualifiedNameRecord(dependent_qualified_name_index_);
	}
	void setDependentQualifiedName(TypeInfo::DependentQualifiedNameRecord record) {
		journalQualifiedIdentifierRewrite(*this);
		dependent_qualified_name_index_ = storeDependentQualifiedNameRecord(std::move(record));
	}
	void set_template_arguments(std::vector<ASTNode>&& template_args) {
		journalQualifiedIdentifierRewrite(*this);
		template_arguments_ = std::move(template_args);
	}
	std::span<const ASTNode> template_arguments() const { return template_arguments_; }
	bool has_template_arguments() const { return !template_arguments_.empty(); }

	// Convert to QualifiedIdentifier (Phase 3 bridge)
	QualifiedIdentifier qualifiedIdentifier() const {
		return QualifiedIdentifier{namespace_handle_, identifier_.handle()};
	}

	// Get the full qualified name as a string (e.g., "std::print")
	// Note: This allocates a string, so use sparingly (mainly for debugging)
	std::string full_name() const {
		std::string result;
		std::string_view ns_name = gNamespaceRegistry.getQualifiedName(namespace_handle_);
		if (!ns_name.empty()) {
			result = std::string(ns_name) + "::";
		}
		result += std::string(identifier_.value());
		return result;
	}

private:
	NamespaceHandle namespace_handle_;  // Handle to namespace, e.g., handle for "std" in std::print
	Token identifier_;				   // The final identifier (e.g., "print", "func")
	uint32_t dependent_qualified_name_index_ = TypeInfo::kNoDependentQualifiedName;
	std::vector<ASTNode> template_arguments_;
};

using NumericLiteralValue = std::variant<unsigned long long, double>;

class NumericLiteralNode {
public:
	explicit NumericLiteralNode(Token identifier, NumericLiteralValue value, TypeCategory cat, TypeQualifier qualifier, unsigned char size) : value_(value), type_cat_(cat), size_(size), qualifier_(qualifier), identifier_(identifier) {}

	std::string_view token() const { return identifier_.value(); }
	const Token& source_token() const { return identifier_; }
	NumericLiteralValue value() const { return value_; }
	TypeCategory type() const { return type_cat_; }
	unsigned char sizeInBits() const { return size_; }
	TypeQualifier qualifier() const { return qualifier_; }

private:
	NumericLiteralValue value_;
	TypeCategory type_cat_;
	unsigned char size_; // Size in bits
	TypeQualifier qualifier_;
	Token identifier_;
};

class StringLiteralNode {
public:
	explicit StringLiteralNode(Token identifier) : identifier_(identifier) {}

	std::string_view value() const { return identifier_.value(); }
	const Token& source_token() const { return identifier_; }

private:
	Token identifier_;
};

class BoolLiteralNode {
public:
	explicit BoolLiteralNode(Token identifier, bool value) : identifier_(identifier), value_(value) {}

	bool value() const { return value_; }
	std::string_view token() const { return identifier_.value(); }
	const Token& source_token() const { return identifier_; }

private:
	Token identifier_;
	bool value_;
};

enum class BinaryOperatorSemanticResolutionState : uint8_t {
	Unresolved,
	NoMatch,
	Ambiguous,
	MemberMatch,
	FreeFunctionMatch,
};

class BinaryOperatorNode {
public:
	explicit BinaryOperatorNode(Token identifier, ASTNode lhs_node,
								ASTNode rhs_node)
		: identifier_(identifier), lhs_node_(lhs_node), rhs_node_(rhs_node),
		  operator_kind_(stringToOverloadableOperator(identifier.value())) {}

	std::string_view op() const { return identifier_.value(); }
	OverloadableOperator operator_kind() const { return operator_kind_; }
	const Token& get_token() const { return identifier_; }
	const ASTNode& get_lhs() const { return lhs_node_; }
	const ASTNode& get_rhs() const { return rhs_node_; }
	BinaryOperatorSemanticResolutionState semantic_operator_resolution_state() const { return semantic_operator_resolution_state_; }
	bool has_recorded_operator_overload_resolution() const { return semantic_operator_resolution_state_ != BinaryOperatorSemanticResolutionState::Unresolved; }
	bool has_resolved_member_operator_overload() const { return semantic_operator_resolution_state_ == BinaryOperatorSemanticResolutionState::MemberMatch; }
	bool has_resolved_free_function_operator_overload() const { return semantic_operator_resolution_state_ == BinaryOperatorSemanticResolutionState::FreeFunctionMatch; }
	bool has_resolved_operator_overload() const { return has_resolved_member_operator_overload() || has_resolved_free_function_operator_overload(); }
	bool has_ambiguous_operator_overload() const { return semantic_operator_resolution_state_ == BinaryOperatorSemanticResolutionState::Ambiguous; }
	bool has_no_match_operator_overload() const { return semantic_operator_resolution_state_ == BinaryOperatorSemanticResolutionState::NoMatch; }
	bool has_recorded_equality_rewrite_negate() const { return semantic_rewrite_neq_to_eq_; }
	const StructMemberFunction* resolved_member_operator_overload() const { return resolved_member_operator_overload_; }
	const FunctionDeclarationNode* resolved_free_function_operator_overload() const { return resolved_free_function_operator_overload_; }

	TypeId resolved_member_operator_owner() const { return resolved_member_operator_owner_; }
	BinaryOperatorCallTargetId resolved_operator_call_target() const { return resolved_operator_call_target_; }
	void set_resolved_operator_call_target(BinaryOperatorCallTargetId target) const {
		journalLegacyAstOwnerRewrite(const_cast<BinaryOperatorNode&>(*this));
		resolved_operator_call_target_ = target;
	}

	void set_resolved_member_operator_overload(const StructMemberFunction* overload, TypeId owner) {
		journalLegacyAstOwnerRewrite(*this);
		resolved_operator_call_target_ = {};
		resolved_member_operator_owner_ = owner;
		resolved_member_operator_overload_ = overload;
		resolved_free_function_operator_overload_ = nullptr;
		semantic_operator_resolution_state_ = overload != nullptr
												  ? BinaryOperatorSemanticResolutionState::MemberMatch
												  : BinaryOperatorSemanticResolutionState::NoMatch;
		semantic_rewrite_neq_to_eq_ = false;
	}

	void set_resolved_free_function_operator_overload(const FunctionDeclarationNode* overload) {
		journalLegacyAstOwnerRewrite(*this);
		resolved_operator_call_target_ = {};
		resolved_free_function_operator_overload_ = overload;
		resolved_member_operator_overload_ = nullptr;
		resolved_member_operator_owner_ = {};
		semantic_operator_resolution_state_ = overload != nullptr
												  ? BinaryOperatorSemanticResolutionState::FreeFunctionMatch
												  : BinaryOperatorSemanticResolutionState::NoMatch;
		semantic_rewrite_neq_to_eq_ = false;
	}

	void set_recorded_equality_rewrite_negate(bool value) {
		journalLegacyAstOwnerRewrite(*this);
		semantic_rewrite_neq_to_eq_ = value;
	}

	void set_no_match_operator_overload() {
		journalLegacyAstOwnerRewrite(*this);
		resolved_operator_call_target_ = {};
		resolved_member_operator_overload_ = nullptr;
		resolved_member_operator_owner_ = {};
		resolved_free_function_operator_overload_ = nullptr;
		semantic_operator_resolution_state_ = BinaryOperatorSemanticResolutionState::NoMatch;
		semantic_rewrite_neq_to_eq_ = false;
	}

	void set_ambiguous_operator_overload() {
		journalLegacyAstOwnerRewrite(*this);
		resolved_operator_call_target_ = {};
		resolved_member_operator_overload_ = nullptr;
		resolved_member_operator_owner_ = {};
		resolved_free_function_operator_overload_ = nullptr;
		semantic_operator_resolution_state_ = BinaryOperatorSemanticResolutionState::Ambiguous;
		semantic_rewrite_neq_to_eq_ = false;
	}

	void clear_semantic_operator_resolution() {
		journalLegacyAstOwnerRewrite(*this);
		resolved_operator_call_target_ = {};
		resolved_member_operator_overload_ = nullptr;
		resolved_member_operator_owner_ = {};
		resolved_free_function_operator_overload_ = nullptr;
		semantic_operator_resolution_state_ = BinaryOperatorSemanticResolutionState::Unresolved;
		semantic_rewrite_neq_to_eq_ = false;
	}

	void copy_semantic_operator_resolution_from(const BinaryOperatorNode& other) {
		journalLegacyAstOwnerRewrite(*this);
		resolved_operator_call_target_ = other.resolved_operator_call_target_;
		resolved_member_operator_overload_ = other.resolved_member_operator_overload_;
		resolved_member_operator_owner_ = other.resolved_member_operator_owner_;
		resolved_free_function_operator_overload_ = other.resolved_free_function_operator_overload_;
		semantic_operator_resolution_state_ = other.semantic_operator_resolution_state_;
		semantic_rewrite_neq_to_eq_ = other.semantic_rewrite_neq_to_eq_;
	}

private:
	class Token identifier_;
	ASTNode lhs_node_;
	ASTNode rhs_node_;
	OverloadableOperator operator_kind_ = OverloadableOperator::None;
	TypeId resolved_member_operator_owner_{};
	const StructMemberFunction* resolved_member_operator_overload_ = nullptr;
	const FunctionDeclarationNode* resolved_free_function_operator_overload_ = nullptr;
	mutable BinaryOperatorCallTargetId resolved_operator_call_target_{};
	BinaryOperatorSemanticResolutionState semantic_operator_resolution_state_ = BinaryOperatorSemanticResolutionState::Unresolved;
	bool semantic_rewrite_neq_to_eq_ = false;
};

class UnaryOperatorNode {
	enum class ArithmeticOperatorResolution : uint8_t { Unresolved, Builtin, Member, Free };

public:
	explicit UnaryOperatorNode(Token identifier, ASTNode operand_node, bool is_prefix = true, bool is_builtin_addressof = false)
		: identifier_(identifier), operand_node_(operand_node), is_prefix_(is_prefix), is_builtin_addressof_(is_builtin_addressof) {}

	std::string_view op() const { return identifier_.value(); }
	const Token& get_token() const { return identifier_; }
	const ASTNode& get_operand() const { return operand_node_; }
	bool is_prefix() const { return is_prefix_; }
	bool is_builtin_addressof() const { return is_builtin_addressof_; }
	bool has_arithmetic_operator_resolution() const { return arithmetic_operator_state_ != ArithmeticOperatorResolution::Unresolved; }
	bool arithmetic_operator_is_member() const { return arithmetic_operator_state_ == ArithmeticOperatorResolution::Member; }
	bool arithmetic_operator_is_validated() const { return arithmetic_operator_validated_; }
	void mark_arithmetic_operator_validated() const {
		journalLegacyAstOwnerRewrite(const_cast<UnaryOperatorNode&>(*this));
		arithmetic_operator_validated_ = true;
	}
	const FunctionDeclarationNode* resolved_arithmetic_operator() const { return resolved_arithmetic_operator_; }
	void set_resolved_arithmetic_operator(const FunctionDeclarationNode* function, bool is_member) const {
		journalLegacyAstOwnerRewrite(const_cast<UnaryOperatorNode&>(*this));
		resolved_arithmetic_operator_ = function;
		arithmetic_operator_validated_ = false;
		arithmetic_operator_state_ = function == nullptr ? ArithmeticOperatorResolution::Builtin :
			(is_member ? ArithmeticOperatorResolution::Member : ArithmeticOperatorResolution::Free);
	}
	const FunctionDeclarationNode* resolved_addressed_function() const {
		return resolved_addressed_function_;
	}
	void set_resolved_addressed_function(
		const FunctionDeclarationNode* function) {
		journalLegacyAstOwnerRewrite(*this);
		resolved_addressed_function_ = function;
	}

private:
	Token identifier_;
	ASTNode operand_node_;
	bool is_prefix_;
	bool is_builtin_addressof_; // True if created from __builtin_addressof intrinsic
	mutable ArithmeticOperatorResolution arithmetic_operator_state_ = ArithmeticOperatorResolution::Unresolved;
	// Access belongs to this source expression; later lowering queries have no lexical access context.
	mutable bool arithmetic_operator_validated_ = false;
	// Contextual overload resolution records the selected function specialization.
	const FunctionDeclarationNode* resolved_addressed_function_ = nullptr;
	mutable const FunctionDeclarationNode* resolved_arithmetic_operator_ = nullptr;
};

class TernaryOperatorNode {
public:
	explicit TernaryOperatorNode(ASTNode condition, ASTNode true_expr, ASTNode false_expr, Token question_token)
		: condition_(condition), true_expr_(true_expr), false_expr_(false_expr), question_token_(question_token) {}

	const ASTNode& condition() const { return condition_; }
	const ASTNode& true_expr() const { return true_expr_; }
	const ASTNode& false_expr() const { return false_expr_; }
	const Token& get_token() const { return question_token_; }

private:
	ASTNode condition_;
	ASTNode true_expr_;
	ASTNode false_expr_;
	Token question_token_;
};

// C++17 Fold Expressions
// Supports: (...op pack), (pack op...), (init op...op pack), (pack op...op init)
// Phase-boundary note: this is a parser/template-substitution helper node. It
// may legitimately live in parser-owned template state, but it is forbidden on
// the ordinary post-parse expression surface that sema/codegen consume.
class FoldExpressionNode {
public:
	enum class Direction { Left,
						   Right };
	enum class Type { Unary,
					  Binary };

	// Unary fold: (... op pack) or (pack op ...)
	explicit FoldExpressionNode(std::string_view pack_name, std::string_view op, Direction dir, Token token)
		: pack_name_(pack_name), pack_name_handle_(StringTable::getOrInternStringHandle(pack_name)),
		  op_(op), direction_(dir), type_(Type::Unary),
		  init_expr_(std::nullopt), pack_expr_(std::nullopt), token_(token) {}

	// Binary fold: (init op ... op pack) or (pack op ... op init)
	explicit FoldExpressionNode(std::string_view pack_name, std::string_view op,
								Direction dir, ASTNode init, Token token)
		: pack_name_(pack_name), pack_name_handle_(StringTable::getOrInternStringHandle(pack_name)),
		  op_(op), direction_(dir), type_(Type::Binary),
		  init_expr_(init), pack_expr_(std::nullopt), token_(token) {}

	// Unary fold with complex pack expression: (expr op ...) or (... op expr)
	// Used when the pack is a complex expression like a function call
	explicit FoldExpressionNode(ASTNode pack_expr, std::string_view op, Direction dir, Token token)
		: pack_name_(""), pack_name_handle_(StringHandle{}), op_(op), direction_(dir), type_(Type::Unary),
		  init_expr_(std::nullopt), pack_expr_(pack_expr), token_(token) {}

	// Binary fold with complex pack expression: (init op ... op expr) or (expr op ... op init)
	explicit FoldExpressionNode(ASTNode pack_expr, std::string_view op, Direction dir, ASTNode init, Token token)
		: pack_name_(""), pack_name_handle_(StringHandle{}), op_(op), direction_(dir), type_(Type::Binary),
		  init_expr_(init), pack_expr_(pack_expr), token_(token) {}

	std::string_view pack_name() const { return pack_name_; }
	StringHandle pack_name_handle() const { return pack_name_handle_; }
	std::string_view op() const { return op_; }
	Direction direction() const { return direction_; }
	Type type() const { return type_; }
	const std::optional<ASTNode>& init_expr() const { return init_expr_; }
	const std::optional<ASTNode>& pack_expr() const { return pack_expr_; }
	bool has_complex_pack_expr() const { return pack_expr_.has_value(); }
	const Token& get_token() const { return token_; }

private:
	std::string_view pack_name_;
	StringHandle pack_name_handle_;
	std::string_view op_;
	Direction direction_;
	Type type_;
	std::optional<ASTNode> init_expr_;
	std::optional<ASTNode> pack_expr_;  // Complex pack expression (if any)
	Token token_;
};

// Pack expansion expression: expr...
// Used in template argument contexts like (declval<Args>()...)
// Phase-boundary note: this is also a parser/template-only helper on the
// sema-owned post-parse surface. If it survives into ordinary expressions past
// parsing/template substitution, that is a boundary violation.
class PackExpansionExprNode {
public:
	explicit PackExpansionExprNode(ASTNode pattern, Token ellipsis_token)
		: pattern_(pattern), ellipsis_token_(ellipsis_token) {}

	ASTNode pattern() const { return pattern_; }
	const Token& get_token() const { return ellipsis_token_; }

private:
	ASTNode pattern_;		  // The expression being expanded
	Token ellipsis_token_;   // The ... token
};

class BlockNode {
public:
	explicit BlockNode() {}

	const auto& get_statements() const { return statements_; }
	void add_statement_node(ASTNode node) {
		journalLegacyAstOwnerRewrite(*this);
		statements_.push_back(node);
	}

	bool is_synthetic_decl_list() const { return is_synthetic_decl_list_; }
	void set_synthetic_decl_list(bool v) {
		journalLegacyAstOwnerRewrite(*this);
		is_synthetic_decl_list_ = v;
	}

private:
	ChunkedVector<ASTNode, 128, 256> statements_;
	bool is_synthetic_decl_list_ = false;
};

struct FunctionDeclarationJournalSnapshot;
void journalFunctionDeclarationRewrite(FunctionDeclarationNode& node);
void restoreFunctionDeclarationRewrite(FunctionDeclarationNode& node, const FunctionDeclarationJournalSnapshot& snapshot);

class FunctionDeclarationNode {
public:
	enum class MangledNameKind : uint8_t { Ordinary, CanonicalTemplateInstantiation };

	enum ControlFlowFlags : uint8_t {
		ControlFlowNone = 0,
		ControlFlowNoReturn = 1u << 0,
	};
	FunctionDeclarationNode() = delete;
	FunctionDeclarationNode(DeclarationNode& decl_node) : FunctionDeclarationNode(decl_node, Linkage::None) {}
	FunctionDeclarationNode(DeclarationNode& decl_node, std::string_view parent_struct_name) : FunctionDeclarationNode(decl_node, Linkage::None) {
		parent_struct_name_ = parent_struct_name;
		is_member_function_ = true;
	}
	FunctionDeclarationNode(DeclarationNode& decl_node, StringHandle parent_struct_name_handle)
		: FunctionDeclarationNode(decl_node, StringTable::getStringView(parent_struct_name_handle)) {}
	FunctionDeclarationNode(DeclarationNode& decl_node, Linkage linkage)
		: decl_node_(decl_node), parent_struct_name_(""), is_member_function_(false), is_implicit_(false), is_constexpr_(false),
		  is_constinit_(false), is_consteval_(false), linkage_(linkage) {}

	const DeclarationNode& decl_node() const {
		return decl_node_;
	}
	DeclarationNode& decl_node() {
		journalFunctionDeclarationRewrite(*this);
		return decl_node_;
	}

	// Namespace this function was declared in
	NamespaceHandle namespace_handle() const { return namespace_handle_; }
	void set_namespace_handle(NamespaceHandle ns) {
		journalFunctionDeclarationRewrite(*this);
		namespace_handle_ = ns;
	}
	EntityId entity_id() const { return entity_id_; }
	void set_entity_id(EntityId entity) {
		journalFunctionDeclarationRewrite(*this);
		entity_id_ = entity;
	}
	// Access checks on an uninstantiated pattern body are memoized on the
	// declaration record itself. Pattern bodies have no published TemplateDeclId
	// or EntityId, so a semantic table cannot key them by canonical identity;
	// the journaled bit is that identity and restores with scratch rollback.
	bool template_pattern_access_checked() const { return template_pattern_access_checked_; }
	void markTemplatePatternAccessChecked() const {
		journalFunctionDeclarationRewrite(const_cast<FunctionDeclarationNode&>(*this));
		template_pattern_access_checked_ = true;
	}
	std::span<const ASTNode> parameter_nodes() const {
		return parameter_nodes_;
	}
	std::span<ASTNode> parameter_nodes() {
		journalFunctionDeclarationRewrite(*this);
		return parameter_nodes_;
	}
	void add_parameter_node(ASTNode parameter_node) {
		journalFunctionDeclarationRewrite(*this);
		parameter_nodes_.push_back(parameter_node);
	}
	// Update parameter nodes from the definition (to use definition's parameter names)
	// C++ allows declaration and definition to have different parameter names
	void update_parameter_nodes_from_definition(std::span<const ASTNode> definition_params) {
		if (definition_params.size() != parameter_nodes_.size()) {
			return; // Signature mismatch - shouldn't happen after validation
		}
		journalFunctionDeclarationRewrite(*this);
		parameter_nodes_.assign(definition_params.begin(), definition_params.end());
	}
	const std::optional<ASTNode>& get_definition() const {
		return definition_block_;
	}
	bool set_definition(ASTNode block_node) {
		if (definition_block_.has_value())
			return false;
		// A decl that previously failed substitution must not be re-materialised.
		// `set_definition` is the Materialized transition; any attempt to set a
		// body after a recorded substitution failure is a bug in the caller.
		assert(body_state_tag_ != BodyStateTag::FailedSubstitution);
		assert(ownership_phase_ != AstOwnershipPhase::SemaNormalized);

		journalFunctionDeclarationRewrite(*this);
		definition_block_.emplace(block_node);
		body_state_tag_ = BodyStateTag::Materialized;
		if (!(is_template_pattern_ && ownership_phase_ == AstOwnershipPhase::ParserPattern)) {
			ownership_phase_ = AstOwnershipPhase::ConcreteMaterialized;
		}
		return true;
	}

	// Body-state query API (item #2: shape/body phase split).
	// The body of a function-template instantiation can be in one of three
	// states:
	//   NotMaterialized     — shape exists, body not yet produced. Default.
	//   Materialized        — body was parsed / substituted successfully.
	//   FailedSubstitution  — body substitution was attempted and failed.
	//                         A SFINAE probe caches the failure here so that a
	//                         later probe short-circuits without reparsing,
	//                         and so that a non-SFINAE (ODR) use can promote
	//                         the stored reason to a hard error.
	enum class BodyStateTag : uint8_t {
		NotMaterialized = 0,
		Materialized = 1,
		FailedSubstitution = 2,
	};

	BodyStateTag body_state_tag() const { return body_state_tag_; }

	// Category A / C: "is the parsed body ready?" — consumers (codegen, eval,
	// write-once guards). Equivalent mask to `get_definition().has_value()`.
	bool is_materialized() const { return body_state_tag_ == BodyStateTag::Materialized; }

	// Category D / SFINAE memo: was substitution attempted and rejected?
	bool failed_substitution() const { return body_state_tag_ == BodyStateTag::FailedSubstitution; }

	// Category B: "is this a still-bodyless candidate that instantiation
	// should try to materialise?" A FailedSubstitution decl must NOT be
	// re-probed (that's the whole point of caching the failure). Deleted
	// decls are intentionally NOT excluded here — Category B callers
	// replicate the = delete flag onto the cloned instantiation and
	// already treat bodyless-deleted decls as a no-op downstream.
	bool needs_body_materialization() const {
		return !is_materialized() && !failed_substitution();
	}

	// Category E: "is there any source we can recover a body from?" — either
	// we already parsed it, or we saved the token position to reparse it.
	// A FailedSubstitution decl has neither usable source.
	bool has_any_body_source() const {
		return is_materialized() || (has_template_body_ && !failed_substitution());
	}

	// Diagnostic payload for a cached substitution failure. Empty when the
	// decl is not in the FailedSubstitution state.
	StringHandle substitution_failure_reason() const { return substitution_failure_reason_; }

	// Record a substitution failure on a freshly-cloned instantiation node.
	// The decl must be in NotMaterialized state — we never retroactively
	// invalidate an already-materialised body, and we never overwrite an
	// earlier failure (first failure wins for diagnostic stability).
	void mark_failed_substitution(StringHandle reason) {
		assert(body_state_tag_ == BodyStateTag::NotMaterialized);
		assert(!definition_block_.has_value());
		journalFunctionDeclarationRewrite(*this);
		body_state_tag_ = BodyStateTag::FailedSubstitution;
		substitution_failure_reason_ = reason;
	}

	// Member function support
	bool is_member_function() const { return is_member_function_; }
	TypeIndex access_owner_type_index() const {
		return access_owner_type_index_;
	}
	void set_access_owner_type_index(TypeIndex type_index) const {
		journalFunctionDeclarationRewrite(const_cast<FunctionDeclarationNode&>(*this));
		access_owner_type_index_ = type_index;
	}
	std::string_view parent_struct_name() const { return parent_struct_name_; }
	void set_semantic_owner_name(StringHandle owner_name) {
		journalFunctionDeclarationRewrite(*this);
		semantic_owner_name_ = owner_name;
	}
	StringHandle semantic_owner_name() const { return semantic_owner_name_; }

	// Implicit function support (for compiler-generated functions like operator=)
	void set_is_implicit(bool implicit) {
		journalFunctionDeclarationRewrite(*this);
		is_implicit_ = implicit;
	}
	bool is_implicit() const { return is_implicit_; }
	void set_is_explicitly_defaulted(bool explicitly_defaulted) {
		journalFunctionDeclarationRewrite(*this);
		is_explicitly_defaulted_ = explicitly_defaulted;
	}
	bool is_explicitly_defaulted() const { return is_explicitly_defaulted_; }
	// [dcl.fct.def.default]/5: only a first-declaration `= default` avoids
	// making the function user-provided. The parser records that distinction so
	// type traits and ABI classifiers do not have to guess from is_implicit,
	// which is also set for synthesized and out-of-line-defaulted functions.
	void set_was_defaulted_on_first_declaration(bool was_defaulted) {
		journalFunctionDeclarationRewrite(*this);
		was_defaulted_on_first_declaration_ = was_defaulted;
	}
	bool was_defaulted_on_first_declaration() const { return was_defaulted_on_first_declaration_; }

	// Linkage support (C vs C++)
	void set_linkage(Linkage linkage) {
		journalFunctionDeclarationRewrite(*this);
		linkage_ = linkage;
	}
	Linkage linkage() const { return linkage_; }

	// Calling convention support (for Windows ABI and variadic validation)
	void set_calling_convention(CallingConvention cc) {
		journalFunctionDeclarationRewrite(*this);
		calling_convention_ = cc;
	}
	CallingConvention calling_convention() const { return calling_convention_; }

	// Template body position support (for delayed parsing of template bodies)
	// Uses SaveHandle as handle (opaque ID from Parser's save_token_position())
	void set_template_body_position(SaveHandle handle) {
		journalFunctionDeclarationRewrite(*this);
		has_template_body_ = true;
		template_body_position_handle_ = handle;
		if (!is_materialized() && ownership_phase_ != AstOwnershipPhase::SemaNormalized) {
			ownership_phase_ = AstOwnershipPhase::ParserDeferredBody;
		}
	}
	bool has_template_body_position() const { return has_template_body_; }
	SaveHandle template_body_position() const { return template_body_position_handle_; }

	// Template declaration position support (for re-parsing function declarations during instantiation)
	// Needed for SFINAE: re-parse return type with substituted template parameters
	void set_template_declaration_position(SaveHandle handle) {
		journalFunctionDeclarationRewrite(*this);
		has_template_declaration_ = true;
		template_declaration_position_handle_ = handle;
	}
	bool has_template_declaration_position() const { return has_template_declaration_; }
	SaveHandle template_declaration_position() const { return template_declaration_position_handle_; }

	// Needed for SFINAE: save position of trailing return type (the '->' token)
	// so we can re-parse the trailing return type with concrete template parameters
	void set_trailing_return_type_position(SaveHandle handle) {
		journalFunctionDeclarationRewrite(*this);
		trailing_return_type_position_handle_ = handle;
	}
	bool has_trailing_return_type_position() const { return trailing_return_type_position_handle_.has_value(); }
	SaveHandle trailing_return_type_position() const { return *trailing_return_type_position_handle_; }

	// Variadic function support (functions with ... ellipsis parameter)
	void set_is_variadic(bool variadic) {
		journalFunctionDeclarationRewrite(*this);
		is_variadic_ = variadic;
	}
	bool is_variadic() const { return is_variadic_; }

	// Constexpr/constinit/consteval support
	void set_is_constexpr(bool is_constexpr) {
		journalFunctionDeclarationRewrite(*this);
		is_constexpr_ = is_constexpr;
	}
	bool is_constexpr() const { return is_constexpr_; }

	void set_is_constinit(bool is_constinit) {
		journalFunctionDeclarationRewrite(*this);
		is_constinit_ = is_constinit;
	}
	bool is_constinit() const { return is_constinit_; }

	void set_is_consteval(bool is_consteval) {
		journalFunctionDeclarationRewrite(*this);
		is_consteval_ = is_consteval;
	}
	bool is_consteval() const { return is_consteval_; }

	// explicit specifier for conversion functions: an explicit conversion
	// function is not viable for an implicit conversion ([class.conv.fct]/2).
	void set_is_explicit(bool is_explicit) {
		journalFunctionDeclarationRewrite(*this);
		is_explicit_ = is_explicit;
	}
	bool is_explicit() const { return is_explicit_; }
	void set_explicit_condition(ExprId condition) {
		journalFunctionDeclarationRewrite(*this);
		explicit_condition_ = condition;
	}
	ExprId explicit_condition() const { return explicit_condition_; }

	// noexcept support
	void set_is_noreturn(bool is_noreturn) {
		journalFunctionDeclarationRewrite(*this);
		control_flow_flags_ = static_cast<uint8_t>((control_flow_flags_ & ~ControlFlowNoReturn) |
			(is_noreturn ? ControlFlowNoReturn : ControlFlowNone));
	}
	bool is_noreturn() const { return (control_flow_flags_ & ControlFlowNoReturn) != 0; }
	void set_noexcept(bool is_noexcept) {
		journalFunctionDeclarationRewrite(*this);
		is_noexcept_ = is_noexcept;
	}
	bool is_noexcept() const { return is_noexcept_; }
	void set_noexcept_expression(ExpressionHandle expr) {
		journalFunctionDeclarationRewrite(*this);
		noexcept_expression_ = expr;
	}
	void clear_noexcept_expression() {
		journalFunctionDeclarationRewrite(*this);
		noexcept_expression_.reset();
	}
	const std::optional<ExpressionHandle>& noexcept_expression() const { return noexcept_expression_; }
	bool has_noexcept_expression() const { return noexcept_expression_.has_value(); }

	// Static member function support
	void set_is_static(bool is_static) {
		journalFunctionDeclarationRewrite(*this);
		is_static_ = is_static;
	}
	bool is_static() const { return is_static_; }

	// C++ inline function: the `inline` specifier, an in-class definition
	// (including first-declaration `= default`), or a friend defined in a class.
	// Distinct from inline_always, which is an IR/codegen-only forced inlining marker.
	void set_is_inline(bool is_inline) {
		journalFunctionDeclarationRewrite(*this);
		is_inline_ = is_inline;
	}
	bool is_inline() const { return is_inline_; }

	// Hidden friend defined in a class (ADL-only). Distinct from member functions.
	void set_is_hidden_friend(bool is_hidden_friend) {
		journalFunctionDeclarationRewrite(*this);
		is_hidden_friend_ = is_hidden_friend;
	}
	bool is_hidden_friend() const { return is_hidden_friend_; }

	// Cv and ref qualifiers on member functions.
	void set_is_const_member_function(bool v) {
		journalFunctionDeclarationRewrite(*this);
		is_const_member_function_ = v;
	}
	bool is_const_member_function() const { return is_const_member_function_; }
	void set_is_volatile_member_function(bool v) {
		journalFunctionDeclarationRewrite(*this);
		is_volatile_member_function_ = v;
	}
	bool is_volatile_member_function() const { return is_volatile_member_function_; }
	void set_function_reference_qualifier(ReferenceQualifier qualifier) {
		journalFunctionDeclarationRewrite(*this);
		function_reference_qualifier_ = qualifier;
	}
	ReferenceQualifier function_reference_qualifier() const {
		return function_reference_qualifier_;
	}

	// Deleted function support (= delete)
	void set_is_deleted(bool deleted) {
		journalFunctionDeclarationRewrite(*this);
		is_deleted_ = deleted;
	}
	bool is_deleted() const { return is_deleted_; }

	void set_is_template_pattern(bool is_template_pattern) {
		journalFunctionDeclarationRewrite(*this);
		is_template_pattern_ = is_template_pattern;
		if (is_template_pattern && ownership_phase_ != AstOwnershipPhase::SemaNormalized) {
			ownership_phase_ = AstOwnershipPhase::ParserPattern;
		}
	}
	bool is_template_pattern() const { return is_template_pattern_; }

	AstOwnershipPhase ownership_phase() const { return ownership_phase_; }
	void markSemaNormalized() const {
		assert(ownership_phase_ == AstOwnershipPhase::ConcreteMaterialized ||
			ownership_phase_ == AstOwnershipPhase::SemaNormalized);
		journalFunctionDeclarationRewrite(const_cast<FunctionDeclarationNode&>(*this));
		ownership_phase_ = AstOwnershipPhase::SemaNormalized;
	}

	// Inline always support (for template instantiations that are pure expressions)
	// When true, this function should always be inlined and never generate a call
	void set_inline_always(bool inline_always) {
		journalFunctionDeclarationRewrite(*this);
		inline_always_ = inline_always;
	}
	bool is_inline_always() const { return inline_always_; }
	void set_deduced_placeholder_return_type(TypeCategory placeholder_type) {
		journalFunctionDeclarationRewrite(*this);
		deduced_placeholder_return_type_ = placeholder_type;
	}
	TypeCategory deduced_placeholder_return_type() const {
		return deduced_placeholder_return_type_;
	}

	// Pre-computed mangled name for consistent access across all compiler stages
	// Generated once during parsing, reused by CodeGen and ObjFileWriter
	void set_mangled_name(std::string_view name) {
		set_mangled_name(name, MangledNameKind::Ordinary);
	}
	void set_mangled_name(std::string_view name, MangledNameKind kind) {
		journalFunctionDeclarationRewrite(*this);
		mangled_name_ = name;
		mangled_name_kind_ = kind;
	}
	std::string_view mangled_name() const { return mangled_name_; }
	bool has_mangled_name() const { return !mangled_name_.empty(); }
	bool has_canonical_template_instantiation_name() const { return mangled_name_kind_ == MangledNameKind::CanonicalTemplateInstantiation; }

	// Non-type template argument support for template specializations
	// Used to generate correct mangled names for get<0>, get<1>, etc.
	void set_non_type_template_args(std::vector<int64_t> args) {
		journalFunctionDeclarationRewrite(*this);
		non_type_template_args_ = std::move(args);
	}
	std::span<const int64_t> non_type_template_args() const { return non_type_template_args_; }
	bool has_non_type_template_args() const { return !non_type_template_args_.empty(); }

	template <typename NameContainer, typename ArgContainer>
	void set_outer_template_bindings(const NameContainer& template_param_names, const ArgContainer& template_args) {
		journalFunctionDeclarationRewrite(*this);
		journalOuterTemplateBindingRewrite(this, outer_template_param_names_, outer_template_args_);
		outer_template_param_names_.clear();
		outer_template_args_.clear();
		outer_template_param_names_.reserve(template_param_names.size());
		outer_template_args_.reserve(template_args.size());

		for (StringHandle param_name : template_param_names) {
			outer_template_param_names_.push_back(param_name);
		}

		for (const auto& arg : template_args) {
			using ArgT = std::remove_cvref_t<decltype(arg)>;
			if constexpr (std::is_same_v<ArgT, TypeInfo::TemplateArgInfo>) {
				outer_template_args_.push_back(arg);
			} else {
				outer_template_args_.push_back(toTemplateArgInfo(arg));
			}
		}
	}

	bool has_outer_template_bindings() const { return !outer_template_args_.empty(); }
	const TemplateParamNameVector& outer_template_param_names() const { return outer_template_param_names_; }
	const TemplateArgInfoVector& outer_template_args() const { return outer_template_args_; }
	void set_lazy_member_registry_key(StringHandle key) {
		journalFunctionDeclarationRewrite(*this);
		lazy_member_registry_key_ = key;
	}
	StringHandle lazy_member_registry_key() const { return lazy_member_registry_key_; }
	bool has_lazy_member_registry_key() const { return lazy_member_registry_key_.isValid(); }

	// Definition-time lookup context for out-of-line nested member function templates.
	// Captured at parse time so that two-phase lookup during instantiation uses the
	// definition namespace rather than the point-of-instantiation namespace.
	void set_definition_lookup_context(const TemplateDefinitionLookupContext& ctx) {
		journalFunctionDeclarationRewrite(*this);
		definition_lookup_context_ = ctx;
	}
	const TemplateDefinitionLookupContext& definition_lookup_context() const {
		return definition_lookup_context_;
	}
	bool has_definition_lookup_context() const { return definition_lookup_context_.is_valid(); }

private:
	friend class FrontendContext;
	FunctionDeclarationJournalSnapshot makeJournalSnapshot() const;
	void restoreJournalSnapshot(const FunctionDeclarationJournalSnapshot& snapshot);
	friend void journalFunctionDeclarationRewrite(FunctionDeclarationNode& node);
	friend void restoreFunctionDeclarationRewrite(FunctionDeclarationNode& node, const FunctionDeclarationJournalSnapshot& snapshot);

	DeclarationNode& decl_node_;
	std::vector<ASTNode> parameter_nodes_;
	std::optional<ASTNode> definition_block_;  // Store ASTNode to keep BlockNode alive
	std::string_view parent_struct_name_;  // Points directly into source text from lexer token or ChunkedStringAllocator
	StringHandle semantic_owner_name_;  // Declaring class scope, independent of an implicit object parameter
	mutable TypeIndex access_owner_type_index_{}; // Exact class type for access checks; populated by member-body parsing or instantiation
	NamespaceHandle namespace_handle_;  // Namespace this function was declared in (default: INVALID = not yet set)
	bool is_member_function_;
	bool is_implicit_;  // True if this is an implicitly generated function (e.g., operator=)
	bool is_explicitly_defaulted_ = false;  // True for user-declared functions spelled '= default'
	bool was_defaulted_on_first_declaration_ = false;  // True only for first-declaration '= default'
	bool has_template_body_ = false;
	bool has_template_declaration_ = false;	// True if template declaration position is saved (for SFINAE re-parsing)

	bool is_variadic_ = false;  // True if this function has ... ellipsis parameter
	MangledNameKind mangled_name_kind_ = MangledNameKind::Ordinary;
	EntityId entity_id_{}; // Published free-function identity; empty for unmigrated declaration families.
	SaveHandle template_body_position_handle_ = SIZE_MAX;  // Handle to saved position for template body (from Parser::save_token_position())
	SaveHandle template_declaration_position_handle_ = SIZE_MAX;  // Handle to saved position for template declaration (for SFINAE)
	std::optional<SaveHandle> trailing_return_type_position_handle_;	 // Handle to saved position for trailing return type '->'
	bool is_constexpr_;
	bool is_constinit_;
	bool is_consteval_;
	bool is_noexcept_ = false;  // True if function is declared noexcept
	uint8_t control_flow_flags_ = decl_node_.is_noreturn_attribute() ? ControlFlowNoReturn : ControlFlowNone;
	bool is_explicit_ = false;  // True for an explicit conversion function
	ExprId explicit_condition_{};  // Dependent explicit(condition) operand, owned by FrontendContext::dependentExpressions
	bool is_deleted_ = false;  // True if function is declared = delete
	bool is_template_pattern_ = false;  // True for uninstantiated template pattern function nodes
	mutable bool template_pattern_access_checked_ = false;
	bool is_static_ = false;	 // True if function is a static member function (no 'this' pointer)
	bool is_inline_ = false;	 // True if the function has C++ inline semantics (specifier or in-class definition)
	bool is_hidden_friend_ = false;	 // True if this is a hidden friend defined in a class
	bool is_const_member_function_ = false;	// True if this function is a const member function (K qualifier)
	bool is_volatile_member_function_ = false;  // True if this function is a volatile member function (V qualifier)
	ReferenceQualifier function_reference_qualifier_ = ReferenceQualifier::None;
	bool inline_always_ = false;	 // True if function should always be inlined (e.g., template pure expressions)
	TypeCategory deduced_placeholder_return_type_ = TypeCategory::Invalid;
	std::optional<ExpressionHandle> noexcept_expression_; // Optional noexcept(expr) expression
	std::string_view mangled_name_;	// Pre-computed mangled name (points to ChunkedStringAllocator storage)
	std::vector<int64_t> non_type_template_args_;  // Non-type template arguments (e.g., 0 for get<0>)
	TemplateParamNameVector outer_template_param_names_;
	TemplateArgInfoVector outer_template_args_;
	BodyStateTag body_state_tag_ = BodyStateTag::NotMaterialized;
	mutable AstOwnershipPhase ownership_phase_ = AstOwnershipPhase::ConcreteMaterialized;
	Linkage linkage_;  // Linkage specification (C, C++, or None)
	CallingConvention calling_convention_ = CallingConvention::Default;	// Calling convention (__cdecl, __stdcall, etc.)
	StringHandle substitution_failure_reason_;  // Populated iff body_state_tag_ == FailedSubstitution
	StringHandle lazy_member_registry_key_;
	TemplateDefinitionLookupContext definition_lookup_context_;  // Captured at parse time for nested member function templates
};

struct FunctionDeclarationJournalSnapshot {
	DeclarationNode declaration;
	std::vector<ASTNode> parameter_nodes;
	std::optional<ASTNode> definition_block;
	std::string_view parent_struct_name;
	StringHandle semantic_owner_name;
	TypeIndex access_owner_type_index;
	NamespaceHandle namespace_handle;
	EntityId entity_id;
	SaveHandle template_body_position_handle = SIZE_MAX;
	SaveHandle template_declaration_position_handle = SIZE_MAX;
	std::optional<SaveHandle> trailing_return_type_position_handle;
	std::optional<ExpressionHandle> noexcept_expression;
	std::string_view mangled_name;
	std::vector<int64_t> non_type_template_args;
	TemplateParamNameVector outer_template_param_names;
	TemplateArgInfoVector outer_template_args;
	TemplateDefinitionLookupContext definition_lookup_context;
	uint8_t control_flow_flags = 0;
	TypeCategory deduced_placeholder_return_type = TypeCategory::Invalid;
	ReferenceQualifier function_reference_qualifier = ReferenceQualifier::None;
	Linkage linkage = Linkage::None;
	CallingConvention calling_convention = CallingConvention::Default;
	FunctionDeclarationNode::BodyStateTag body_state_tag = FunctionDeclarationNode::BodyStateTag::NotMaterialized;
	AstOwnershipPhase ownership_phase = AstOwnershipPhase::ConcreteMaterialized;
	FunctionDeclarationNode::MangledNameKind mangled_name_kind = FunctionDeclarationNode::MangledNameKind::Ordinary;
	StringHandle substitution_failure_reason;
	StringHandle lazy_member_registry_key;
	bool is_member_function = false;
	bool is_implicit = false;
	bool is_explicitly_defaulted = false;
	bool was_defaulted_on_first_declaration = false;
	bool has_template_body = false;
	bool has_template_declaration = false;
	bool is_variadic = false;
	bool is_constexpr = false;
	bool is_constinit = false;
	bool is_consteval = false;
	bool is_noexcept = false;
	bool is_explicit = false;
	ExprId explicit_condition = {};
	bool is_deleted = false;
	bool is_template_pattern = false;
	bool template_pattern_access_checked = false;
	bool is_static = false;
	bool is_inline = false;
	bool is_hidden_friend = false;
	bool is_const_member_function = false;
	bool is_volatile_member_function = false;
	bool inline_always = false;
};

inline FunctionDeclarationJournalSnapshot FunctionDeclarationNode::makeJournalSnapshot() const {
	FunctionDeclarationJournalSnapshot snapshot;
	snapshot.declaration = decl_node_;
	snapshot.parameter_nodes = parameter_nodes_;
	snapshot.definition_block = definition_block_;
	snapshot.parent_struct_name = parent_struct_name_;
	snapshot.semantic_owner_name = semantic_owner_name_;
	snapshot.access_owner_type_index = access_owner_type_index_;
	snapshot.namespace_handle = namespace_handle_;
	snapshot.entity_id = entity_id_;
	snapshot.template_body_position_handle = template_body_position_handle_;
	snapshot.template_declaration_position_handle = template_declaration_position_handle_;
	snapshot.trailing_return_type_position_handle = trailing_return_type_position_handle_;
	snapshot.noexcept_expression = noexcept_expression_;
	snapshot.mangled_name = mangled_name_;
	snapshot.mangled_name_kind = mangled_name_kind_;
	snapshot.non_type_template_args = non_type_template_args_;
	snapshot.outer_template_param_names = outer_template_param_names_;
	snapshot.outer_template_args = outer_template_args_;
	snapshot.definition_lookup_context = definition_lookup_context_;
	snapshot.control_flow_flags = control_flow_flags_;
	snapshot.deduced_placeholder_return_type = deduced_placeholder_return_type_;
	snapshot.function_reference_qualifier = function_reference_qualifier_;
	snapshot.linkage = linkage_;
	snapshot.calling_convention = calling_convention_;
	snapshot.body_state_tag = body_state_tag_;
	snapshot.ownership_phase = ownership_phase_;
	snapshot.substitution_failure_reason = substitution_failure_reason_;
	snapshot.lazy_member_registry_key = lazy_member_registry_key_;
	snapshot.is_member_function = is_member_function_;
	snapshot.is_implicit = is_implicit_;
	snapshot.is_explicitly_defaulted = is_explicitly_defaulted_;
	snapshot.was_defaulted_on_first_declaration = was_defaulted_on_first_declaration_;
	snapshot.has_template_body = has_template_body_;
	snapshot.has_template_declaration = has_template_declaration_;
	snapshot.is_variadic = is_variadic_;
	snapshot.is_constexpr = is_constexpr_;
	snapshot.is_constinit = is_constinit_;
	snapshot.is_consteval = is_consteval_;
	snapshot.is_noexcept = is_noexcept_;
	snapshot.is_explicit = is_explicit_;
	snapshot.explicit_condition = explicit_condition_;
	snapshot.is_deleted = is_deleted_;
	snapshot.is_template_pattern = is_template_pattern_;
	snapshot.template_pattern_access_checked = template_pattern_access_checked_;
	snapshot.is_static = is_static_;
	snapshot.is_inline = is_inline_;
	snapshot.is_hidden_friend = is_hidden_friend_;
	snapshot.is_const_member_function = is_const_member_function_;
	snapshot.is_volatile_member_function = is_volatile_member_function_;
	snapshot.inline_always = inline_always_;
	return snapshot;
}

inline void FunctionDeclarationNode::restoreJournalSnapshot(const FunctionDeclarationJournalSnapshot& snapshot) {
	decl_node_ = snapshot.declaration;
	parameter_nodes_ = snapshot.parameter_nodes;
	definition_block_ = snapshot.definition_block;
	parent_struct_name_ = snapshot.parent_struct_name;
	semantic_owner_name_ = snapshot.semantic_owner_name;
	access_owner_type_index_ = snapshot.access_owner_type_index;
	namespace_handle_ = snapshot.namespace_handle;
	entity_id_ = snapshot.entity_id;
	template_body_position_handle_ = snapshot.template_body_position_handle;
	template_declaration_position_handle_ = snapshot.template_declaration_position_handle;
	trailing_return_type_position_handle_ = snapshot.trailing_return_type_position_handle;
	noexcept_expression_ = snapshot.noexcept_expression;
	mangled_name_ = snapshot.mangled_name;
	mangled_name_kind_ = snapshot.mangled_name_kind;
	non_type_template_args_ = snapshot.non_type_template_args;
	outer_template_param_names_ = snapshot.outer_template_param_names;
	outer_template_args_ = snapshot.outer_template_args;
	definition_lookup_context_ = snapshot.definition_lookup_context;
	control_flow_flags_ = snapshot.control_flow_flags;
	deduced_placeholder_return_type_ = snapshot.deduced_placeholder_return_type;
	function_reference_qualifier_ = snapshot.function_reference_qualifier;
	linkage_ = snapshot.linkage;
	calling_convention_ = snapshot.calling_convention;
	body_state_tag_ = snapshot.body_state_tag;
	ownership_phase_ = snapshot.ownership_phase;
	substitution_failure_reason_ = snapshot.substitution_failure_reason;
	lazy_member_registry_key_ = snapshot.lazy_member_registry_key;
	is_member_function_ = snapshot.is_member_function;
	is_implicit_ = snapshot.is_implicit;
	is_explicitly_defaulted_ = snapshot.is_explicitly_defaulted;
	was_defaulted_on_first_declaration_ = snapshot.was_defaulted_on_first_declaration;
	has_template_body_ = snapshot.has_template_body;
	has_template_declaration_ = snapshot.has_template_declaration;
	is_variadic_ = snapshot.is_variadic;
	is_constexpr_ = snapshot.is_constexpr;
	is_constinit_ = snapshot.is_constinit;
	is_consteval_ = snapshot.is_consteval;
	is_noexcept_ = snapshot.is_noexcept;
	is_explicit_ = snapshot.is_explicit;
	explicit_condition_ = snapshot.explicit_condition;
	is_deleted_ = snapshot.is_deleted;
	is_template_pattern_ = snapshot.is_template_pattern;
	template_pattern_access_checked_ = snapshot.template_pattern_access_checked;
	is_static_ = snapshot.is_static;
	is_inline_ = snapshot.is_inline;
	is_hidden_friend_ = snapshot.is_hidden_friend;
	is_const_member_function_ = snapshot.is_const_member_function;
	is_volatile_member_function_ = snapshot.is_volatile_member_function;
	inline_always_ = snapshot.inline_always;
}

inline void restoreFunctionDeclarationRewrite(FunctionDeclarationNode& node, const FunctionDeclarationJournalSnapshot& snapshot) {
	node.restoreJournalSnapshot(snapshot);
}


// ============================================================================
// Unified call-expression node (consolidation plan step 1)
// ============================================================================

// Shared payload for call-lookup records captured during parsing.
struct CallLookupRecordShared {
	TemplateDefinitionLookupContext definition_context;
	StringHandle callee_name{};
};

// Per-call semantic record for non-dependent function calls whose lookup was
// completed in the template definition context.  The callee pointer follows the
// same stable FunctionDeclarationNode identity already stored by
// CalleeDescriptor; the definition context documents the lookup boundary used
// to exclude later point-of-instantiation declarations.  For qualified calls,
// the CallExprNode qualified_name records the qualifier and ADL is disabled.
struct FunctionCallDefinitionLookupRecord : CallLookupRecordShared {
	const FunctionDeclarationNode* resolved_function = nullptr;
	StringHandle resolved_mangled_name{};
	const void* definition_bound_template_declaration = nullptr;
	bool ordinary_lookup_included = true;
	bool argument_dependent_lookup_included = true;
};

// Per-call semantic record for unresolved dependent unqualified calls whose
// ordinary lookup must remain definition-bound while ADL completes at the point
// of instantiation.
struct DependentUnqualifiedCallLookupRecord : CallLookupRecordShared {
	bool argument_dependent_lookup_included = true;
	const FunctionDeclarationNode* definition_bound_function = nullptr;
	StringHandle definition_bound_mangled_name{};
	const FunctionDeclarationNode* point_of_instantiation_function = nullptr;
	StringHandle point_of_instantiation_mangled_name{};
};

// Describes what kind of call site this is.
enum class CalleeKind : uint8_t {
	FreeFunction,           // Direct call to a free/namespace-scoped function
	MemberFunction,         // Call on a receiver object (non-static member)
	StaticMemberFunction,   // Qualified call to a static member function
	IndirectCall,           // Call through a function pointer or reference
};

// Identifies the callee target of a unified call expression.
// Holds a reference to the declaration being called, and optionally
// the full FunctionDeclarationNode when available.
class CalleeDescriptor {
public:
	// Factory: free-function call with only a DeclarationNode
	static CalleeDescriptor freeFunction(const DeclarationNode& decl) {
		return CalleeDescriptor(&decl, nullptr, CalleeKind::FreeFunction);
	}

	// Factory: free-function call with a resolved FunctionDeclarationNode
	static CalleeDescriptor freeFunctionResolved(const FunctionDeclarationNode& func_decl) {
		return CalleeDescriptor(&func_decl.decl_node(), &func_decl, CalleeKind::FreeFunction);
	}

	// Factory: non-static member function call
	static CalleeDescriptor memberFunction(const FunctionDeclarationNode& func_decl) {
		return CalleeDescriptor(&func_decl.decl_node(), &func_decl, CalleeKind::MemberFunction);
	}

	// Factory: static member function call
	static CalleeDescriptor staticMemberFunction(const FunctionDeclarationNode& func_decl) {
		return CalleeDescriptor(&func_decl.decl_node(), &func_decl, CalleeKind::StaticMemberFunction);
	}

	// Factory: indirect call (function pointer / reference)
	static CalleeDescriptor indirectCall(const DeclarationNode& decl) {
		return CalleeDescriptor(&decl, nullptr, CalleeKind::IndirectCall);
	}

	CalleeKind kind() const { return kind_; }

	// The underlying DeclarationNode — always available.
	const DeclarationNode& declaration() const { return *decl_; }

	// The full FunctionDeclarationNode — only available when the callee
	// was resolved to a concrete function (member or free).
	const FunctionDeclarationNode* function_declaration_or_null() const { return func_decl_; }
	bool has_function_declaration() const { return func_decl_ != nullptr; }

	bool is_member() const { return kind_ == CalleeKind::MemberFunction; }
	bool is_static_member() const { return kind_ == CalleeKind::StaticMemberFunction; }
	bool is_indirect() const { return kind_ == CalleeKind::IndirectCall; }

private:
	CalleeDescriptor(const DeclarationNode* decl, const FunctionDeclarationNode* func_decl, CalleeKind kind)
		: decl_(decl), func_decl_(func_decl), kind_(kind) {}

	const DeclarationNode* decl_;
	const FunctionDeclarationNode* func_decl_;
	CalleeKind kind_;
};

// Unified call-expression node.
// Covers free-function calls, member-function calls, static-member calls,
// and indirect (function-pointer) calls.
class CallExprNode {
public:
	// For calls without a receiver (free functions, static members, indirect)
	explicit CallExprNode(CalleeDescriptor callee, ChunkedVector<ASTNode>&& arguments, Token called_from_token)
		: callee_(callee), receiver_(), arguments_(std::move(arguments)), called_from_(called_from_token) {}

	// For calls with a receiver (member function calls)
	explicit CallExprNode(CalleeDescriptor callee, ASTNode receiver, ChunkedVector<ASTNode>&& arguments, Token called_from_token)
		: callee_(callee), receiver_(receiver), arguments_(std::move(arguments)), called_from_(called_from_token) {}

	// --- Callee ---
	const CalleeDescriptor& callee() const { return callee_; }
	CalleeKind call_kind() const { return callee_.kind(); }

	// --- Receiver ---
	bool has_receiver() const { return receiver_.has_value(); }
	const ASTNode& receiver() const { return receiver_; }

	// --- Arguments ---
	const ChunkedVector<ASTNode>& arguments() const { return arguments_; }
	void add_argument(ASTNode argument) {
		journalLegacyAstOwnerRewrite(*this);
		arguments_.push_back(argument);
	}

	// --- Source token ---
	Token called_from() const { return called_from_; }

	// --- Pre-computed mangled name ---
	void set_mangled_name(std::string_view name) {
		journalLegacyAstOwnerRewrite(*this);
		mangled_name_ = StringTable::getOrInternStringHandle(name);
	}
	std::string_view mangled_name() const { return mangled_name_.view(); }
	StringHandle mangled_name_handle() const { return mangled_name_; }
	bool has_mangled_name() const { return mangled_name_.isValid(); }

	// --- Qualified source name ---
	void set_qualified_name(std::string_view name) {
		journalLegacyAstOwnerRewrite(*this);
		qualified_name_ = StringTable::getOrInternStringHandle(name);
	}
	std::string_view qualified_name() const { return qualified_name_.view(); }
	StringHandle qualified_name_handle() const { return qualified_name_; }
	bool has_qualified_name() const { return qualified_name_.isValid(); }

	// --- Explicit template arguments ---
	void set_template_arguments(std::vector<ASTNode>&& template_args) {
		journalLegacyAstOwnerRewrite(*this);
		template_arguments_ = std::move(template_args);
	}
	std::span<const ASTNode> template_arguments() const { return template_arguments_; }
	bool has_template_arguments() const { return !template_arguments_.empty(); }

	void set_parser_return_type_hint(const TypeSpecifierNode& type_hint) {
		journalLegacyAstOwnerRewrite(*this);
		parser_return_type_hint_ = type_hint;
	}
	const std::optional<TypeSpecifierNode>& parser_return_type_hint() const {
		return parser_return_type_hint_;
	}
	bool has_parser_return_type_hint() const {
		return parser_return_type_hint_.has_value();
	}
	void set_deferred_overload_resolution() {
		journalLegacyAstOwnerRewrite(*this);
		call_flags_ |= kDeferredOverloadResolution;
	}
	bool defers_overload_resolution() const {
		return (call_flags_ & kDeferredOverloadResolution) != 0;
	}

	// --- Definition-context lookup record ---
	void set_definition_lookup_record(const FunctionCallDefinitionLookupRecord& record) {
		journalLegacyAstOwnerRewrite(*this);
		definition_lookup_record_ = record;
	}
	const std::optional<FunctionCallDefinitionLookupRecord>& definition_lookup_record() const {
		return definition_lookup_record_;
	}
	bool has_definition_lookup_record() const { return definition_lookup_record_.has_value(); }

	void set_dependent_unqualified_lookup_record(
		const DependentUnqualifiedCallLookupRecord& record) {
		journalLegacyAstOwnerRewrite(*this);
		dependent_unqualified_lookup_record_ = record;
	}
	const std::optional<DependentUnqualifiedCallLookupRecord>& dependent_unqualified_lookup_record() const {
		return dependent_unqualified_lookup_record_;
	}
	bool has_dependent_unqualified_lookup_record() const {
		return dependent_unqualified_lookup_record_.has_value();
	}
	void set_dependent_qualified_lookup_record(
		const TypeInfo::DependentQualifiedNameRecord& record) {
		journalLegacyAstOwnerRewrite(*this);
		dependent_qualified_lookup_record_index_ =
			storeDependentQualifiedNameRecord(record);
	}
	const TypeInfo::DependentQualifiedNameRecord* dependent_qualified_lookup_record() const {
		return getDependentQualifiedNameRecord(dependent_qualified_lookup_record_index_);
	}
	bool has_dependent_qualified_lookup_record() const {
		return dependent_qualified_lookup_record_index_ != TypeInfo::kNoDependentQualifiedName;
	}

private:
	static constexpr uint8_t kDeferredOverloadResolution = 1u << 0;
	CalleeDescriptor callee_;
	ASTNode receiver_;                   // Object for member-style calls (empty when absent)
	ChunkedVector<ASTNode> arguments_;
	Token called_from_;
	StringHandle mangled_name_;          // Pre-computed mangled name
	StringHandle qualified_name_;        // Source-level qualified name (e.g., "ns::func")
	std::vector<ASTNode> template_arguments_;  // Explicit template arguments
	std::optional<TypeSpecifierNode> parser_return_type_hint_;
	std::optional<FunctionCallDefinitionLookupRecord> definition_lookup_record_;
	std::optional<DependentUnqualifiedCallLookupRecord> dependent_unqualified_lookup_record_;
	uint32_t dependent_qualified_lookup_record_index_ = TypeInfo::kNoDependentQualifiedName;
	uint8_t call_flags_ = 0;
};

// Constructor call node - represents constructor calls like T(args)
class InitializerListNode;

class ConstructorCallNode {
public:
	explicit ConstructorCallNode(const TypeSpecifierNode& type_node, ChunkedVector<ASTNode>&& arguments, Token called_from_token)
		: type_node_(type_node), arguments_(std::move(arguments)), called_from_(called_from_token) {}
	explicit ConstructorCallNode(ASTNode type_node, ChunkedVector<ASTNode>&& arguments, Token called_from_token)
		: ConstructorCallNode(type_node.as<TypeSpecifierNode>(), std::move(arguments), called_from_token) {}
	explicit ConstructorCallNode(const TypeSpecifierNode& type_node, ASTNode aggregate_initializer, Token called_from_token)
		: type_node_(type_node), called_from_(called_from_token), flags_(AggregateInitialization) {
		arguments_.push_back(aggregate_initializer);
	}
	explicit ConstructorCallNode(ASTNode type_node, ASTNode aggregate_initializer, Token called_from_token)
		: ConstructorCallNode(type_node.as<TypeSpecifierNode>(), aggregate_initializer, called_from_token) {}

	const TypeSpecifierNode& type_node() const { return type_node_; }
	TypeSpecifierNode& type_specifier_node() {
		journalLegacyAstOwnerRewrite(*this);
		return type_node_;
	}
	const TypeSpecifierNode& type_specifier_node() const { return type_node_; }
	const auto& arguments() const { return arguments_; }
	bool isAggregateInitialization() const { return (flags_ & AggregateInitialization) != 0; }
	const InitializerListNode* aggregateInitializer() const;
	ConstructorCallNode withSubstitutedTypeAndArguments(const TypeSpecifierNode& type_node, ChunkedVector<ASTNode>&& arguments) const;
	const ConstructorDeclarationNode* resolved_constructor() const { return resolved_constructor_; }

	void add_argument(ASTNode argument) {
		journalLegacyAstOwnerRewrite(*this);
		arguments_.push_back(argument);
	}
	void set_resolved_constructor(const ConstructorDeclarationNode* ctor) const {
		journalLegacyAstOwnerRewrite(const_cast<ConstructorCallNode&>(*this));
		resolved_constructor_ = ctor;
	}

	Token called_from() const { return called_from_; }

private:
	TypeSpecifierNode type_node_;	// TypeSpecifierNode representing the type being constructed
	ChunkedVector<ASTNode> arguments_;
	Token called_from_;
	mutable const ConstructorDeclarationNode* resolved_constructor_ = nullptr;
	enum : uint8_t { AggregateInitialization = 1 };
	uint8_t flags_ = 0;
};

// Returns true if any parameter of `func` still carries an unsubstituted
// placeholder type (TypeCategory::Auto/DeclTypeAuto with invalid TypeIndex,
// or a TypeIndex that resolves to a dependent placeholder).
// Defined here, after FunctionDeclarationNode and DeclarationNode are fully
// declared, so it can call their member functions.
// Used by instantiation and codegen paths to decide whether a function node
// is safe to register for code generation.
inline bool functionHasUnresolvedPlaceholderSignature(const FunctionDeclarationNode& func) {
	if (func.has_noexcept_expression()) {
		return true;
	}
	if (typeSpecStillUsesDependentPlaceholder(func.decl_node().type_specifier_node())) {
		return true;
	}
	for (const auto& param : func.parameter_nodes()) {
		if (param.is<DeclarationNode>()) {
			const auto& type_node = param.as<DeclarationNode>().type_node();
			if (type_node.is<TypeSpecifierNode>()) {
				if (typeSpecStillUsesDependentPlaceholder(type_node.as<TypeSpecifierNode>())) {
					return true;
				}
			}
		}
	}
	return false;
}
