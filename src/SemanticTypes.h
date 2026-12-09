#pragma once
#include "AstNodeTypes_TypeSystem.h"
#include "ChunkedAnyVector.h"
#include "FrontendIds.h"
#include "IRTypes_Registers.h"
#include "InlineVector.h"
#include "TemplateTypes.h"
#include <functional>
#include <limits>
#include <unordered_map>

class ConstructorDeclarationNode;
class FunctionDeclarationNode;
class SemanticArenaAccounting;

// --- Standard conversion kinds (C++20 [conv]) ---

enum class StandardConversionKind : uint8_t {
	None,						 // No conversion / identity (used as sentinel in ConversionPlan)
	LValueToRValue,
	ArrayToPointer,
	FunctionToPointer,
	PointerConversion,
	IntegralPromotion,
	FloatingPromotion,
	IntegralConversion,
	FloatingConversion,
	FloatingIntegralConversion,
	BooleanConversion,
	QualificationAdjustment,
	DerivedToBase,
	UserDefined,
	TemporaryMaterialization
};

// --- Canonical type identity (interned handle) ---

// --- Cast-info side-table index ---

struct CastInfoIndex {
	uint16_t value = 0;
	explicit constexpr operator bool() const { return value != 0; }
	friend constexpr bool operator==(CastInfoIndex, CastInfoIndex) = default;
};

// --- Semantic slot flags (orthogonal boolean facts) ---

enum class SemanticSlotFlags : uint8_t {
	None = 0,
	IsDependent = 1 << 0,
	IsConstantEvaluated = 1 << 1,
	IsOverloadSet = 1 << 2,
};

inline SemanticSlotFlags operator|(SemanticSlotFlags a, SemanticSlotFlags b) {
	return static_cast<SemanticSlotFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}
inline SemanticSlotFlags operator&(SemanticSlotFlags a, SemanticSlotFlags b) {
	return static_cast<SemanticSlotFlags>(static_cast<uint8_t>(a) & static_cast<uint8_t>(b));
}
inline bool hasFlag(SemanticSlotFlags flags, SemanticSlotFlags flag) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(flag)) != 0;
}

// --- Packed semantic slot stored on expression nodes ---
// Target: ~8 bytes. Compact handle layer into interning tables.

struct SemanticSlot {
	CanonicalTypeId type_id{};									// 4 bytes
	CastInfoIndex cast_info_index{};								 // 2 bytes
	ValueCategory value_category = ValueCategory::PRValue;		   // 1 byte
	SemanticSlotFlags flags = SemanticSlotFlags::None;			   // 1 byte
	// Legacy pointer-keyed bridge to a stable semantic expression result.
	ExprId expression_result_id{};								   // 4 bytes
	// Total: 12 bytes

	bool has_cast() const { return static_cast<bool>(cast_info_index); }
	bool has_type() const { return static_cast<bool>(type_id); }
	bool is_empty() const { return !has_type() && !has_cast(); }
};

static_assert(sizeof(SemanticSlot) == 12, "SemanticSlot must be exactly 12 bytes");

// --- Implicit cast info (stored in side table, indexed by CastInfoIndex) ---

struct ImplicitCastInfo {
	CanonicalTypeId source_type_id;
	CanonicalTypeId target_type_id;
	StandardConversionKind cast_kind;
	ValueCategory value_category_after = ValueCategory::PRValue;
	const ConstructorDeclarationNode* selected_constructor = nullptr;
	// A conversion operator returning a class may be followed by a derived-to-base
	// value tail. Sema selects the target base copy/move constructor here so
	// lowering can materialize the base object instead of copying raw bytes.
	const ConstructorDeclarationNode* trailing_constructor = nullptr;
	// For UserDefined struct-to-X conversions (e.g. operator T*()): the
	// conversion operator selected by sema. Codegen consumes this directly
	// rather than re-running conversion-operator lookup.
	const FunctionDeclarationNode* selected_conversion_function = nullptr;
	// A conversion function may return a type that then undergoes a standard
	// conversion to the destination (for example, operator int() to float).
	StandardConversionKind trailing_standard_conversion = StandardConversionKind::None;
};

// --- Canonical type descriptor (stored in TypeContext, indexed by CanonicalTypeId) ---

enum class CanonicalTypeFlags : uint8_t {
	None = 0,
	IsPackExpansion = 1 << 0,
	IsFunctionType = 1 << 1,
	// structural_type_id was imported from the flat pointer/array projection.
	// Materialization keeps using that projection. Non-projectable structural
	// ids do not set this flag.
	PublishedPointerArray = 1 << 2,
	// The descriptor's category is the member-pointer kind itself rather than
	// the pointee category plus one pointer level of its flat projection. A
	// standard-conversion endpoint records this so lowering converts the
	// member-pointer value, never its pointee.
	MemberPointerValue = 1 << 3,
};

inline CanonicalTypeFlags operator|(CanonicalTypeFlags a, CanonicalTypeFlags b) {
	return static_cast<CanonicalTypeFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}
inline bool hasFlag(CanonicalTypeFlags flags, CanonicalTypeFlags flag) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(flag)) != 0;
}
inline CanonicalTypeFlags clearFlag(CanonicalTypeFlags flags, CanonicalTypeFlags flag) {
	return static_cast<CanonicalTypeFlags>(static_cast<uint8_t>(flags) & ~static_cast<uint8_t>(flag));
}

struct CanonicalTypeDesc {
	TypeIndex type_index{};
	CVQualifier base_cv = CVQualifier::None;
	ReferenceQualifier ref_qualifier = ReferenceQualifier::None;
	TemplateVector<PointerLevel, 4> pointer_levels;
	TemplateVector<size_t, 4> array_dimensions;
	// Compatibility projection for an unknown outer array bound (for example
	// T (*)[][N]). The structural TypeId remains authoritative when present.
	bool has_unsized_outer_array_dimension = false;
	// C++20 [dcl.ptr]/1: true when the array dimensions bind inside the
	// declarator's pointer levels (T (*p)[N] is "pointer to array of N T"),
	// as opposed to an array of pointers (T* p[N]).
	bool pointee_array_declarator = false;
	CanonicalTypeFlags flags = CanonicalTypeFlags::None;
	// Authoritative identity when the canonical importer supports this type.
	// Flat fields remain a compatibility projection for unmigrated consumers;
	// zero marks a type that still uses the legacy-only representation.
	TypeId structural_type_id{};
	std::optional<FunctionSignature> function_signature;

	bool operator==(const CanonicalTypeDesc& other) const;

	TypeCategory category() const {
		return type_index.category();
	}
};

// Codegen-facing shape of a single pointer whose immediate pointee is an array
// (C++20 [dcl.ptr]/1), for example T(*)[2][4] or T(*)[][N]. It is resolved from
// the descriptor's published structural TypeId. known_dimensions is
// outermost-first and excludes an unknown outer bound, which is reported by
// has_unsized_outer_array_dimension.
struct PointerToArrayShape {
	bool is_pointer_to_array = false;
	bool has_unsized_outer_array_dimension = false;
	std::vector<size_t> known_dimensions;
};

// --- Hash specialisation for CanonicalTypeDesc (enables O(1) TypeContext::intern) ---

namespace std {
template <>
struct hash<CanonicalTypeDesc> {
	size_t operator()(const CanonicalTypeDesc& d) const noexcept {
		// Simple hash combiner: h = h * 31 + value
		auto combine = [](size_t h, size_t v) -> size_t {
			return h * 31u + v;
		};
		size_t h = 0;
		if (d.structural_type_id) {
			h = combine(h, 0x3A);
			h = combine(h, d.structural_type_id.value);
			return h;
		}
		h = combine(h, static_cast<size_t>(d.type_index.category()));
		h = combine(h, d.type_index.index());
		h = combine(h, static_cast<size_t>(d.base_cv));
		h = combine(h, static_cast<size_t>(d.ref_qualifier));
		h = combine(h, d.pointer_levels.size());
		for (const auto& pl : d.pointer_levels)
			h = combine(h, static_cast<size_t>(pl.cv_qualifier));
		h = combine(h, d.array_dimensions.size());
		for (size_t dim : d.array_dimensions)
			h = combine(h, dim);
		h = combine(h, static_cast<size_t>(d.has_unsized_outer_array_dimension));
		h = combine(h, static_cast<size_t>(d.pointee_array_declarator));
		h = combine(h, static_cast<size_t>(d.flags));
		if (d.function_signature) {
			h = combine(
				h,
				FlashCpp::hashFunctionSignatureIdentity(*d.function_signature));
		}
		return h;
	}
};
} // namespace std

// --- Type interning context ---

class TypeContext {
public:
	CanonicalTypeId intern(const CanonicalTypeDesc& desc);
	const CanonicalTypeDesc& get(CanonicalTypeId id) const;
	// Non-asserting lookup for ids that may be stale after template replay or
	// speculative parsing.
	const CanonicalTypeDesc* find(CanonicalTypeId id) const {
		if (!id || id.value > types_.size()) {
			return nullptr;
		}
		return &types_[id.value - 1];
	}
	size_t size() const { return types_.size(); }

private:
	// 0-based storage; CanonicalTypeId value 0 is reserved as invalid sentinel.
	// A pinned chunked arena keeps element addresses stable across interning, so
	// a CanonicalTypeDesc reference returned by get() stays valid while later
	// descriptors are added.
	static constexpr uint32_t kDescriptorChunkSize = 1024;
	ChunkedVector<CanonicalTypeDesc, kDescriptorChunkSize> types_;
	std::unordered_map<CanonicalTypeDesc, CanonicalTypeId> index_;  // O(1) dedup map
	// Semantic arena accounting, bound lazily to the active FrontendContext on
	// the first intern so every intern keeps the Descriptors component current.
	SemanticArenaAccounting* arena_accounting_ = nullptr;
};

// --- Semantic expression info (returned from expression normalization) ---

enum class SemanticExprFlags : uint8_t {
	None = 0,
	IsDependent = 1 << 0,
	IsConstantEvaluated = 1 << 1,
	IsOverloadSet = 1 << 2,
	IsOperatorResultPublished = 1 << 3,
	IsResultPublished = 1 << 4,
	IsInitializerConstructorPublished = 1 << 5,
	IsAddressabilityPublished = 1 << 6,
	IsThrowOperandPublished = 1 << 7,
};

inline SemanticExprFlags operator|(SemanticExprFlags a, SemanticExprFlags b) {
	return static_cast<SemanticExprFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

inline bool hasFlag(SemanticExprFlags flags, SemanticExprFlags flag) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(flag)) != 0;
}

inline SemanticExprFlags clearFlag(SemanticExprFlags flags, SemanticExprFlags flag) {
	return static_cast<SemanticExprFlags>(static_cast<uint8_t>(flags) & ~static_cast<uint8_t>(flag));
}

// Named storage designated by an expression. `storage_name` is the lowering
// designator (mangled/qualified symbol), not a declaration or type identity.
// Absence means sema published no addressability fact; consumers must fail
// closed instead of inferring one from syntax.
struct SemanticAddressability {
	enum class Kind : uint8_t {
		None = 0,
		NamespaceGlobal,
		StaticDataMember,
		FunctionLocalStatic,
	};

	Kind kind = Kind::None;
	StringHandle storage_name{};
};

struct SemanticExprInfo {
	CanonicalTypeId type_id{};
	// value_category is the category after conversion as a call argument;
	// source_value_category is the expression's own category and is never
	// rewritten by an argument conversion.
	ValueCategory value_category = ValueCategory::PRValue;
	ValueCategory source_value_category = ValueCategory::PRValue;
	SemanticExprFlags flags = SemanticExprFlags::None;
	CastInfoIndex cast_info_index{};
	// The selected same-type copy/move constructor for a non-prvalue
	// initializer, kept separate from the expression's own cast so publishing a
	// constructor choice cannot change the expression's conversion semantics.
	CastInfoIndex initializer_constructor_cast_info_index{};
	SemanticAddressability addressability;
	// Canonical identity of a throw operand's own type. It survives an
	// enumerator lowering as its underlying integer; the flag is the authority.
	TypeId throw_operand_type_id{};
};

// Grammar facts for a binary expression, distinct from its result type. Each
// field is a type the C++20 grammar distinguishes; none is a candidate for
// another:
// - operand_common_type: [expr.arith.conv] operation type, or the promoted LHS
//   result type for [expr.shift].
// - rhs_conversion_type: [expr.shift] promotes the RHS independently, so it is
//   not the operation type.
// - compound_back_conversion_type: [expr.ass]/7 converts the operation result
//   back to E1's type, which is not the operation type.
// [expr.comma], the logical operators, and the comparison/spaceship result
// rules publish no operand facts.
struct SemanticBinaryOperationFacts {
	CanonicalTypeId operand_common_type{};
	CanonicalTypeId rhs_conversion_type{};
	CanonicalTypeId compound_back_conversion_type{};
};

// Stable, context-owned semantic expression results. ExprId values remain
// valid for the FrontendContext lifetime; the legacy pointer-keyed slot only
// bridges a syntax handle to one of these IDs.
class SemanticExpressionResults {
public:
	static constexpr uint32_t kResultChunkSize = 256;

	ExprId publish(const SemanticExprInfo& info) {
		if (results_.size() == std::numeric_limits<uint32_t>::max()) {
			throw InternalError("semantic expression result: ExprId overflow");
		}
		results_.push_back(info);
		return ExprId{static_cast<uint32_t>(results_.size())};
	}

	const SemanticExprInfo& get(ExprId id) const {
		if (!id || id.value > results_.size()) {
			throw InternalError("semantic expression result: invalid ExprId");
		}
		return results_[id.value - 1u];
	}

	SemanticExprInfo& getMutable(ExprId id) {
		if (!id || id.value > results_.size()) {
			throw InternalError("semantic expression result: invalid ExprId");
		}
		return results_[id.value - 1u];
	}

	const SemanticExprInfo* find(ExprId id) const {
		if (!id || id.value > results_.size()) {
			return nullptr;
		}
		return &results_[id.value - 1u];
	}

	SemanticExprInfo* findMutable(ExprId id) {
		if (!id || id.value > results_.size()) {
			return nullptr;
		}
		return &results_[id.value - 1u];
	}

	size_t size() const { return results_.size(); }

private:
	ChunkedVector<SemanticExprInfo, kResultChunkSize> results_;
};

// One facts record per published expression ExprId, allocated on first use.
class SemanticBinaryOperationFactsTable {
public:
	SemanticBinaryOperationFacts& getOrCreate(ExprId id) {
		if (!id) {
			throw InternalError("semantic binary operation facts: invalid ExprId");
		}
		return facts_[id.value];
	}

	const SemanticBinaryOperationFacts* find(ExprId id) const {
		if (!id) {
			return nullptr;
		}
		const auto it = facts_.find(id.value);
		if (it == facts_.end() || !it->second.operand_common_type) {
			return nullptr;
		}
		return &it->second;
	}

	void erase(ExprId id) {
		if (id) {
			facts_.erase(id.value);
		}
	}

	// Rollback also has to drop facts whose ExprId already exceeds the published
	// count; those come from stale holders that outlived an earlier rollback.
	void eraseAfter(ExprId mark) {
		for (auto it = facts_.begin(); it != facts_.end();) {
			if (it->first > mark.value) {
				it = facts_.erase(it);
			} else {
				++it;
			}
		}
	}

	size_t size() const { return facts_.size(); }

private:
	// ExprId is global across all semantic expression results, so binary facts
	// are sparse rather than dense by construction. A map avoids allocating a
	// dense vector over every unrelated expression's ID; the value is trivially
	// copyable and nodes are stable across growth.
	std::unordered_map<uint32_t, SemanticBinaryOperationFacts> facts_;
};

// --- Conversion context (what kind of conversion site) ---

enum class ConversionContext : uint8_t {
	None,
	FunctionArgument,
	Return,
	Initialization,
	Assignment,
	Condition,
	BinaryArithmetic,
	Comparison,
	Ternary,
	ReferenceBinding
};

// --- Conversion plan flags ---

enum class ConversionPlanFlags : uint8_t {
	None = 0,
	IsValid = 1 << 0,
	IsUserDefined = 1 << 1,
	BindsReferenceDirectly = 1 << 2,
	MaterializesTemporary = 1 << 3,
};

inline ConversionPlanFlags operator|(ConversionPlanFlags a, ConversionPlanFlags b) {
	return static_cast<ConversionPlanFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}
inline bool hasFlag(ConversionPlanFlags flags, ConversionPlanFlags flag) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(flag)) != 0;
}

struct CallArgReferenceBindingInfo {
	CanonicalTypeId parameter_type_id{};
	CastInfoIndex pre_bind_cast_info_index{};
	ConversionPlanFlags flags = ConversionPlanFlags::None;

	bool is_valid() const { return hasFlag(flags, ConversionPlanFlags::IsValid); }
	bool binds_directly() const { return hasFlag(flags, ConversionPlanFlags::BindsReferenceDirectly); }
	bool materializes_temporary() const { return hasFlag(flags, ConversionPlanFlags::MaterializesTemporary); }
	bool has_pre_bind_cast() const { return static_cast<bool>(pre_bind_cast_info_index); }
};

// --- Conversion step (one step in a conversion sequence) ---

struct ConversionStep {
	StandardConversionKind kind;
	CanonicalTypeId target_type_id{};
};

// --- Semantic context (carried through the pass) ---

enum class UserDefinedConversionPolicy : uint8_t {
	Disallow,
	Allow,
};

enum class ConversionFunctionContext : uint8_t { Implicit, Explicit };
enum class FunctionTemplateInstantiation : uint8_t { SignatureOnly, Definition };

enum class SemanticContextFlags : uint8_t {
	None = 0,
	InConstantEvaluatedContext = 1 << 0,
	InsideTemplateDefinition = 1 << 1,
	InsideInstantiatedTemplate = 1 << 2,
	UnevaluatedOperand = 1 << 3,
};

inline SemanticContextFlags operator|(SemanticContextFlags a, SemanticContextFlags b) {
	return static_cast<SemanticContextFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}
inline bool hasFlag(SemanticContextFlags flags, SemanticContextFlags flag) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(flag)) != 0;
}

struct SemanticContext {
	std::optional<CanonicalTypeId> expected_type_id;
	std::optional<CanonicalTypeId> current_function_return_type_id;
	ConversionContext conversion_context = ConversionContext::None;
	SemanticContextFlags flags = SemanticContextFlags::None;
	UserDefinedConversionPolicy user_defined_conversion_policy = UserDefinedConversionPolicy::Allow;
};

// --- Rewrite disposition (did the pass change anything?) ---

enum class RewriteDisposition : uint8_t {
	Unchanged,
	StructurallyChanged,
};

// --- Semantic pass statistics ---

struct SemanticPassStats {
	size_t total_roots = 0;
	size_t roots_visited = 0;
	size_t expressions_visited = 0;
	size_t statements_visited = 0;
	size_t slots_filled = 0;
	size_t structural_rewrites = 0;
	size_t cast_infos_allocated = 0;
	size_t canonical_types_interned = 0;
	size_t op_calls_resolved = 0;  // callable-object operator() calls pre-resolved by sema
	size_t direct_call_unresolved_after_lookup = 0;  // lookup set empty and member-context recovery failed
	size_t direct_call_unresolved_after_overload = 0; // lookup set non-empty but no viable/identity candidate resolved
};
