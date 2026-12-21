#pragma once
#include "AstNodeTypes_TypeSystem.h"
#include "ChunkedAnyVector.h"
#include "FrontendIds.h"
#include "IRTypes_Registers.h"
#include "InlineVector.h"
#include "SourceLocation.h"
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

// --- Transient projection of one pinned SemanticExprInfo record ---
// A SemanticSlot is never stored: it is the type/cast/category view of an
// arena record, paired with the record's own ExprId. The expression-result
// arena is the sole authority; no semantic state is keyed by node address.
// 4 + 2 + 1 bytes, one alignment byte, then the 4-byte ExprId handle.

struct SemanticSlot {
	CanonicalTypeId type_id{};									// 4 bytes
	CastInfoIndex cast_info_index{};								 // 2 bytes
	ValueCategory value_category = ValueCategory::PRValue;		   // 1 byte
	// Handle of the arena record this projection was read from.
	ExprId expression_result_id{};								   // 4 bytes
	// Total: 12 bytes

	bool has_cast() const { return static_cast<bool>(cast_info_index); }
	bool has_type() const { return static_cast<bool>(type_id); }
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

// --- Sema-owned same-type constructor-selection fact ---
// The winner pointer is an emission handle only. Identity is the ExprId key plus
// the owner/type IDs; no table is keyed by that pointer. Nothing here re-runs
// selection: the fact records the choice sema already made.
enum class ConstructorSelectionBinding : uint8_t {
	None,
	LValueReference,
	ConstLValueReference,
	RValueReference,
	ByValue,
	DerivedToBaseReference
};

enum class ConstructorSelectionWinnerFlags : uint8_t {
	None = 0,
	WinnerIsDeleted = 1 << 0,
	WinnerIsNonPublic = 1 << 1,
	WinnerIsImplicit = 1 << 2,
	WinnerIsDefaulted = 1 << 3,
	WinnerIsTemplate = 1 << 4,
	WinnerIsInherited = 1 << 5,
	WinnerIsConversionRoute = 1 << 6,
};

inline ConstructorSelectionWinnerFlags operator|(ConstructorSelectionWinnerFlags a, ConstructorSelectionWinnerFlags b) {
	return static_cast<ConstructorSelectionWinnerFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

inline bool hasFlag(ConstructorSelectionWinnerFlags flags, ConstructorSelectionWinnerFlags flag) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(flag)) != 0;
}

inline ConstructorSelectionWinnerFlags clearFlag(ConstructorSelectionWinnerFlags flags, ConstructorSelectionWinnerFlags flag) {
	return static_cast<ConstructorSelectionWinnerFlags>(static_cast<uint8_t>(flags) & ~static_cast<uint8_t>(flag));
}

// Reference-specific implicit conversion sequence. The rank byte mirrors
// ConversionRank (declared by OverloadResolution.h) to keep this header free of
// that dependency and the ICS at 8 bytes.
struct ConstructorSelectionIcs {
	static constexpr uint8_t kNoMatchRank = 7;

	uint8_t rank = kNoMatchRank;
	ConstructorSelectionBinding binding = ConstructorSelectionBinding::None;
	uint8_t referent_cv = 0;
	uint8_t user_defined_conversion_count = 0;
	bool binds_rvalue_to_rvalue_ref = false;
	bool materializes_temporary = false;
	bool derived_to_base = false;
	bool direct_binding = false;
};

static_assert(sizeof(ConstructorSelectionIcs) == 8, "ConstructorSelectionIcs must be exactly 8 bytes");

struct SemanticConstructorSelectionFact {
	const ConstructorDeclarationNode* winner = nullptr;		 // emission handle, never a key
	SourceLocation use_location{};
	ConstructorSelectionIcs ics;
	ExprId expression{};
	TypeId owner_type_id{};
	CanonicalTypeId source_type_id{};
	CanonicalTypeId target_type_id{};
	ValueCategory source_value_category = ValueCategory::PRValue;
	ConstructorSelectionWinnerFlags flags = ConstructorSelectionWinnerFlags::None;
};

static_assert(sizeof(SemanticConstructorSelectionFact) == 48, "constructor selection fact must stay at 48 bytes");

// Sema-owned ranking result before an expression key is attached. It carries
// the complete conversion sequence and the winner's declaration-level flags so
// publication never has to reconstruct selection from a compatibility cast.
struct SemanticConstructorSelectionDetails {
	const ConstructorDeclarationNode* winner = nullptr;
	ConstructorSelectionIcs ics;
	ConstructorSelectionWinnerFlags flags = ConstructorSelectionWinnerFlags::None;
	AccessSpecifier access = AccessSpecifier::Public;
};

// Runtime allocation facts for one sema-normalized new-expression. Lowering
// consumes these instead of re-deriving alias extents from the legacy flat
// TypeSpecifierNode projection. Counts fit 32 bits because lowering already
// rejects allocations whose size in bits exceeds INT_MAX; the record is 24
// bytes including three tail padding bytes after the flag.
enum class SemanticNewExpressionFlags : uint8_t {
	None = 0,
	IsArray = 1 << 0,
	HasConstantLeafCount = 1 << 1,
};

inline SemanticNewExpressionFlags operator|(SemanticNewExpressionFlags a, SemanticNewExpressionFlags b) {
	return static_cast<SemanticNewExpressionFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

inline bool hasFlag(SemanticNewExpressionFlags flags, SemanticNewExpressionFlags flag) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(flag)) != 0;
}

struct SemanticNewExpressionFact {
	ExprId expression{};
	TypeId leaf_type_id{};
	uint32_t leaf_size_bits = 0;
	uint32_t alias_extent_count = 1;
	uint32_t total_leaf_count = 0;
	SemanticNewExpressionFlags flags = SemanticNewExpressionFlags::None;

	bool isArray() const { return hasFlag(flags, SemanticNewExpressionFlags::IsArray); }
	bool hasConstantLeafCount() const { return hasFlag(flags, SemanticNewExpressionFlags::HasConstantLeafCount); }
};

static_assert(sizeof(SemanticNewExpressionFact) == 24, "new-expression fact must stay at 24 bytes");

// Per-leaf initializer decisions for a brace/constructor-initialized
// new-expression. Flags are bitmasks so the record stays tiny and can be copied
// into a pinned arena by value. ValueInitialized means no clause covered the
// leaf (value/default initialization); HasExplicitArguments means a clause
// supplied arguments; UsesConstructor means sema selected a constructor.
enum class SemanticNewExpressionInitializerFlags : uint8_t {
	None = 0,
	ValueInitialized = 1 << 0,
	HasExplicitArguments = 1 << 1,
	UsesConstructor = 1 << 2,
};

inline SemanticNewExpressionInitializerFlags operator|(SemanticNewExpressionInitializerFlags a, SemanticNewExpressionInitializerFlags b) {
	return static_cast<SemanticNewExpressionInitializerFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

inline bool hasFlag(SemanticNewExpressionInitializerFlags flags, SemanticNewExpressionInitializerFlags flag) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(flag)) != 0;
}

// One flat leaf object of `new Alias[N]{...}`. leaf_index is the ordinal across
// all alias elements, matching the allocation fact's total_leaf_count stride.
// argument_start/argument_count address a contiguous run in the
// FrontendContext-owned argument-handle arena; the constructor is an emission
// value backed by the canonical arenas, never a lookup key. The plan itself is
// keyed by ExprId. A value-initialized leaf has argument_count 0 and no
// constructor.
struct SemanticNewExpressionInitializerLeaf {
	const ConstructorDeclarationNode* constructor = nullptr;
	SourceLocation source_location{};
	uint32_t leaf_index = 0;
	uint32_t argument_start = 0;
	uint32_t argument_count = 0;
	SemanticNewExpressionInitializerFlags flags = SemanticNewExpressionInitializerFlags::None;
};

static_assert(sizeof(SemanticNewExpressionInitializerLeaf) == 40, "new-expression initializer leaf must stay at 40 bytes");

enum class SemanticNewExpressionInitializerPlanFlags : uint8_t {
	None = 0,
	IsArray = 1 << 0,
	HasTrailingValueInit = 1 << 1,
};

inline SemanticNewExpressionInitializerPlanFlags operator|(SemanticNewExpressionInitializerPlanFlags a, SemanticNewExpressionInitializerPlanFlags b) {
	return static_cast<SemanticNewExpressionInitializerPlanFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

inline bool hasFlag(SemanticNewExpressionInitializerPlanFlags flags, SemanticNewExpressionInitializerPlanFlags flag) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(flag)) != 0;
}

// ExprId-keyed plan published alongside the allocation fact. leaf_start and
// leaf_count address a contiguous run in the FrontendContext-owned leaf arena;
// value_initialized_from is the first flat leaf index covered by the trailing
// omitted-element value-initialization run (the run lowering emits as a loop).
// Every leaf in [0, total_leaf_count) is therefore described: leaves below
// leaf_count have an explicit record, the rest are value-initialized.
struct SemanticNewExpressionInitializerFact {
	ExprId expression{};
	uint32_t leaf_start = 0;
	uint32_t leaf_count = 0;
	uint32_t total_leaf_count = 0;
	uint32_t value_initialized_from = 0;
	SemanticNewExpressionInitializerPlanFlags flags = SemanticNewExpressionInitializerPlanFlags::None;
};

static_assert(sizeof(SemanticNewExpressionInitializerFact) == 24, "new-expression initializer plan must stay at 24 bytes");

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
	IsOperatorResultPublished = 1 << 0,
	IsResultPublished = 1 << 1,
	IsInitializerConstructorPublished = 1 << 2,
	IsAddressabilityPublished = 1 << 3,
	IsThrowOperandPublished = 1 << 4,
	IsLambdaConversionPublished = 1 << 5,
	IsComparisonRewritePublished = 1 << 6,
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
	// Canonical identity of a throw operand's own type, when the descriptor is
	// migrated. It survives an enumerator lowering as its underlying integer.
	TypeId throw_operand_type_id{};
	// The operand's cv at the throw site. The canonical identity above drops
	// top-level cv, so lowering reads this when it selects the same-type copy or
	// move constructor sema diagnosed. IsThrowOperandPublished is the authority
	// for both payloads; the type id is empty when import is still unmigrated.
	CVQualifier throw_operand_cv = CVQualifier::None;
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

// The selected rewritten comparison for one binary expression. Sema publishes
// the chosen `<=>` call and the comparison of its result with literal 0;
// lowering consumes both instead of rediscovering them from the AST. A
// comparison-category may be any class with the required operators, so the
// second call target is part of the fact rather than a hardcoded ordering type.
struct SemanticComparisonRewriteFact {
	enum Flags : uint8_t {
		None = 0,
		// [over.match.oper]/8: a synthesized reversed candidate reads
		// 0 @ (y <=> x) instead of (x <=> y) @ 0.
		Reversed = 1 << 0,
		Synthesized = 1 << 1,
		// A builtin category (for example int) needs an IR compare, not a call.
		CategoryBuiltin = 1 << 2,
	};

	BinaryOperatorCallTargetId spaceship_target{};
	BinaryOperatorCallTargetId comparison_target{};
	CanonicalTypeId result_type{};
	CanonicalTypeId category_type{};
	OverloadableOperator comparison_op = OverloadableOperator::None;
	uint8_t flags = Flags::None;

	bool has(Flags flag) const { return (flags & static_cast<uint8_t>(flag)) != 0; }
};

// Stable, context-owned semantic expression results. ExprId values remain
// valid for the FrontendContext lifetime; the journaled handle bridge only
// resolves a syntax handle to one of these IDs.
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

// Sparse ExprId-keyed facts stored in one pinned, chunked arena. Entries stay
// sorted by ExprId, so binary search keeps lookups logarithmic without per-node
// allocations and references remain stable when the arena grows. Re-publication
// after rollback can arrive out of order, so insertion keeps the sorted position
// instead of assuming append order.
template <typename Fact, uint32_t ChunkSize>
class SparseExprFactsTable {
protected:
	struct Entry {
		uint32_t id = 0;
		Fact fact{};
	};

	size_t findIndex(ExprId id) const {
		if (!id) {
			throw InternalError("sparse semantic facts: invalid ExprId");
		}
		size_t low = 0;
		size_t high = entries_.size();
		while (low < high) {
			const size_t middle = low + (high - low) / 2;
			if (entries_[middle].id < id.value) {
				low = middle + 1;
			} else {
				high = middle;
			}
		}
		return low;
	}

	const Fact* findEntry(ExprId id) const {
		const size_t index = findIndex(id);
		if (index == entries_.size() || entries_[index].id != id.value) {
			return nullptr;
		}
		return &entries_[index].fact;
	}

	ExprId idAt(size_t index) const { return ExprId{entries_[index].id}; }

	Fact& insertEntryAt(size_t index, ExprId id, const Fact& fact) {
		entries_.emplace_back(Entry{});
		for (size_t next = entries_.size() - 1; next > index; --next) {
			entries_[next] = std::move(entries_[next - 1]);
		}
		entries_[index].id = id.value;
		entries_[index].fact = fact;
		return entries_[index].fact;
	}

	Fact& getOrCreateEntry(ExprId id) {
		const size_t index = findIndex(id);
		if (index < entries_.size() && idAt(index) == id) {
			return entries_[index].fact;
		}
		return insertEntryAt(index, id, Fact{});
	}

	const Fact& publishEntry(ExprId id, const Fact& fact) {
		const size_t index = findIndex(id);
		if (index < entries_.size() && idAt(index) == id) {
			entries_[index].fact = fact;
			return entries_[index].fact;
		}
		return insertEntryAt(index, id, fact);
	}

	void eraseEntry(ExprId id) {
		if (!id) {
			return;
		}
		const size_t index = findIndex(id);
		if (index < entries_.size() && entries_[index].id == id.value) {
			// Entries are append-only in ExprId order; the matching entry is the
			// last one that can be removed by truncation only when it is at the
			// end. Other removals shift the tail inside the pinned arena.
			for (size_t next = index + 1; next < entries_.size(); ++next) {
				entries_[next - 1] = std::move(entries_[next]);
			}
			entries_.pop_back();
		}
	}

	void eraseEntriesAfter(ExprId mark) {
		while (!entries_.empty() && entries_[entries_.size() - 1].id > mark.value) {
			entries_.pop_back();
		}
	}

	size_t entryCount() const { return entries_.size(); }

protected:
	ChunkedVector<Entry, ChunkSize> entries_;
};

// One facts record per published expression ExprId, allocated on first use.
class SemanticBinaryOperationFactsTable : public SparseExprFactsTable<SemanticBinaryOperationFacts, 64> {
public:
	SemanticBinaryOperationFacts& getOrCreate(ExprId id) {
		if (!id) {
			throw InternalError("semantic binary operation facts: invalid ExprId");
		}
		return getOrCreateEntry(id);
	}

	const SemanticBinaryOperationFacts* find(ExprId id) const {
		if (!id) {
			return nullptr;
		}
		const SemanticBinaryOperationFacts* facts = findEntry(id);
		return facts != nullptr && facts->operand_common_type ? facts : nullptr;
	}

	void erase(ExprId id) { eraseEntry(id); }

	// Rollback also has to drop facts whose ExprId already exceeds the published
	// count; those come from stale holders that outlived an earlier rollback.
	void eraseAfter(ExprId mark) { eraseEntriesAfter(mark); }

	size_t size() const { return entryCount(); }
};

// Sparse ExprId-keyed publication of the selected rewritten comparison. Only
// sema-normalized comparisons that selected a `<=>` rewrite carry an entry.
class SemanticComparisonRewriteFactsTable : public SparseExprFactsTable<SemanticComparisonRewriteFact, 32> {
public:
	const SemanticComparisonRewriteFact* find(ExprId id) const {
		if (!id) {
			return nullptr;
		}
		const SemanticComparisonRewriteFact* fact = findEntry(id);
		return fact != nullptr && fact->spaceship_target ? fact : nullptr;
	}

	const SemanticComparisonRewriteFact& publish(ExprId id, const SemanticComparisonRewriteFact& fact) {
		if (!id || !fact.spaceship_target || !fact.result_type) {
			throw InternalError("comparison rewrite fact: invalid publication");
		}
		return publishEntry(id, fact);
	}

	void erase(ExprId id) { eraseEntry(id); }

	void eraseAfter(ExprId mark) { eraseEntriesAfter(mark); }

	size_t size() const { return entryCount(); }
};

// Sparse ExprId-keyed publication of same-type constructor-selection facts.
// Shares the pinned sorted arena with the binary-operation facts table: only
// expressions that publish a fact pay for it, and rollback truncates entries.
class SemanticConstructorSelectionFactsTable : public SparseExprFactsTable<SemanticConstructorSelectionFact, 64> {
public:
	const SemanticConstructorSelectionFact& publish(const SemanticConstructorSelectionFact& fact) {
		if (!fact.expression) {
			throw InternalError("constructor selection fact: invalid ExprId");
		}
		return publishEntry(fact.expression, fact);
	}

	const SemanticConstructorSelectionFact* find(ExprId id) const { return findEntry(id); }

	void erase(ExprId id) { eraseEntry(id); }

	void eraseAfter(ExprId mark) { eraseEntriesAfter(mark); }

	size_t size() const { return entryCount(); }
};

// Sparse ExprId-keyed publication of new-expression allocation facts. Only
// sema-normalized new-expressions with a published result carry an entry; the
// pinned sorted arena keeps references stable and rollback truncates by ExprId.
class SemanticNewExpressionFactsTable : public SparseExprFactsTable<SemanticNewExpressionFact, 64> {
public:
	const SemanticNewExpressionFact& publish(const SemanticNewExpressionFact& fact) {
		if (!fact.expression) {
			throw InternalError("new-expression fact: invalid ExprId");
		}
		return publishEntry(fact.expression, fact);
	}

	const SemanticNewExpressionFact* find(ExprId id) const { return findEntry(id); }

	void erase(ExprId id) { eraseEntry(id); }

	void eraseAfter(ExprId mark) { eraseEntriesAfter(mark); }

	size_t size() const { return entryCount(); }
};

// Sparse ExprId-keyed publication of per-leaf initializer plans. The plan
// header lives in this pinned sorted table; per-leaf records live in a separate
// FrontendContext-owned ChunkedVector and are addressed by (leaf_start,
// leaf_count). Like allocation facts, setSlot deliberately preserves the
// expression's ExprId when a later slot refresh happens, so publish replaces
// the record for that ExprId in place instead of minting a new key. Rollback
// erases entries above the semantic mark and truncates the leaf arena with it.
class SemanticNewExpressionInitializerFactsTable : public SparseExprFactsTable<SemanticNewExpressionInitializerFact, 64> {
public:
	const SemanticNewExpressionInitializerFact& publish(const SemanticNewExpressionInitializerFact& fact) {
		if (!fact.expression) {
			throw InternalError("new-expression initializer plan: invalid ExprId");
		}
		return publishEntry(fact.expression, fact);
	}

	const SemanticNewExpressionInitializerFact* find(ExprId id) const { return findEntry(id); }

	void erase(ExprId id) { eraseEntry(id); }

	void eraseAfter(ExprId mark) { eraseEntriesAfter(mark); }

	size_t size() const { return entryCount(); }
};

// --- Captureless lambda closure conversion facts ---

// Bit flags on SemanticLambdaConversionFact. Only captureless, non-generic
// closures are published here; generic lambdas stay on boundaries 6 and 8A.
enum class LambdaConversionFlags : uint8_t {
	None = 0,
	IsCaptureless = 1 << 0,
};

inline LambdaConversionFlags operator|(LambdaConversionFlags a, LambdaConversionFlags b) {
	return static_cast<LambdaConversionFlags>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}

inline bool hasFlag(LambdaConversionFlags flags, LambdaConversionFlags flag) {
	return (static_cast<uint8_t>(flags) & static_cast<uint8_t>(flag)) != 0;
}

// Boundary-4 result of a lambda expression's captureless closure-to-function-
// pointer conversion. The closure type and value category are authoritative
// semantic identities; the legacy TypeIndex is only a lowering lookup bridge
// from an already-generated closure value, never a semantic identity. The
// emitted symbol names are the ones the closure's __invoke definition uses.
struct SemanticLambdaConversionFact {
	ExprId expression{};
	CanonicalTypeId closure_type_id{};
	TypeIndex closure_type_index{};
	CanonicalTypeId function_pointer_type_id{};
	ValueCategory source_value_category = ValueCategory::PRValue;
	LambdaConversionFlags flags = LambdaConversionFlags::None;
	StringHandle invoke_name{};
	StringHandle invoke_mangled_name{};
};

// Sparse ExprId-keyed publication of captureless closure conversions. One
// pinned sorted arena holds all lambda facts; rollback truncates by the same
// semantic mark as the expression results and the other sparse fact tables.
class SemanticLambdaConversionFactsTable : public SparseExprFactsTable<SemanticLambdaConversionFact, 32> {
public:
	const SemanticLambdaConversionFact& publish(const SemanticLambdaConversionFact& fact) {
		if (!fact.expression) {
			throw InternalError("lambda conversion fact: invalid ExprId");
		}
		return publishEntry(fact.expression, fact);
	}

	const SemanticLambdaConversionFact* find(ExprId id) const {
		return findEntry(id);
	}

	// A closure type has one authority. Two still-valid facts for the same
	// closure (rollback/re-normalization residue) are ambiguous, so fail closed
	// instead of letting publication order pick one.
	template <typename Predicate>
	const SemanticLambdaConversionFact* findByClosureTypeIndex(TypeIndex closure_type_index, Predicate valid) const {
		const SemanticLambdaConversionFact* found = nullptr;
		for (const Entry& entry : entries_) {
			if (entry.fact.closure_type_index != closure_type_index || !valid(entry.fact)) {
				continue;
			}
			if (found != nullptr) {
				return nullptr;
			}
			found = &entry.fact;
		}
		return found;
	}

	void erase(ExprId id) { eraseEntry(id); }

	void eraseAfter(ExprId mark) { eraseEntriesAfter(mark); }

	size_t size() const { return entryCount(); }
};

// --- Static-member query shape facts ---

// Qualified static-member resolution owns a declaration-shaped TypeSpecifierNode
// carrying the source token, ordered declarator, legacy projection flag, and
// callable signature. Materializing the canonical type can lose those parser-
// facing details, so normalization publishes the resolved shape keyed by the
// same ExprId as the expression result. The sparse table only holds qualified
// identifiers naming static data members; rollback and result retirement erase
// the entry with the result so a reused ExprId fails closed.
struct SemanticStaticMemberQueryFact {
	ExprId expression{};
	TypeSpecifierNode type{};
};

class SemanticStaticMemberQueryFactsTable : public SparseExprFactsTable<SemanticStaticMemberQueryFact, 16> {
public:
	const SemanticStaticMemberQueryFact& publish(const SemanticStaticMemberQueryFact& fact) {
		if (!fact.expression) {
			throw InternalError("static-member query fact: invalid ExprId");
		}
		return publishEntry(fact.expression, fact);
	}

	const SemanticStaticMemberQueryFact* find(ExprId id) const {
		const SemanticStaticMemberQueryFact* fact = findEntry(id);
		return fact != nullptr && fact->expression == id ? fact : nullptr;
	}

	void erase(ExprId id) { eraseEntry(id); }

	void eraseAfter(ExprId mark) { eraseEntriesAfter(mark); }

	size_t size() const { return entryCount(); }
};

// --- Named return value optimization facts ---

// Stable, pointer-free identity of the declarator that owns the NRVO slot.
// Template instantiations copy the declarator token, so its source position is
// the key that survives substitution while a ScopeId or address does not.
struct NrvoCandidateKey {
	size_t file_index = 0;
	size_t line = 0;
	size_t column = 0;
	friend constexpr bool operator==(const NrvoCandidateKey&, const NrvoCandidateKey&) = default;
};

// Identity of the function body that owns an NRVO fact. The declaration token
// is unique per body, and the return type index separates template
// instantiations that share a copied token but differ in eligibility.
struct NrvoFactKey {
	size_t file_index = 0;
	size_t line = 0;
	size_t column = 0;
	uint32_t return_type_value = 0;
	friend constexpr bool operator==(const NrvoFactKey&, const NrvoFactKey&) = default;
};

// Compact return-type view used by NRVO fact publication. Keeping this small
// avoids materializing a full TypeSpecifierNode on body-normalization frames.
struct NrvoReturnShape {
	TypeIndex type_index{};
	TypeCategory category = TypeCategory::Invalid;
	uint8_t reference_flags = 0; // bit0 lvalue reference, bit1 rvalue reference
};

// Reason bits recorded for a published candidate. Elidable is set only when
// none of the blocking bits are; blocked facts remain published so lowering
// can distinguish "no candidate" from "candidate examined and rejected".
enum class NrvoFactFlags : uint32_t {
	None = 0,
	HasCandidate = 1u << 0,
	Elidable = 1u << 1,
	MultipleCandidates = 1u << 2,
	ConflictingExit = 1u << 3,
	NoExit = 1u << 4,
	InvalidExitToken = 1u << 5, // missing return token or unpublished exit ExprId
};

inline NrvoFactFlags operator|(NrvoFactFlags a, NrvoFactFlags b) {
	return static_cast<NrvoFactFlags>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

inline NrvoFactFlags operator&(NrvoFactFlags a, NrvoFactFlags b) {
	return static_cast<NrvoFactFlags>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}

inline bool hasFlag(NrvoFactFlags flags, NrvoFactFlags flag) {
	return (static_cast<uint32_t>(flags) & static_cast<uint32_t>(flag)) != 0;
}

// One fact per normalized function body that has an NRVO-shaped local.
// Exit ExprIds live in a pinned FrontendContext arena addressed by
// (exit_start, exit_count), so the fact itself stays a small fixed record.
struct SemanticNrvoFact {
	NrvoFactKey key{};
	NrvoCandidateKey candidate{};
	SourceLocation source_location{};
	uint32_t exit_start = 0;
	uint32_t exit_count = 0;
	NrvoFactFlags flags = NrvoFactFlags::None;
};

// Append-only, pinned fact arena. A body can be normalized more than once
// (template replay, generic lambda replay); publishing appends a new record
// and find returns the latest one. A publication rollback truncates records
// back to its mark, restoring the previously authoritative fact exactly like
// the other semantic fact tables.
class SemanticNrvoFactsTable {
public:
	static constexpr uint32_t kFactChunkSize = 64;
	using Mark = size_t;

	NrvoFactId publish(const SemanticNrvoFact& fact) {
		if (facts_.size() >= UINT32_MAX) {
			throw InternalError("NRVO fact: id overflow");
		}
		facts_.push_back(fact);
		return NrvoFactId{static_cast<uint32_t>(facts_.size())};
	}

	const SemanticNrvoFact* find(const NrvoFactKey& key) const {
		for (size_t index = facts_.size(); index > 0; --index) {
			if (facts_[index - 1].key == key) {
				return &facts_[index - 1];
			}
		}
		return nullptr;
	}

	Mark mark() const { return facts_.size(); }

	void rollbackTo(Mark mark) {
		while (facts_.size() > mark) {
			facts_.pop_back();
		}
	}

	size_t size() const { return facts_.size(); }

private:
	ChunkedVector<SemanticNrvoFact, kFactChunkSize> facts_;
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
