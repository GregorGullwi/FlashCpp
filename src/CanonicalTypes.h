#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <thread>
#include <vector>
#include <unordered_map>

#include "ArenaAccounting.h"
#include "ChunkedAnyVector.h"
#include "Log.h"
#include "CompileError.h"
#include "FrontendIds.h"
#include "InlineVector.h"
#include "TypeQualifiers.h"

enum class CanonicalBuiltinKind : uint8_t {
	Void, Bool, Char, SignedChar, UnsignedChar, WChar, Char8, Char16, Char32,
	Short, UnsignedShort, Int, UnsignedInt, Long, UnsignedLong,
	LongLong, UnsignedLongLong, Float, Double, LongDouble, Nullptr,
	Count,
};

enum class CanonicalTypeKind : uint8_t {
	Builtin, Qualified, Pointer, LValueReference, RValueReference, Array,
	Function, FunctionParam, Record, MemberObjectPointer, MemberFunctionPointer,
	Enum, TemplateParameter, TemplateSpecialization, AliasTemplateSpecialization, TemplateArg,
	DependentName, DependentTemplateMember, NameBytes,
	// Internal Spec/DTM argument-list links carrying opaque payload identities.
	NonTypeTemplateArg, TemplateTemplateArg, DependentTemplateTemplateArg,
	// A qualified member-alias use with published declaration identity:
	// child is the owner qualifier, array_extent packs the alias TemplateDeclId
	// (low 32) with a type-only TemplateArg chain head (high 32). Appended last
	// so the numeric identities of the existing kinds are unchanged.
	DependentMemberAlias,
	// Internal converted integral value and typed-value specialization argument link.
	IntegralValue, ValueTemplateArg,
	// Converted structural-class value: child is the class type, extent is an
	// ordered ValueTemplateArg chain (low 32) and direct base count (high 32).
	StructuralValue,
	// Converted structural-array value: child is the published array type,
	// extent is an ordered ValueTemplateArg chain (low 32) and element count
	// (high 32). Element nodes are IntegralValue, FloatingValue,
	// StructuralValue, or another StructuralArrayValue.
	StructuralArrayValue,
	// Anonymous union value: child is its containing record type. The extent
	// packs a value link (low 32), first variant ordinal (next 16), and selected
	// relative variant plus one (high 16); zero selection means no active member.
	StructuralUnionValue,
	// Internal converted floating value: child is its Float/Double type and
	// array_extent is the exact value representation (32 or 64 bits).
	FloatingValue,
	// Null pointer-like value: child is its canonical Pointer,
	// MemberObjectPointer, or MemberFunctionPointer type and extent is zero.
	NullPointerValue,
	// Non-null member-object pointer: child is its MemberObjectPointer type and
	// extent packs the declaring class TypeId (low 32) with the selected member
	// ordinal (high 16).
	MemberObjectPointerValue,
	// Non-null member-function pointer: child is its MemberFunctionPointer type
	// and extent packs the declaring class TypeId (low 32) with the selected
	// function ordinal (high 16).
	MemberFunctionPointerValue,
	// Null pointer constant of type std::nullptr_t: child is the canonical
	// nullptr_t builtin and extent is zero.
	NullptrValue,
	// Non-null function pointer: child is its declared Pointer-to-Function type;
	// extent is the published target function EntityId, never a spelling handle.
	FunctionPointerValue,
	// Nested class identity: owner TypeId in child and declaring EntityId in extent.
	NestedRecord,
	// Non-null object pointer: child is its canonical Pointer type; extent packs
	// the published target EntityId (low 32) and signed element offset (high 32).
	ObjectPointerValue,
};

constexpr bool isCanonicalClassTypeKind(CanonicalTypeKind kind) {
	return kind == CanonicalTypeKind::Record || kind == CanonicalTypeKind::TemplateSpecialization || kind == CanonicalTypeKind::NestedRecord;
}

enum class CanonicalTemplateArgKind : uint8_t {
	Type = 0,
	NonType = 1,
	Template = 2,
	DependentTemplate = 3,
	Value = 4,
};

// Mixed specialization argument. Type uses TypeId, NonType uses opaque ExprId
// identity (no constant folding here), Value uses an internal IntegralValue,
// FloatingValue, or StructuralValue TypeId, and Template uses a published primary
// class TemplateDeclId. DependentTemplate uses the owning published class
// TemplateDeclId plus its template-parameter index. Concrete packs expand into
// this ordered list.
struct CanonicalTemplateArgument {
	CanonicalTemplateArgKind kind;
	TypeId type;
	ExprId expr;
	TemplateDeclId template_decl;
	uint32_t template_parameter_index;

	static CanonicalTemplateArgument makeType(TypeId type_id) {
		return CanonicalTemplateArgument{
			CanonicalTemplateArgKind::Type, type_id, ExprId{}, TemplateDeclId{}, 0};
	}
	static CanonicalTemplateArgument makeNonType(ExprId expr_id) {
		return CanonicalTemplateArgument{
			CanonicalTemplateArgKind::NonType, TypeId{}, expr_id, TemplateDeclId{}, 0};
	}
	static CanonicalTemplateArgument makeValue(TypeId value_id) {
		return CanonicalTemplateArgument{CanonicalTemplateArgKind::Value, value_id, ExprId{}, TemplateDeclId{}, 0};
	}
	static CanonicalTemplateArgument makeTemplate(TemplateDeclId template_decl_id) {
		return makeTemplate(template_decl_id, TypeId{});
	}
	static CanonicalTemplateArgument makeTemplate(TemplateDeclId template_decl_id, TypeId owner_specialization) {
		return CanonicalTemplateArgument{
			CanonicalTemplateArgKind::Template, owner_specialization, ExprId{}, template_decl_id, 0};
	}
	static CanonicalTemplateArgument makeDependentTemplate(
		TemplateDeclId template_decl_id,
		uint32_t parameter_index) {
		return CanonicalTemplateArgument{
			CanonicalTemplateArgKind::DependentTemplate,
			TypeId{},
			ExprId{},
			template_decl_id,
			parameter_index};
	}
};

static_assert(sizeof(CanonicalTemplateArgument) == 20);

// Selection gate for specialization identity. Both ids are interned in the
// current frontend context from a published TemplateDeclId and canonical
// arguments. When both publish, a flat registry match is accepted only if it
// names the same specialization. A side that cannot publish leaves the legacy
// flat key authoritative instead of fabricating identity from spelling or a
// flattened projection.
inline bool canonicalSpecializationSelectionAllowed(TypeId request_key, TypeId declaration_key) {
	if (!request_key || !declaration_key) {
		return true;
	}
	return request_key == declaration_key;
}

enum class CanonicalTypeNodeFlags : uint8_t {
	None = 0,
	KnownArrayBound = 1 << 0,
	VariadicFunction = 1 << 1,
	NoexceptFunction = 1 << 2,
	FunctionLValueRef = 1 << 3,
	FunctionRValueRef = 1 << 4,
	FunctionDllImport = 1 << 5,
	FunctionDllExport = 1 << 6,
	DependentNoexceptFunction = 1 << 7,
};

// Stored in CanonicalTypeNode::builtin for Function nodes only.
enum class CanonicalCallingConvention : uint8_t {
	Default = 0,
	Cdecl,
	Stdcall,
	Fastcall,
	Vectorcall,
	Thiscall,
	Clrcall,
	Count,
};

enum class CanonicalDllLinkage : uint8_t {
	None = 0,
	Import,
	Export,
};

inline CanonicalTypeNodeFlags operator|(CanonicalTypeNodeFlags a, CanonicalTypeNodeFlags b) {
	return static_cast<CanonicalTypeNodeFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}
inline CanonicalTypeNodeFlags& operator|=(CanonicalTypeNodeFlags& a, CanonicalTypeNodeFlags b) {
	return a = a | b;
}
inline bool hasCanonicalTypeNodeFlag(CanonicalTypeNodeFlags flags, CanonicalTypeNodeFlags bit) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(bit)) != 0;
}

inline uint64_t packFunctionArrayExtent(TypeId param_link, ExprId dependent_noexcept) {
	return static_cast<uint64_t>(param_link.value) |
		(static_cast<uint64_t>(dependent_noexcept.value) << 32);
}

inline TypeId unpackFunctionParamLink(uint64_t array_extent) {
	return TypeId{static_cast<uint32_t>(array_extent)};
}

inline ExprId unpackFunctionDependentNoexcept(uint64_t array_extent) {
	return ExprId{static_cast<uint32_t>(array_extent >> 32)};
}

inline uint64_t packTemplateParameterExtent(TemplateDeclId template_decl, uint32_t parameter_index) {
	return static_cast<uint64_t>(template_decl.value) |
		(static_cast<uint64_t>(parameter_index) << 32);
}

inline TemplateDeclId unpackTemplateParameterDecl(uint64_t array_extent) {
	return TemplateDeclId{static_cast<uint32_t>(array_extent)};
}

inline uint32_t unpackTemplateParameterIndex(uint64_t array_extent) {
	return static_cast<uint32_t>(array_extent >> 32);
}

inline uint64_t packStructuralValueExtent(TypeId subobjects, uint32_t base_count) {
	return static_cast<uint64_t>(subobjects.value) | (static_cast<uint64_t>(base_count) << 32);
}

inline TypeId unpackStructuralValueSubobjects(uint64_t extent) { return TypeId{static_cast<uint32_t>(extent)}; }
inline uint32_t unpackStructuralValueBaseCount(uint64_t extent) { return static_cast<uint32_t>(extent >> 32); }

inline uint16_t unpackStructuralUnionFirstVariant(uint64_t extent) { return static_cast<uint16_t>(extent >> 32); }
inline std::optional<uint16_t> unpackStructuralUnionActiveVariant(uint64_t extent) {
	const uint16_t selected = static_cast<uint16_t>(extent >> 48);
	return selected == 0 ? std::nullopt : std::optional<uint16_t>{static_cast<uint16_t>(unpackStructuralUnionFirstVariant(extent) + selected - 1)};
}

inline uint64_t packStructuralArrayExtent(TypeId elements, uint32_t element_count) {
	return packStructuralValueExtent(elements, element_count);
}

inline uint32_t unpackStructuralArrayElementCount(uint64_t extent) {
	return unpackStructuralValueBaseCount(extent);
}

inline uint64_t packMemberObjectPointerValueExtent(TypeId declaring_class, uint16_t member_ordinal) {
	return static_cast<uint64_t>(declaring_class.value) | (static_cast<uint64_t>(member_ordinal) << 32);
}

inline TypeId unpackMemberObjectPointerValueDeclaringClass(uint64_t extent) {
	return TypeId{static_cast<uint32_t>(extent)};
}

inline uint16_t unpackMemberObjectPointerValueOrdinal(uint64_t extent) {
	return static_cast<uint16_t>(extent >> 32);
}

inline uint64_t packMemberFunctionPointerValueExtent(TypeId declaring_class, uint16_t function_ordinal) {
	return static_cast<uint64_t>(declaring_class.value) |
		(static_cast<uint64_t>(function_ordinal) << 32);
}

inline TypeId unpackMemberFunctionPointerValueDeclaringClass(uint64_t extent) {
	return TypeId{static_cast<uint32_t>(extent)};
}

inline uint16_t unpackMemberFunctionPointerValueOrdinal(uint64_t extent) {
	return static_cast<uint16_t>(extent >> 32);
}

inline uint64_t packObjectPointerValueExtent(EntityId target, int32_t element_offset) {
	return static_cast<uint64_t>(target.value) |
		(static_cast<uint64_t>(static_cast<uint32_t>(element_offset)) << 32);
}

inline EntityId unpackObjectPointerValueTarget(uint64_t extent) {
	return EntityId{static_cast<uint32_t>(extent)};
}

inline int32_t unpackObjectPointerValueOffset(uint64_t extent) {
	return static_cast<int32_t>(static_cast<uint32_t>(extent >> 32));
}

inline uint64_t packDependentTemplateMemberExtent(TypeId name_link, TypeId arg_link) {
	return static_cast<uint64_t>(name_link.value) |
		(static_cast<uint64_t>(arg_link.value) << 32);
}

inline TypeId unpackDependentTemplateMemberName(uint64_t array_extent) {
	return TypeId{static_cast<uint32_t>(array_extent)};
}

inline TypeId unpackDependentTemplateMemberArgs(uint64_t array_extent) {
	return TypeId{static_cast<uint32_t>(array_extent >> 32)};
}

// A class-template specialization packs the primary TemplateDeclId in the low
// 32 bits of array_extent. A direct member class template also packs its
// instantiated enclosing class TypeId in the high 32 bits so two same-spelling
// member templates under different owner arguments cannot share identity.
inline uint64_t packTemplateSpecializationExtent(TemplateDeclId primary, TypeId member_owner) {
	return static_cast<uint64_t>(primary.value) | (static_cast<uint64_t>(member_owner.value) << 32);
}

inline TemplateDeclId unpackTemplateSpecializationDecl(uint64_t array_extent) {
	return TemplateDeclId{static_cast<uint32_t>(array_extent)};
}

inline TypeId unpackTemplateSpecializationOwner(uint64_t array_extent) {
	return TypeId{static_cast<uint32_t>(array_extent >> 32)};
}

// A qualified member-alias use packs the published alias TemplateDeclId in the
// low 32 bits and the type-only argument chain head in the high 32 bits.
inline uint64_t packDependentMemberAliasExtent(TemplateDeclId member, TypeId arg_link) {
	return static_cast<uint64_t>(member.value) |
		(static_cast<uint64_t>(arg_link.value) << 32);
}

inline TemplateDeclId unpackDependentMemberAliasDecl(uint64_t array_extent) {
	return TemplateDeclId{static_cast<uint32_t>(array_extent)};
}

inline TypeId unpackDependentMemberAliasArgs(uint64_t array_extent) {
	return TypeId{static_cast<uint32_t>(array_extent >> 32)};
}

// An immutable structural node. A child is a canonical identity in this table,
// never an AST pointer, spelling, legacy TypeIndex, or telemetry key.
// FunctionParam links store the parameter TypeId in array_extent and the next
// link in child. Member pointers store the owner TypeId in array_extent and the
// pointee in child. Opaque Record and Enum nodes store EntityId in array_extent.
// Function nodes pack parameter-list TypeId in the low 32 bits of array_extent
// and optional dependent-noexcept ExprId in the high 32 bits. TemplateParameter
// nodes pack TemplateDeclId in the low 32 bits and parameter index in the high
// 32 bits. TemplateSpecialization and AliasTemplateSpecialization pack the
// TemplateDeclId in the low 32 bits of array_extent, an optional direct-member
// owner TypeId in the high 32 bits, and the first TemplateArg /
// NonTypeTemplateArg / TemplateTemplateArg / DependentTemplateTemplateArg link
// in child.
// TemplateArg links store a type TypeId in array_extent; NonTypeTemplateArg links
// store an opaque NTTP ExprId; TemplateTemplateArg links pack a published primary
// class or alias TemplateDeclId (low 32) with an optional canonical enclosing
// class-template specialization TypeId (high 32); DependentTemplateTemplateArg
// links pack an owning class
// TemplateDeclId plus its template-parameter index. DependentName stores its qualifier in child and a NameBytes link
// in array_extent. DependentTemplateMember stores its qualifier in child and
// packs a NameBytes link (low 32) with a type-only TemplateArg chain head
// (high 32) in array_extent — the unresolved member template-id form without a
// published TemplateDeclId.
// DependentMemberAlias stores its qualifier in child and packs a published
// alias TemplateDeclId (low 32) with a type-only TemplateArg chain head
// (high 32) in array_extent — the resolved-by-identity member template-id form.
// NameBytes is an internal content link: child is the next link, builtin holds
// the byte count (1..8), and array_extent packs identifier bytes little-endian.
// It is not a type or a spelling-handle identity. All links share node rollback.
// IntegralValue is internal: child is its converted integral/enum type and
// array_extent is its converted 64-bit value representation. FloatingValue is
// internal: child is its Float/Double type and array_extent is the exact value
// representation. NullPointerValue is internal: child is its pointer-like type
// and extent is zero. MemberObjectPointerValue is internal: child is its
// MemberObjectPointer type and extent packs its declaring class TypeId with the
// selected member ordinal. MemberFunctionPointerValue is internal: child is its
// MemberFunctionPointer type and extent packs its declaring class TypeId with the
// selected member function ordinal. NullptrValue is internal: child is the
// canonical nullptr_t builtin and extent is zero. FunctionPointerValue is internal:
// child is its declared function pointer type and extent is its target EntityId.
// ObjectPointerValue is internal: child is its canonical pointer type and extent
// packs the target object EntityId with its signed element offset.
// ValueTemplateArg stores the
// converted value TypeId in array_extent and the next link in child.
struct CanonicalTypeNode {
	TypeId child;
	CanonicalTypeKind kind;
	CanonicalBuiltinKind builtin;
	CVQualifier qualifiers;
	CanonicalTypeNodeFlags flags;
	uint64_t array_extent;
	friend bool operator==(CanonicalTypeNode, CanonicalTypeNode) = default;
};

static_assert(std::is_trivially_copyable_v<CanonicalTypeNode>);
static_assert(sizeof(CanonicalTypeNode) == 16);

inline bool isCanonicalFunctionPointerTargetCompatible(CanonicalTypeNode source, CanonicalTypeNode destination) {
	if (source.kind != CanonicalTypeKind::Function || destination.kind != CanonicalTypeKind::Function) return false;
	// [conv.fctptr] permits dropping noexcept, never adding it.
	if (!hasCanonicalTypeNodeFlag(destination.flags, CanonicalTypeNodeFlags::NoexceptFunction)) {
		source.flags = static_cast<CanonicalTypeNodeFlags>(static_cast<uint8_t>(source.flags) &
			~static_cast<uint8_t>(CanonicalTypeNodeFlags::NoexceptFunction));
	}
	return source == destination;
}

struct CanonicalTypeArenaStats {
	uint64_t used_bytes;
	uint64_t reserved_bytes;
};

enum class CanonicalRecordLayoutFlags : uint8_t {
	None = 0,
	Union = 1 << 0,
};

enum class CanonicalEnumLayoutFlags : uint8_t {
	None = 0,
	Scoped = 1 << 0,
	FixedUnderlying = 1 << 1,
	ForwardDeclaration = 1 << 2,
};

inline CanonicalEnumLayoutFlags operator|(CanonicalEnumLayoutFlags a,
	CanonicalEnumLayoutFlags b) {
	return static_cast<CanonicalEnumLayoutFlags>(
		static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}
inline bool hasCanonicalEnumLayoutFlag(CanonicalEnumLayoutFlags flags,
	CanonicalEnumLayoutFlags bit) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(bit)) != 0;
}

// Complete-object layout is separate from immutable canonical type identity.
// It is keyed by the published EntityId and contains no spelling, TypeIndex,
// AST pointer, or parser-owned state. This snapshot proves that a nominal type
// has a complete object representation suitable for fixed-bound array formation.
// Member and base field schemas are published separately against the same EntityId.
struct CanonicalRecordLayout {
	EntityId entity;
	uint32_t size_bytes;
	uint32_t layout_data_size_bytes;
	uint32_t non_virtual_size_bytes;
	uint16_t alignment;
	uint16_t member_count;
	uint16_t direct_base_count;
	CanonicalRecordLayoutFlags flags;
	friend bool operator==(CanonicalRecordLayout, CanonicalRecordLayout) = default;
};

struct CanonicalEnumLayout {
	EntityId entity;
	TypeId underlying_type;
	TypeId unfixed_promotion_type{};
	uint32_t size_bytes;
	uint16_t enumerator_count;
	CanonicalEnumLayoutFlags flags;
	friend bool operator==(CanonicalEnumLayout, CanonicalEnumLayout) = default;
};

inline bool hasCanonicalRecordLayoutFlag(CanonicalRecordLayoutFlags flags,
	CanonicalRecordLayoutFlags bit) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(bit)) != 0;
}

enum class CanonicalAccess : uint8_t {
	Public = 0,
	Protected = 1,
	Private = 2,
};

enum class CanonicalRecordMemberFlags : uint8_t {
	None = 0,
	Bitfield = 1 << 0,
	NoUniqueAddress = 1 << 1,
	UnionVariant = 1 << 2,
	UnionGroupStart = 1 << 3,
	UnionGroupEnd = 1 << 4,
	// A variant injected through a nested anonymous union. The enclosing
	// UnionVariant group keeps the contiguous cluster and its storage identity;
	// these bits key the nested group separately so its active variant and
	// default initializer cannot collapse into an outer sibling's identity.
	NestedUnionVariant = 1 << 5,
	NestedUnionGroupStart = 1 << 6,
	NestedUnionGroupEnd = 1 << 7,
};

enum class CanonicalRecordBaseFlags : uint8_t {
	None = 0,
	Virtual = 1 << 0,
};

// Unified semantic facts for a completed class, keyed by canonical TypeId. The
// structural properties and the default-construction facts share one mask so a
// trait check reads a single flag system regardless of which group a fact
// belongs to; the bit values are disjoint and stable.
enum class CanonicalRecordFacts : uint32_t {
	None = 0,
	Polymorphic = 1u << 0,
	Final = 1u << 1,
	Abstract = 1u << 2,
	TriviallyCopyable = 1u << 3,
	Trivial = 1u << 4,
	Pod = 1u << 5,
	StandardLayout = 1u << 6,
	Aggregate = 1u << 7,
	Empty = 1u << 8,
	Destructible = 1u << 9,
	TriviallyDestructible = 1u << 10,
	NothrowDestructible = 1u << 11,
	HasTrivialDestructor = 1u << 12,
	HasVirtualDestructor = 1u << 13,
	DefaultConstructible = 1u << 14,
	TriviallyDefaultConstructible = 1u << 15,
	NothrowDefaultConstructible = 1u << 16,
	DestructorDeleted = 1u << 17,
	DestructorNonPublic = 1u << 18,
	DestructorVirtual = 1u << 19,
	DestructorNonTrivial = 1u << 20,
	DestructorHasNoexceptSpecifier = 1u << 21,
	DestructorNoexcept = 1u << 22,
	TrivialCopyingSpecialMembers = 1u << 23,
	TrivialDefaultConstructor = 1u << 24,
	// The aggregate triviality and lifetime answers below are complete for this
	// record. Absence means a consumer must use the recursive compatibility path.
	AggregateTraitFacts = 1u << 25,
	// The aggregate default-construction answers are complete for this record.
	AggregateDefaultConstructionFacts = 1u << 26,
};

// Semantic facts that cannot be derived from object layout alone. These are
// keyed by canonical class TypeId rather than a spelling or parser type index.
struct CanonicalRecordProperties {
	TypeId type;
	CanonicalRecordFacts facts = CanonicalRecordFacts::None;
	friend bool operator==(CanonicalRecordProperties, CanonicalRecordProperties) = default;
};

// Triviality and lifetime facts for one data member subobject. The owning
// record publishes one entry per declaration ordinal, so a consumer reads the
// subobject answer without walking the legacy StructTypeInfo graph. Destructor
// access and deletion are recorded separately because triviality ignores both
// while destructibility applies them.
enum class CanonicalRecordMemberFacts : uint16_t {
	None = 0,
	TriviallyCopyable = 1u << 0,
	Trivial = 1u << 1,
	Destructible = 1u << 2,
	TriviallyDestructible = 1u << 3,
	NothrowDestructible = 1u << 4,
	HasTrivialDestructor = 1u << 5,
	HasVirtualDestructor = 1u << 6,
	DestructorDeleted = 1u << 7,
	DestructorNonPublic = 1u << 8,
	DestructorNonTrivial = 1u << 9,
	DefaultConstructible = 1u << 10,
	TriviallyDefaultConstructible = 1u << 11,
	NothrowDefaultConstructible = 1u << 12,
	Empty = 1u << 13,
	StandardLayout = 1u << 14,
	// The canonical schema cannot represent this member's subobject answer;
	// consumers fall back to the compatibility classifier for this entry.
	Unknown = 1u << 15,
};

constexpr CanonicalRecordMemberFacts operator|(CanonicalRecordMemberFacts a, CanonicalRecordMemberFacts b) {
	return static_cast<CanonicalRecordMemberFacts>(static_cast<uint16_t>(a) | static_cast<uint16_t>(b));
}
constexpr CanonicalRecordMemberFacts& operator|=(CanonicalRecordMemberFacts& a, CanonicalRecordMemberFacts b) {
	return a = a | b;
}
constexpr bool hasCanonicalRecordMemberFact(CanonicalRecordMemberFacts flags, CanonicalRecordMemberFacts bit) {
	return (static_cast<uint16_t>(flags) & static_cast<uint16_t>(bit)) != 0;
}

// Data-member schema entry. Spelling is deliberately absent: identity is the
// owning EntityId, declaration order, TypeId, and layout facts.
struct CanonicalRecordMember {
	TypeId type;
	uint32_t offset_bytes;
	uint32_t size_bytes;
	uint8_t bit_width;
	uint8_t bit_offset;
	CanonicalAccess access;
	CanonicalRecordMemberFlags flags;
	friend bool operator==(CanonicalRecordMember, CanonicalRecordMember) = default;
};

struct CanonicalRecordBase {
	EntityId entity;
	uint32_t offset_bytes;
	CanonicalAccess access;
	CanonicalRecordBaseFlags flags;
	friend bool operator==(CanonicalRecordBase, CanonicalRecordBase) = default;
};

// Inheritance edge keyed by canonical class TypeId. It includes the target
// layout offset so conversions involving class-template specializations can
// lower without looking the owners back up through parser TypeIndex state.
struct CanonicalClassBase {
	TypeId type;
	CanonicalAccess access;
	CanonicalRecordBaseFlags flags;
	uint32_t offset_bytes = 0;
	friend bool operator==(CanonicalClassBase, CanonicalClassBase) = default;
};

// Finalized virtual-base subobject in ABI table order. The owning schema's
// list position is the runtime virtual-base table index, so no index is stored
// per entry. `offset_bytes` is the complete-object offset published by layout.
// Keying stays structural: the source is the owning class TypeId and the target
// is this entry's TypeId.
struct CanonicalVirtualBase {
	TypeId type;
	uint32_t offset_bytes;
	friend bool operator==(CanonicalVirtualBase, CanonicalVirtualBase) = default;
};

// Nested type-member schema entry for tip lookup after substitution.
// Identifier content is a NameBytes link (structural content), never StringHandle.
struct CanonicalNamedTypeMember {
	TypeId type;
	TypeId name;
	friend bool operator==(CanonicalNamedTypeMember, CanonicalNamedTypeMember) = default;
};

// Publication input: spelling is lookup content only; stored as NameBytes.
struct CanonicalNamedTypeMemberSpec {
	std::string_view name;
	TypeId type;
};

enum class CanonicalMemberFunctionFlags : uint16_t {
	None = 0,
	Static = 1 << 0,
	Constexpr = 1 << 1,
	Explicit = 1 << 2,
	Deleted = 1 << 3,
	Virtual = 1 << 4,
	PureVirtual = 1 << 5,
	NonPublic = 1 << 6,
	Variadic = 1 << 7,
	Override = 1 << 8,
	Final = 1 << 9,
	Defaulted = 1 << 10,
	ConversionOperator = 1 << 11,
	ConversionTarget = 1 << 12,
};

// Canonical member-function entry keyed by declaring class TypeId. Identity is
// the signature TypeId plus lookup content (name or operator kind) and
// qualification flags. `name` is a NameBytes link, empty for operators.
struct CanonicalMemberFunction {
	TypeId signature;
	TypeId name;
	CanonicalMemberFunctionFlags flags;
	uint8_t operator_kind;
	CVQualifier cv_qualifier;
	ReferenceQualifier ref_qualifier;
	uint16_t ordinal = 0;
	TypeId conversion_target;
	friend bool operator==(CanonicalMemberFunction, CanonicalMemberFunction) = default;
};
static_assert(sizeof(CanonicalMemberFunction) == 20);

// Publication input for one member function. Spelling is lookup content only.
// `ordinal` is the declaring record's member-function ordinal.
struct CanonicalMemberFunctionSpec {
	std::string_view name;
	TypeId signature;
	CanonicalMemberFunctionFlags flags = CanonicalMemberFunctionFlags::None;
	uint8_t operator_kind = 0;
	CVQualifier cv_qualifier = CVQualifier::None;
	ReferenceQualifier ref_qualifier = ReferenceQualifier::None;
	uint16_t ordinal = 0;
	TypeId conversion_target = TypeId{};
};

inline bool hasCanonicalMemberFunctionFlag(CanonicalMemberFunctionFlags flags, CanonicalMemberFunctionFlags bit) {
	return (static_cast<uint16_t>(flags) & static_cast<uint16_t>(bit)) != 0;
}

inline CanonicalMemberFunctionFlags operator|(CanonicalMemberFunctionFlags a, CanonicalMemberFunctionFlags b) {
	return static_cast<CanonicalMemberFunctionFlags>(static_cast<uint16_t>(a) | static_cast<uint16_t>(b));
}

enum class CanonicalRecordFunctionFlags : uint8_t {
	None = 0,
	Implicit = 1 << 0,
	ExplicitlyDefaulted = 1 << 1,
	NonPublic = 1 << 2,
	Deleted = 1 << 3,
	Explicit = 1 << 4,
	Variadic = 1 << 5,
};

enum class CanonicalRecordConstructorStatus : uint8_t {
	Complete,
	Unimportable,
	Conditional,
	Deleted,
};

// Constructor schema entry for a completed record, keyed by the record's
// EntityId. Parameter identity is canonical (TypeId); spelling is absent.
// `parameter_begin`/`parameter_count` index the table's flat parameter arena;
// minimum_parameter_count accounts for trailing default arguments. The 2-bit
// fields in default_exception_bits classify at most 16 defaults relative to
// minimum_parameter_count; later defaults stay Unknown. A deleted declaration
// whose signature imports is Complete with the Deleted flag and carries its
// real parameter types, so a deleted copy and a deleted move stay distinct by
// canonical shape rather than by spelling. Only non-complete status entries
// carry an arity range without parameter types.
enum class CanonicalDefaultException : uint8_t {
	Unknown = 0,
	Nothrow = 1,
	KnownThrowing = 2,
};

struct CanonicalRecordConstructor {
	uint32_t parameter_begin;
	uint16_t parameter_count;
	CanonicalRecordFunctionFlags flags;
	uint8_t is_noexcept;
	CanonicalRecordConstructorStatus status;
	uint16_t minimum_parameter_count;
	uint32_t default_exception_bits;
	friend bool operator==(CanonicalRecordConstructor, CanonicalRecordConstructor) = default;
};
static_assert(sizeof(CanonicalRecordConstructor) == 16);

inline size_t canonicalConstructorDefaultCount(const CanonicalRecordConstructor& constructor) {
	return static_cast<size_t>(constructor.parameter_count) - constructor.minimum_parameter_count;
}

inline CanonicalDefaultException canonicalConstructorDefaultException(const CanonicalRecordConstructor& constructor, size_t default_index) {
	if (default_index >= 16) {
		return CanonicalDefaultException::Unknown;
	}
	return static_cast<CanonicalDefaultException>((constructor.default_exception_bits >> (default_index * 2)) & 0x3u);
}

inline void setCanonicalDefaultException(uint32_t& bits, size_t default_index, CanonicalDefaultException exception) {
	if (default_index >= 16) {
		return;
	}
	const uint32_t shift = static_cast<uint32_t>(default_index * 2);
	const uint32_t mask = 0x3u << shift;
	bits = (bits & ~mask) | (static_cast<uint32_t>(exception) << shift);
}

// Publication input for one constructor.
struct CanonicalRecordConstructorSpec {
	std::span<const TypeId> parameter_types;
	CanonicalRecordFunctionFlags flags = CanonicalRecordFunctionFlags::None;
	bool is_noexcept = false;
	// The max-value sentinel means every declared parameter is required.
	uint16_t minimum_parameter_count = std::numeric_limits<uint16_t>::max();
	uint32_t default_exception_bits = 0;
	CanonicalRecordConstructorStatus status = CanonicalRecordConstructorStatus::Complete;
	// The max-value sentinel derives the count from parameter_types. Status
	// entries use it to publish an arity range without parameter types.
	uint16_t declared_parameter_count = std::numeric_limits<uint16_t>::max();
};

// Canonical exception fact for one stamped expression identity. Facts are
// immutable and transaction-scoped; absence means Unknown.
struct CanonicalExpressionExceptionFact {
	ExprId expression;
	CanonicalDefaultException exception;
	friend bool operator==(CanonicalExpressionExceptionFact, CanonicalExpressionExceptionFact) = default;
};

inline CanonicalRecordFunctionFlags operator|(CanonicalRecordFunctionFlags a, CanonicalRecordFunctionFlags b) {
	return static_cast<CanonicalRecordFunctionFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}
inline bool hasCanonicalRecordFunctionFlag(CanonicalRecordFunctionFlags flags, CanonicalRecordFunctionFlags bit) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(bit)) != 0;
}

inline bool canonicalConstructorArityMatches(const CanonicalRecordConstructor& constructor, size_t argument_count) {
	if (argument_count < constructor.minimum_parameter_count) {
		return false;
	}
	if (argument_count > constructor.parameter_count &&
		!hasCanonicalRecordFunctionFlag(constructor.flags, CanonicalRecordFunctionFlags::Variadic)) {
		return false;
	}
	return true;
}

inline CanonicalRecordMemberFlags operator|(CanonicalRecordMemberFlags a, CanonicalRecordMemberFlags b) {
	return static_cast<CanonicalRecordMemberFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}
inline CanonicalRecordMemberFlags& operator|=(CanonicalRecordMemberFlags& a, CanonicalRecordMemberFlags b) {
	return a = a | b;
}
inline bool hasCanonicalRecordMemberFlag(CanonicalRecordMemberFlags flags, CanonicalRecordMemberFlags bit) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(bit)) != 0;
}

inline CanonicalRecordFacts operator|(CanonicalRecordFacts a, CanonicalRecordFacts b) {
	return static_cast<CanonicalRecordFacts>(
		static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}
inline CanonicalRecordFacts& operator|=(CanonicalRecordFacts& a, CanonicalRecordFacts b) {
	return a = a | b;
}
inline bool hasCanonicalRecordFact(CanonicalRecordFacts flags, CanonicalRecordFacts bit) {
	return (static_cast<uint32_t>(flags) & static_cast<uint32_t>(bit)) != 0;
}

inline CanonicalRecordBaseFlags operator|(CanonicalRecordBaseFlags a, CanonicalRecordBaseFlags b) {
	return static_cast<CanonicalRecordBaseFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}
inline CanonicalRecordBaseFlags& operator|=(CanonicalRecordBaseFlags& a, CanonicalRecordBaseFlags b) {
	return a = a | b;
}
inline bool hasCanonicalRecordBaseFlag(CanonicalRecordBaseFlags flags, CanonicalRecordBaseFlags bit) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(bit)) != 0;
}

static_assert(std::is_trivially_copyable_v<CanonicalRecordLayout>);
static_assert(std::is_trivially_copyable_v<CanonicalEnumLayout>);
static_assert(std::is_trivially_copyable_v<CanonicalRecordMember>);
static_assert(std::is_trivially_copyable_v<CanonicalRecordBase>);
static_assert(std::is_trivially_copyable_v<CanonicalRecordProperties>);
static_assert(std::is_trivially_copyable_v<CanonicalClassBase>);
static_assert(std::is_trivially_copyable_v<CanonicalNamedTypeMember>);
static_assert(sizeof(CanonicalRecordLayout) == 24);
static_assert(sizeof(CanonicalEnumLayout) == 20);
static_assert(sizeof(CanonicalRecordMember) == 16);
static_assert(sizeof(CanonicalRecordBase) == 12);
static_assert(sizeof(CanonicalRecordProperties) == 8);
static_assert(sizeof(CanonicalRecordMemberFacts) == 2);
static_assert(sizeof(CanonicalClassBase) == 12);
static_assert(sizeof(CanonicalVirtualBase) == 8);
static_assert(std::is_trivially_copyable_v<CanonicalVirtualBase>);
static_assert(sizeof(CanonicalNamedTypeMember) == 8);

class CanonicalTypeTransaction;

// Boundary 3A type table. IDs are local to one FrontendContext and are not
// portable hashes or ABI names. Equal requests in that context return one ID,
// regardless of request order. Opaque Record and Enum nodes are EntityId-keyed;
// records remain member-pointer owners, while full record and enum layout remain
// later families. Spelling-backed nominal names stay outside this table until
// EntityId publication lands.
// One mutex protects publication and reads; keep this boundary until the real
// structural-request trace passes the parallel-experiment handoff gates.
class CanonicalTypeTable {
	friend class CanonicalTypeTransaction;

public:
	CanonicalTypeTable() = default;
	explicit CanonicalTypeTable(SemanticArenaAccounting& accounting) : accounting_(&accounting) {}
	CanonicalTypeTable(const CanonicalTypeTable&) = delete;
	CanonicalTypeTable& operator=(const CanonicalTypeTable&) = delete;
	CanonicalTypeTable(CanonicalTypeTable&&) = delete;
	CanonicalTypeTable& operator=(CanonicalTypeTable&&) = delete;

	TypeId builtin(CanonicalBuiltinKind kind);

	TypeId qualify(TypeId type, CVQualifier qualifiers);

	TypeId pointer(TypeId pointee);

	TypeId array(TypeId element, size_t extent);

	TypeId arrayOfUnknownBound(TypeId element);

	TypeId reference(TypeId referent, ReferenceQualifier qualifier);

	// Free-function and cv/ref-qualified function types. Calling convention is
	// stored in the unused builtin byte for Function nodes; dllimport/dllexport
	// use dedicated flag bits. Dependent noexcept(expr) identity is an opaque
	// ExprId packed beside the parameter-list link; plain noexcept remains a flag.
	TypeId function(TypeId return_type, std::span<const TypeId> parameters, bool is_variadic,
		CVQualifier function_cv, ReferenceQualifier function_ref, bool is_noexcept,
		CanonicalCallingConvention calling_convention, CanonicalDllLinkage dll_linkage,
		ExprId dependent_noexcept);

	// Opaque class identity for member-pointer owners. Complete-object layout and
	// field schemas are published separately by EntityId; EntityId remains this
	// node's only key.
	TypeId record(EntityId entity);

	// Opaque enum identity. Underlying-type layout is published separately by
	// EntityId; EntityId remains this node's only key.
	TypeId enumeration(EntityId entity);

	// Callers supply the evaluated value after conversion to the declared or
	// deduced NTTP type: sign-extended for signed values, zero-extended otherwise.
	// No expression evaluation, target-width conversion, or source stamping occurs here.
	TypeId integralValue(TypeId value_type, uint64_t converted_bits);
	// Exact Float/Double representation. The caller supplies the bit pattern of
	// the declared floating type; no host-string or rounding identity is used.
	TypeId floatingValue(TypeId value_type, uint64_t converted_bits);
	// Null value of the supplied canonical pointer-like type. Non-null function
	// declaration targets use functionPointerValue separately.
	TypeId nullPointerValue(TypeId pointer_type);
	// Non-null object pointer: target is the published declaration EntityId and
	// element_offset is the signed array-element adjustment.
	TypeId objectPointerValue(TypeId pointer_type, EntityId target, int64_t element_offset);
	// Data-member target of a canonical MemberObjectPointer type. The declaring
	// class and ordinal are validated against that class's published field schema.
	TypeId memberObjectPointerValue(TypeId member_pointer_type, TypeId declaring_class, uint16_t member_ordinal);
	// Member-function target of a canonical MemberFunctionPointer type. The
	// adapter validates the declaring class and ordinal against its declaration
	// order before calling this API.
	TypeId memberFunctionPointerValue(TypeId member_function_pointer_type, TypeId declaring_class, uint16_t function_ordinal);
	// The declaration adapter supplies the published function identity and actual
	// function type; only identity and canonical types enter the key.
	TypeId functionPointerValue(TypeId pointer_type, EntityId target, TypeId target_function_type);
	// The sole value of std::nullptr_t, keyed by its canonical builtin type.
	TypeId nullptrValue(TypeId value_type);
	TypeId structuralValue(TypeId class_type, std::span<const TypeId> subobject_values, uint32_t base_count);
	TypeId structuralUnionValue(TypeId owner_type, uint16_t first_variant, std::optional<uint16_t> active_variant, TypeId value);

	// Converted array value keyed by its published array TypeId. The element
	// count must equal the published outer bound; each element must be a typed
	// integral/class/array value.
	TypeId structuralArrayValue(TypeId array_type, std::span<const TypeId> element_values);

	// Opaque type-template-parameter identity. Spelling is never part of this
	// key; callers publish TemplateDeclId + parameter index separately from the
	// legacy StringHandle binding used for lookup.
	TypeId templateParameter(TemplateDeclId template_decl, uint32_t parameter_index);

	// Class-template specialization identity: primary TemplateDeclId plus a
	// linked list of type TypeIds, opaque NTTP ExprIds, and/or published primary
	// class TemplateDeclIds. Concrete packs expand into the ordered link list;
	// callers must not invent TemplateDeclIds.
	TypeId templateSpecialization(TemplateDeclId primary,
		std::span<const CanonicalTemplateArgument> arguments);

	// Direct member class-template identity composes the instantiated enclosing
	// class with the member template's own arguments. The owner must be a
	// canonical class type; it is not an argument in the member's link list.
	TypeId memberTemplateSpecialization(TemplateDeclId member_primary, TypeId owner_specialization,
		std::span<const CanonicalTemplateArgument> arguments);

	// An unresolved alias template-id preserves its own declaration identity.
	// It may redirect to the alias target only after concrete substitution.
	TypeId aliasTemplateSpecialization(TemplateDeclId primary,
		std::span<const CanonicalTemplateArgument> arguments);

	TypeId aliasTemplateSpecialization(TemplateDeclId primary, std::span<const TypeId> arguments);

	// Direct alias patterns are keyed by declaration identity. The target is a
	// canonical type in that alias's parameter environment; it is never a
	// spelling or an AST pointer.
	void publishAliasTemplateTarget(TemplateDeclId primary, TypeId target,
		std::span<const CanonicalTemplateArgKind> parameter_kinds);

	void publishAliasTemplateTarget(TemplateDeclId primary, TemplateDeclId owner,
		TypeId target, std::span<const CanonicalTemplateArgKind> parameter_kinds);

	// Resolve a published direct member alias with its enclosing class-template
	// arguments and its own arguments. Both substitutions use the iterative
	// canonical worklist. Fail-closed: a partially dependent argument, a
	// non-Type owner/member argument layout, or an owner specialization that does
	// not cover every owner parameter reference the target performs returns
	// nullopt instead of substituting (a short layout would otherwise reach
	// substituteArgumentsUnlocked and throw). Extra owner arguments are ignored.
	std::optional<TypeId> resolveMemberAliasTarget(TemplateDeclId member,
		TypeId owner_specialization, std::span<const TypeId> alias_args);

	// Resolve a canonical qualified member-alias use by reading the alias
	// declaration identity it carries: the owner specialization is the node's
	// qualifier and the alias arguments are its type-only argument chain. This is
	// the auto-redirect entry point for DependentMemberAlias tips; a use without
	// published identity is not this kind and stays unresolved.
	std::optional<TypeId> resolveMemberAliasUse(TypeId use);

	std::optional<TypeId> aliasTemplateTarget(TemplateDeclId primary) const;

	// Redirect concrete direct alias-template specializations anywhere in a type
	// graph using the published alias targets. Dependent or unsupported aliases
	// keep their declaration identity; traversal is iterative and stack-bounded.
	TypeId resolveAliasTemplateSpecializations(TypeId type);
	// [temp.deduct.type]: expand alias-template type patterns before matching them.
	TypeId expandAliasTemplateDeductionPattern(TypeId type);

	// Template parameters, dependent member types, and non-folded noexcept
	// expressions remain unresolved even when their surrounding shape imports.
	bool hasDependentTypeComponents(TypeId type) const;

	// Type-only convenience overload for Spec identity.
	TypeId templateSpecialization(TemplateDeclId primary, std::span<const TypeId> arguments);

	TypeId nestedRecord(TypeId owner, EntityId entity);
	TypeId nestedRecordOwner(TypeId nested_record) const;
	EntityId nestedRecordEntity(TypeId nested_record) const;

	// Plain identifier members of unknown specializations. Qualifiers may be a
	// published type parameter, a type-only TemplateSpecialization (Primary<Args>),
	// or a prior dependent-name-family node. The caller supplies one normalized
	// identifier token, not a qualified spelling to recover or a lookup result
	// ([temp.dep.type]).
	TypeId dependentName(TypeId qualifier, std::string_view identifier);

	// Unresolved member template-id (T::Foo<Args> or Primary<Args>::Foo<U>)
	// without a published member TemplateDeclId. Identity is qualifier +
	// identifier content + type-only argument TypeIds. Qualifiers may include a
	// type-only TemplateSpecialization. ::template is a parse disambiguator and
	// is not stored.
	TypeId dependentTemplateMember(
		TypeId qualifier,
		std::string_view identifier,
		std::span<const TypeId> arguments);

	// Qualified member-alias use with a published alias TemplateDeclId. Identity
	// is qualifier + alias declaration + type-only argument TypeIds; no spelling
	// and no AST pointer participate. The resolver redirects the node only when
	// the owner specialization and every argument are concrete ([temp.dep]).
	TypeId dependentMemberAlias(
		TypeId qualifier,
		TemplateDeclId member,
		std::span<const TypeId> arguments);

	TypeId dependentNameQualifier(TypeId type) const;

	std::string dependentNameIdentifier(TypeId type) const;

	TypeId dependentTemplateMemberArguments(TypeId type) const;

	TemplateDeclId dependentMemberAliasDecl(TypeId type) const;

	TypeId dependentMemberAliasArguments(TypeId type) const;

	// Structural substitution for one published primary's type parameters.
	// Replaces TemplateParameter(env, i) with args[i], rebuilds Spec / DependentName
	// / DependentTemplateMember / Function / member-pointer / cv / pointer / array /
	// reference wrappers, and leaves unresolved member tips as DependentName-family
	// nodes (no lookup). Function and member-pointer rebuilds preserve calling
	// convention, cv/ref qualifiers, variadic, plain noexcept, dll linkage, and the
	// opaque dependent-noexcept ExprId; a substituted shape that violates those
	// categories fails closed. Pack / template-template args and production wiring
	// stay deferred. Spec NTTP ExprId arguments are preserved opaquely through
	// substitute. Iterative: logical depth does not map to native call depth.
	//
	// Concrete direct alias specializations anywhere in the substituted graph are
	// redirected to their published targets; mixed non-type / template-template
	// argument layouts are interpreted positionally against the target's published
	// parameter kinds.
	TypeId substitute(TypeId type, TemplateDeclId env, std::span<const TypeId> args);
	// Preserve declaration parameter positions across type/value environments;
	// non-type expressions remain opaque and are not evaluated here.
	TypeId substitute(TypeId type, TemplateDeclId env, std::span<const CanonicalTemplateArgument> args);

	TypeId memberObjectPointer(TypeId owner, TypeId pointee);

	TypeId memberFunctionPointer(TypeId owner, TypeId function);

	TypeId withoutTopLevelQualifiers(TypeId id) const;

	CanonicalTypeNode node(TypeId id) const;

	// Outer-to-inner array dimensions of a canonical type, with an unknown bound
	// reported as zero. Returns nullopt when the type is not an array after cv
	// and reference wrappers; an array of unknown bound returns at least one
	// entry (zero), so nullopt and an unknown outer bound stay distinguishable.
	std::optional<std::vector<size_t>> arrayDimensions(TypeId type) const;

	TypeId functionParameterType(TypeId param_link) const;

	TypeId functionParameterNext(TypeId param_link) const;

	TypeId functionParameters(TypeId function) const;

	ExprId functionDependentNoexcept(TypeId function) const;

	TypeId memberPointerOwner(TypeId member_pointer) const;

	TypeId memberPointerPointee(TypeId member_pointer) const;

	EntityId recordEntity(TypeId record) const;

	EntityId enumEntity(TypeId enumeration) const;

	TemplateDeclId templateParameterDecl(TypeId parameter) const;

	uint32_t templateParameterIndex(TypeId parameter) const;

	// Direct alias targets may capture parameters of the alias and its known
	// enclosing class template. An empty owner permits only alias parameters.
	bool dependsOnlyOnTemplateParameters(TypeId type, TemplateDeclId template_decl) const;

	bool dependsOnlyOnTemplateParameters(TypeId type, TemplateDeclId template_decl,
		TemplateDeclId owner_decl) const;

	TemplateDeclId templateSpecializationDecl(TypeId specialization) const;

	// Empty for a primary/namespace/global specialization; otherwise the
	// instantiated enclosing class of a direct member class template.
	TypeId templateSpecializationOwner(TypeId specialization) const;

	TypeId templateSpecializationArguments(TypeId specialization) const;

	TypeId templateArgumentType(TypeId arg_link) const;

	ExprId templateArgumentExpr(TypeId arg_link) const;

	TypeId templateArgumentValue(TypeId arg_link) const;

	TemplateDeclId templateArgumentTemplate(TypeId arg_link) const;

	TypeId templateArgumentTemplateOwner(TypeId arg_link) const;

	TemplateDeclId templateArgumentDependentTemplateDecl(TypeId arg_link) const;

	uint32_t templateArgumentDependentTemplateIndex(TypeId arg_link) const;

	CanonicalTemplateArgKind templateArgumentKind(TypeId arg_link) const;

	bool templateArgumentIsType(TypeId arg_link) const;

	TypeId templateArgumentNext(TypeId arg_link) const;

	void publishRecordLayout(CanonicalRecordLayout layout);

	void publishEnumLayout(CanonicalEnumLayout layout);

	bool hasRecordLayout(EntityId entity) const;

	bool hasEnumLayout(EntityId entity) const;

	CanonicalRecordLayout recordLayout(EntityId entity) const;

	void publishRecordProperties(TypeId type, CanonicalRecordFacts facts);

	bool hasRecordProperties(TypeId type) const;

	CanonicalRecordProperties recordProperties(TypeId type) const;

	// Per-member triviality and lifetime facts, keyed by the owning class TypeId
	// and dense declaration ordinal. Publishing the same facts again is
	// idempotent; conflicting facts or a count mismatch throw.
	void publishRecordMemberProperties(TypeId owner, std::span<const CanonicalRecordMemberFacts> facts);

	bool hasRecordMemberProperties(TypeId owner) const;

	size_t recordMemberPropertyCount(TypeId owner) const;

	CanonicalRecordMemberFacts recordMemberPropertiesAt(TypeId owner, size_t index) const;

	CanonicalEnumLayout enumLayout(EntityId entity) const;

	void publishRecordFieldSchema(TypeId owner, std::span<const CanonicalRecordMember> members, std::span<const CanonicalRecordBase> bases);

	void publishClassBaseSchema(TypeId class_type,
		std::span<const CanonicalClassBase> bases);

	bool hasClassBaseSchema(TypeId class_type) const;

	size_t classBaseCount(TypeId class_type) const;

	CanonicalClassBase classBaseAt(TypeId class_type, size_t index) const;

	// Finalized runtime virtual-base table for a completed class, keyed by the
	// owning class TypeId. Entries keep ABI order so the list index is the
	// virtual-base table index used by the runtime adjustment.
	void publishVirtualBaseSchema(TypeId class_type, std::span<const CanonicalVirtualBase> virtual_bases);

	bool hasVirtualBaseSchema(TypeId class_type) const;

	size_t virtualBaseCount(TypeId class_type) const;

	CanonicalVirtualBase virtualBaseAt(TypeId class_type, size_t index) const;

	// Query the ABI table index for one source/target class TypeId pair. Empty
	// means the target is not a published virtual base of the source.
	std::optional<uint32_t> findVirtualBaseIndex(TypeId class_type, TypeId base_type) const;

	void publishRecordSubobjectTypes(TypeId type, std::span<const TypeId> member_types);

	// Dense declaration ordinals share the class type-schema arenas with subobjects.
	// An empty slot preserves an ordinal that has no supported member-function signature.
	void publishMemberFunctionSignatures(TypeId type, std::span<const TypeId> signatures);
	bool hasMemberFunctionSignatures(TypeId type) const;
	size_t memberFunctionSignatureCount(TypeId type) const;
	TypeId memberFunctionSignatureAt(TypeId type, size_t ordinal) const;

	// Canonical member-function schema keyed by declaring class TypeId. Entries
	// carry lookup content (name or operator kind), signature identity, and
	// qualification flags so operator and conversion lookup can share one source.
	void publishMemberFunctionSchema(TypeId type, std::span<const CanonicalMemberFunctionSpec> functions);

	bool hasMemberFunctionSchema(TypeId type) const;

	size_t memberFunctionSchemaCount(TypeId type) const;

	CanonicalMemberFunction memberFunctionAt(TypeId type, size_t index) const;

	std::optional<size_t> tryFindMemberFunctionByOperator(TypeId type, uint8_t operator_kind) const;

	bool hasMemberFunctionName(TypeId type, std::string_view name) const;

	std::optional<uint16_t> tryFindMemberFunctionByNameAndSignature(TypeId type, std::string_view name, TypeId signature) const;

	bool hasRecordSubobjectTypes(TypeId type) const;

	size_t recordSubobjectMemberCount(TypeId type) const;

	TypeId recordSubobjectMemberAt(TypeId type, size_t index) const;

	bool hasRecordFieldSchema(TypeId owner) const;

	CanonicalRecordMember recordMemberAt(TypeId owner, size_t index) const;

	CanonicalRecordBase recordBaseAt(TypeId owner, size_t index) const;

	// Constructor schema for a completed class, keyed by canonical TypeId (Record
	// or TemplateSpecialization) so records and specializations share one lookup.
	// Parameter identity is canonical (TypeId).
	void publishRecordConstructors(TypeId type, std::span<const CanonicalRecordConstructorSpec> constructors);

	bool hasRecordConstructors(TypeId type) const;

	size_t recordConstructorCount(TypeId type) const;

	CanonicalRecordConstructor recordConstructorAt(TypeId type, size_t index) const;

	TypeId recordConstructorParameterAt(TypeId type, size_t constructor_index, size_t parameter_index) const;

	// Canonical expression exception facts keyed by ExprId. Facts are immutable;
	// republishing a conflicting value throws. A missing fact is Unknown.
	void publishExpressionExceptionFact(ExprId expression, CanonicalDefaultException exception);

	bool hasExpressionExceptionFact(ExprId expression) const;

	CanonicalDefaultException expressionExceptionFact(ExprId expression) const;

	// Publish nested type members (typedef / using / nested class targets) keyed by
	// EntityId. Identifier content is NameBytes; StringHandle is never stored.
	// Equal republish is idempotent; conflicting content throws. Layout is not
	// required — this schema is independent of CanonicalRecordMember field layout.
	void publishRecordNamedTypeMembers(EntityId entity,
		std::span<const CanonicalNamedTypeMemberSpec> members);

	bool hasRecordNamedTypeMembers(EntityId entity) const;

	std::optional<TypeId> tryLookupNamedTypeMember(EntityId entity, std::string_view name) const;

	// Collapse plain DependentName chains when every step is Record + published
	// named type-member. Miss / DependentTemplateMember / non-Record qualifier
	// leaves the tip unchanged. No StringHandle identity and no SymbolTable.
	TypeId tryResolveDependentTip(TypeId type);

	CanonicalValueBinding publishValue(TypeId value);
	std::optional<TypeId> resolveValue(CanonicalValueBinding binding) const;

	size_t size() const;

	CanonicalTypeArenaStats arenaStats() const;

private:
	struct AliasTemplateTarget {
		TypeId target;
		TemplateDeclId owner;
		TemplateVector<CanonicalTemplateArgKind, 4> parameter_kinds;
	};
	struct CanonicalRecordFieldSchemaHeader {
		TypeId type;
		uint32_t member_begin;
		uint32_t base_begin;
		uint16_t member_count;
		uint16_t base_count;
		friend bool operator==(CanonicalRecordFieldSchemaHeader,
			CanonicalRecordFieldSchemaHeader) = default;
	};
	static_assert(sizeof(CanonicalRecordFieldSchemaHeader) == 16);

	struct CanonicalClassBaseSchemaHeader {
		TypeId class_type;
		uint32_t base_begin;
		uint16_t base_count;
		friend bool operator==(CanonicalClassBaseSchemaHeader, CanonicalClassBaseSchemaHeader) = default;
	};
	static_assert(sizeof(CanonicalClassBaseSchemaHeader) == 12);

	struct CanonicalVirtualBaseSchemaHeader {
		TypeId class_type;
		uint32_t base_begin;
		uint16_t base_count;
		friend bool operator==(CanonicalVirtualBaseSchemaHeader, CanonicalVirtualBaseSchemaHeader) = default;
	};
	static_assert(sizeof(CanonicalVirtualBaseSchemaHeader) == 12);

	enum class CanonicalClassTypeSchemaKind : uint16_t { Subobjects, MemberFunctions };

	struct CanonicalClassTypeSchemaHeader {
		TypeId type;
		uint32_t member_begin;
		uint16_t member_count;
		CanonicalClassTypeSchemaKind kind;
		friend bool operator==(CanonicalClassTypeSchemaHeader, CanonicalClassTypeSchemaHeader) = default;
	};
	static_assert(sizeof(CanonicalClassTypeSchemaHeader) == 12);

	struct CanonicalNamedTypeMemberSchemaHeader {
		EntityId entity;
		uint32_t member_begin;
		uint16_t member_count;
		friend bool operator==(CanonicalNamedTypeMemberSchemaHeader, CanonicalNamedTypeMemberSchemaHeader) = default;
	};
	static_assert(sizeof(CanonicalNamedTypeMemberSchemaHeader) == 12);

	struct CanonicalMemberFunctionSchemaHeader {
		TypeId type;
		uint32_t function_begin;
		uint16_t function_count;
		friend bool operator==(CanonicalMemberFunctionSchemaHeader, CanonicalMemberFunctionSchemaHeader) = default;
	};
	static_assert(sizeof(CanonicalMemberFunctionSchemaHeader) == 12);

	struct CanonicalRecordConstructorSchemaHeader {
		TypeId type;
		uint32_t constructor_begin;
		uint32_t parameter_begin;
		uint16_t constructor_count;
		friend bool operator==(CanonicalRecordConstructorSchemaHeader, CanonicalRecordConstructorSchemaHeader) = default;
	};
	static_assert(sizeof(CanonicalRecordConstructorSchemaHeader) == 16);

	struct CanonicalRecordMemberPropertySchemaHeader {
		TypeId type;
		uint32_t member_begin;
		uint16_t member_count;
		friend bool operator==(CanonicalRecordMemberPropertySchemaHeader, CanonicalRecordMemberPropertySchemaHeader) = default;
	};
	static_assert(sizeof(CanonicalRecordMemberPropertySchemaHeader) == 12);

	struct TransactionMark {
		size_t node_count;
		size_t record_layout_count;
		size_t record_property_count;
		size_t enum_layout_count;
		size_t enum_layout_update_count;
		size_t record_field_schema_count;
		size_t record_member_count;
		size_t record_base_count;
		size_t class_base_schema_count;
		size_t class_base_count;
		size_t virtual_base_schema_count;
		size_t virtual_base_count;
		size_t class_type_schema_count;
		size_t class_type_schema_entry_count;
		size_t named_type_member_schema_count;
		size_t named_type_member_count;
		size_t record_constructor_schema_count;
		size_t record_constructor_count;
		size_t record_constructor_parameter_count;
		size_t expression_exception_fact_count;
		size_t member_function_schema_count;
		size_t member_function_count;
		size_t record_member_property_schema_count;
		size_t record_member_property_count;
	};

	struct CanonicalEnumLayoutUpdate {
		size_t index;
		CanonicalEnumLayout previous;
	};

	struct NodeHash {
		size_t operator()(CanonicalTypeNode node) const {
			const uint64_t key = static_cast<uint64_t>(node.child.value)
				| (static_cast<uint64_t>(node.kind) << 32)
				| (static_cast<uint64_t>(node.builtin) << 40)
				| (static_cast<uint64_t>(node.qualifiers) << 48)
				| (static_cast<uint64_t>(node.flags) << 56);
			const size_t first = std::hash<uint64_t>{}(key);
			const size_t second = std::hash<uint64_t>{}(node.array_extent);
			return first ^ (second + 0x9e3779b9u + (first << 6) + (first >> 2));
		}
	};

	static bool isReference(CanonicalTypeKind kind);

	static bool isValueKind(CanonicalTypeKind kind);
	static bool isInternalLink(CanonicalTypeKind kind);

	static bool isDependentQualifierKind(CanonicalTypeKind kind);

	static bool isDependentNameFamily(CanonicalTypeKind kind);

	// A concrete direct-alias argument must not still mention a template
	// parameter or a dependent name/member, and must not carry a dependent
	// template-template parameter. Wrappers, functions, member pointers, and
	// specialization argument links are walked iteratively; no parser or AST
	// state participates.
	bool isDependentAliasArgumentUnlocked(TypeId type) const;
	bool hasDependentTypeComponentsUnlocked(TypeId type, bool include_dependent_noexcept) const;

	// Every TemplateParameter / dependent template-template reference in `type`
	// that belongs to `env` must have an index below `argument_count`. This is
	// the explicit arity/shape gate that keeps substituteArgumentsUnlocked from
	// throwing on a short environment. Wrappers, functions, member pointers, and
	// specialization argument links are walked iteratively; no parser state.
	bool templateParameterReferencesCoveredUnlocked(TypeId type, TemplateDeclId env,
		size_t argument_count) const;

	// Non-type parameter references have no canonical identity distinct from an
	// opaque NTTP literal, so a target that mentions any non-type argument cannot
	// be proven free of an alias parameter reference.
	bool containsNonTypeTemplateArgUnlocked(TypeId type) const;

	// Concrete direct alias specializations redirect to the published target
	// pattern anywhere in the type graph: wrappers, function / member-pointer
	// shapes, specialization type arguments, and nested array / qualified /
	// pointer / reference nodes. Every rebuilt child passes through the redirect,
	// so nested aliases normalize as well. Mixed type / non-type /
	// template-template argument layouts are matched positionally against the
	// target's published parameter kinds, and template-template placeholders are
	// replaced by the concrete TemplateDeclId. An explicit worklist keeps
	// nested-alias depth off the native stack; the scope each expansion carries
	// records the declaration IDs currently being expanded, so direct and nested
	// declaration-ID cycles leave the alias boundary instead of looping.
	// Dependent arguments, kind or arity mismatches, unresolved non-type targets,
	// unpublished declarations, and cycles keep the alias boundary.
	enum class AliasExpansion : uint8_t { Concrete, DeductionPattern };
	TypeId resolveNestedAliasGraphUnlocked(TypeId type, AliasExpansion expansion);

	TypeId packIdentifierBytesUnlocked(std::string_view identifier);

	TypeId rebuildTemplateArgListUnlocked(std::span<const TypeId> arguments);

	TypeId rebuildMixedTemplateArgListUnlocked(std::span<const CanonicalTemplateArgument> arguments);

	TypeId substituteArgumentsUnlocked(TypeId type, TemplateDeclId env,
		std::span<const CanonicalTemplateArgument> args);

	static bool isMemberPointer(CanonicalTypeKind kind);

	TypeId classOwnerUnlocked(TypeId owner) const;

	TypeId arrayUnlocked(TypeId element, uint64_t extent, CanonicalTypeNodeFlags flags);

	CanonicalTypeNode nodeUnlocked(TypeId id) const;

	TypeId internUnlocked(CanonicalTypeNode node);

	template<typename Layout>
	void publishLayoutUnlocked(
		ChunkedVector<Layout, 16>& layouts,
		size_t& live_count,
		std::unordered_map<uint32_t, size_t>& ids,
		Layout layout,
		const char* conflict_message) {
		const auto existing = ids.find(layout.entity.value);
		if (existing != ids.end()) {
			if (layouts[existing->second] != layout) {
				throw InternalError(conflict_message);
			}
			return;
		}
		const size_t index = live_count;
		if (index == layouts.size()) {
			layouts.push_back(layout);
		} else {
			layouts[index] = layout;
		}
		try {
			ids.emplace(layout.entity.value, index);
		} catch (...) {
			throw;
		}
		++live_count;
	}

	template<typename Entry, uint32_t ChunkSize>
	void appendSchemaEntryUnlocked(ChunkedVector<Entry, ChunkSize>& entries, size_t& live_count,
		Entry entry) {
		if (live_count == entries.size()) {
			entries.push_back(entry);
		} else {
			entries[live_count] = entry;
		}
		++live_count;
	}

	void validateRecordMemberUnlocked(const CanonicalRecordMember& member) const;

	void validateRecordBaseUnlocked(const CanonicalRecordBase& base) const;

	CanonicalRecordFieldSchemaHeader fieldSchemaHeaderUnlocked(TypeId owner) const {
		const auto found = record_field_schema_ids_.find(owner.value);
		if (!owner || found == record_field_schema_ids_.end()) {
			throw InternalError("canonical type: record has no field schema");
		}
		return record_field_schema_headers_[found->second];
	}

	CanonicalRecordConstructorSchemaHeader recordConstructorSchemaHeaderUnlocked(TypeId type) const {
		const auto found = record_constructor_schema_ids_.find(type.value);
		if (!type || found == record_constructor_schema_ids_.end()) {
			throw InternalError("canonical type: type has no constructor schema");
		}
		return record_constructor_schema_headers_[found->second];
	}

	CanonicalClassBaseSchemaHeader classBaseSchemaHeaderUnlocked(TypeId class_type) const {
		const auto found = class_base_schema_ids_.find(class_type.value);
		if (!class_type || found == class_base_schema_ids_.end()) {
			throw InternalError("canonical type: class has no base schema");
		}
		return class_base_schema_headers_[found->second];
	}

	CanonicalVirtualBaseSchemaHeader virtualBaseSchemaHeaderUnlocked(TypeId class_type) const {
		const auto found = virtual_base_schema_ids_.find(class_type.value);
		if (!class_type || found == virtual_base_schema_ids_.end()) {
			throw InternalError("canonical type: class has no virtual base schema");
		}
		return virtual_base_schema_headers_[found->second];
	}

	static uint64_t classTypeSchemaKey(TypeId type, CanonicalClassTypeSchemaKind kind) {
		return static_cast<uint64_t>(type.value) | (static_cast<uint64_t>(kind) << 32);
	}

	void publishClassTypeSchemaUnlocked(TypeId type, std::span<const TypeId> entries, CanonicalClassTypeSchemaKind kind);

	CanonicalClassTypeSchemaHeader classTypeSchemaHeaderUnlocked(TypeId type, CanonicalClassTypeSchemaKind kind) const {
		const auto found = class_type_schema_ids_.find(classTypeSchemaKey(type, kind));
		if (!type || found == class_type_schema_ids_.end()) throw InternalError("canonical type: class has no requested type schema");
		return class_type_schema_headers_[found->second];
	}

	CanonicalClassTypeSchemaHeader recordSubobjectTypeSchemaHeaderUnlocked(TypeId type) const {
		return classTypeSchemaHeaderUnlocked(type, CanonicalClassTypeSchemaKind::Subobjects);
	}

	bool nameBytesEqualUnlocked(TypeId name_link, std::string_view identifier) const;

	std::optional<TypeId> tryLookupNamedTypeMemberUnlocked(EntityId entity,
		std::string_view name) const;

	// Shared implementation behind resolveMemberAliasTarget and
	// resolveMemberAliasUse. The caller holds mutex_.
	std::optional<TypeId> resolveMemberAliasTargetUnlocked(TemplateDeclId member,
		TypeId owner_specialization, std::span<const TypeId> alias_args);

	// Read the declaration identity a DependentMemberAlias carries and redirect
	// through resolveMemberAliasTargetUnlocked. The caller holds mutex_.
	std::optional<TypeId> resolveMemberAliasUseUnlocked(TypeId use);

	TypeId tryResolveDependentTipUnlocked(TypeId type);

	uint64_t usedBytesUnlocked() const;

	uint64_t reservedBytesUnlocked() const;

	void noteArenaBytes();

	void checkTransactionThread() const;
	void validateTransactionCompletion(size_t depth) const;
	void validateTransactionDepthUnlocked(size_t depth) const;

	size_t beginTransaction();

	void finishTransaction(size_t depth, bool commit);

	void appendNodeTraceFields(StringBuilder& shape, CanonicalTypeNode node, uint64_t extent) const;

	void appendTypeIdTrace(StringBuilder& shape, TypeId id) const;

	void appendDependentNameFamilyTrace(StringBuilder& shape, CanonicalTypeNode node) const;

	void appendNodeTrace(StringBuilder& shape, CanonicalTypeNode node) const;

	void traceRequestUnlocked(CanonicalTypeNode node) const;

	// The shallow architectural corpus measures records into 64-slot chunks
	// (1,024 node bytes). Deep-nesting probes deliberately spill.
	static constexpr uint32_t kChunkSize = 64;
	size_t live_count_ = 0;
	size_t live_record_layout_count_ = 0;
	size_t live_record_property_count_ = 0;
	size_t live_enum_layout_count_ = 0;
	size_t live_record_field_schema_count_ = 0;
	size_t live_record_member_count_ = 0;
	size_t live_record_base_count_ = 0;
	size_t live_class_base_schema_count_ = 0;
	size_t live_class_base_count_ = 0;
	size_t live_virtual_base_schema_count_ = 0;
	size_t live_virtual_base_count_ = 0;
	size_t live_class_type_schema_count_ = 0;
	size_t live_class_type_schema_entry_count_ = 0;
	size_t live_named_type_member_schema_count_ = 0;
	size_t live_named_type_member_count_ = 0;
	size_t live_record_constructor_schema_count_ = 0;
	size_t live_record_constructor_count_ = 0;
	size_t live_record_constructor_parameter_count_ = 0;
	size_t live_expression_exception_fact_count_ = 0;
	size_t live_member_function_schema_count_ = 0;
	size_t live_member_function_count_ = 0;
	size_t live_record_member_property_schema_count_ = 0;
	size_t live_record_member_property_count_ = 0;
	SemanticArenaAccounting* accounting_ = nullptr;
	// Adjacent published slots share a generation until rollback cuts the range.
	struct ValueRange {
		uint32_t last;
		uint32_t generation;
	};
	std::vector<ValueRange> value_ranges_;
	bool value_range_sealed_ = false;
	std::vector<TransactionMark> transaction_marks_;
	std::vector<CanonicalEnumLayoutUpdate> enum_layout_update_history_;
	std::thread::id transaction_owner_;
	mutable std::mutex mutex_;
	ChunkedVector<CanonicalTypeNode, kChunkSize> nodes_;
	std::unordered_map<CanonicalTypeNode, TypeId, NodeHash> ids_;
	std::unordered_map<uint32_t, AliasTemplateTarget> alias_template_targets_;
	// Layout samples use 16 slots (384 record bytes / 256 enum bytes per chunk)
	// until a production corpus provides a larger measured complete-layout peak.
	ChunkedVector<CanonicalRecordLayout, 16> record_layouts_;
	// Property samples use 16 records per chunk until class-trait corpora measure
	// a larger production peak.
	ChunkedVector<CanonicalRecordProperties, 16> record_properties_;
	ChunkedVector<CanonicalEnumLayout, 16> enum_layouts_;
	std::unordered_map<uint32_t, size_t> record_layout_ids_;
	std::unordered_map<uint32_t, size_t> record_property_ids_;
	std::unordered_map<uint32_t, size_t> enum_layout_ids_;
	// Field-schema samples: 16 headers, 32 members, 16 bases per chunk until a
	// production corpus measures a larger peak.
	ChunkedVector<CanonicalRecordFieldSchemaHeader, 16> record_field_schema_headers_;
	ChunkedVector<CanonicalRecordMember, 32> record_members_;
	ChunkedVector<CanonicalRecordBase, 16> record_bases_;
	std::unordered_map<uint32_t, size_t> record_field_schema_ids_;
	// Class inheritance graph samples: 16 headers / 16 edges per chunk.
	ChunkedVector<CanonicalClassBaseSchemaHeader, 16> class_base_schema_headers_;
	ChunkedVector<CanonicalClassBase, 16> class_bases_;
	std::unordered_map<uint32_t, size_t> class_base_schema_ids_;
	// Virtual-base ABI facts: 16 headers / 16 ordered entries per chunk.
	ChunkedVector<CanonicalVirtualBaseSchemaHeader, 16> virtual_base_schema_headers_;
	ChunkedVector<CanonicalVirtualBase, 16> virtual_bases_;
	std::unordered_map<uint32_t, size_t> virtual_base_schema_ids_;
	// Five member-pointer TUs contain 27 class headers / 140 ordinal slots. Reuse
	// the subobject arena's 16-header / 32-TypeId chunks for both schema kinds.
	ChunkedVector<CanonicalClassTypeSchemaHeader, 16> class_type_schema_headers_;
	ChunkedVector<TypeId, 32> class_type_schema_types_;
	std::unordered_map<uint64_t, size_t> class_type_schema_ids_;
	// Named type-member schema samples: 16 headers / 32 members per chunk until a
	// production nested-type corpus measures a larger peak.
	ChunkedVector<CanonicalNamedTypeMemberSchemaHeader, 16> named_type_member_schema_headers_;
	ChunkedVector<CanonicalNamedTypeMember, 32> named_type_members_;
	std::unordered_map<uint32_t, size_t> named_type_member_schema_ids_;
	// Constructor schema samples: 16 headers, 16 constructors, 32 parameters per
	// chunk until a production corpus measures a larger peak.
	ChunkedVector<CanonicalRecordConstructorSchemaHeader, 16> record_constructor_schema_headers_;
	ChunkedVector<CanonicalRecordConstructor, 16> record_constructors_;
	ChunkedVector<TypeId, 32> record_constructor_parameters_;
	std::unordered_map<uint32_t, size_t> record_constructor_schema_ids_;
	// Expression exception facts are sparse and keyed by ExprId; 16 entries per
	// chunk keeps small trait queries cheap while allowing growth.
	ChunkedVector<CanonicalExpressionExceptionFact, 16> expression_exception_facts_;
	std::unordered_map<uint32_t, size_t> expression_exception_fact_ids_;
	// Member-function schema samples: 16 headers / 32 entries per chunk.
	ChunkedVector<CanonicalMemberFunctionSchemaHeader, 16> member_function_schema_headers_;
	ChunkedVector<CanonicalMemberFunction, 32> member_functions_;
	std::unordered_map<uint32_t, size_t> member_function_schema_ids_;
	// Per-member lifetime facts: 16 headers / 32 entries per chunk until a
	// production record-property corpus measures a larger peak.
	ChunkedVector<CanonicalRecordMemberPropertySchemaHeader, 16> record_member_property_schema_headers_;
	ChunkedVector<CanonicalRecordMemberFacts, 32> record_member_properties_;
	std::unordered_map<uint32_t, size_t> record_member_property_schema_ids_;
};

// Classify a canonical type as a data-member pointer after stripping top-level
// cv qualifiers, independent of the flat compatibility projection.
inline bool isCanonicalMemberObjectPointerType(const CanonicalTypeTable& table, TypeId type_id) {
	if (!type_id) {
		return false;
	}
	return table.node(table.withoutTopLevelQualifiers(type_id)).kind == CanonicalTypeKind::MemberObjectPointer;
}

// Owner-shape half of the class-specialization selection gate. A plain
// specialization is comparable only with another plain one and a member
// specialization only with another member specialization; incomparable shapes
// and unpublishable sides leave the flat registry match authoritative. Kept
// here so the comparison is a context-owned, natively testable decision rather
// than an inline branch in the parser wrapper, and no spelling, generated name,
// AST address or flattened projection can enter it.
inline bool canonicalSpecializationOwnerShapeAllows(CanonicalTypeTable& table, TypeId request_key, TypeId declaration_key) {
	if (!request_key || !declaration_key) {
		return true;
	}
	const CanonicalTypeKind request_kind = table.node(request_key).kind;
	const CanonicalTypeKind declaration_kind = table.node(declaration_key).kind;
	if (request_kind != declaration_kind || request_kind != CanonicalTypeKind::TemplateSpecialization) {
		return true;
	}
	const bool request_has_owner = static_cast<bool>(table.templateSpecializationOwner(request_key));
	const bool declaration_has_owner = static_cast<bool>(table.templateSpecializationOwner(declaration_key));
	if (request_has_owner != declaration_has_owner) {
		return true;
	}
	return canonicalSpecializationSelectionAllowed(request_key, declaration_key);
}

// Checkpoints publish only when the surrounding transaction commits. Nested
// commit preserves the outer checkpoint; outer rollback discards both scopes.
// IDs from a discarded probe must not escape it, as with declaration IDs.
class CanonicalTypeTransaction {
public:
	explicit CanonicalTypeTransaction(CanonicalTypeTable& table)
		: table_(table), depth_(table.beginTransaction()) {}
	~CanonicalTypeTransaction() {
		if (depth_ != 0) {
			table_.finishTransaction(depth_, false);
		}
	}
	CanonicalTypeTransaction(const CanonicalTypeTransaction&) = delete;
	CanonicalTypeTransaction& operator=(const CanonicalTypeTransaction&) = delete;
	void commit();
	void rollback();
	void validateCompletion() const;
private:
	CanonicalTypeTable& table_;
	size_t depth_;
};

static_assert(sizeof(CanonicalTypeTransaction) == 2 * sizeof(void*));
