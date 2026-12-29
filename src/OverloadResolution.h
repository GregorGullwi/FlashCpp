#pragma once

#include "AstNodeTypes.h"
#include "SemanticTypes.h"
#include "SemanticAnalysis.h"
#include "CanonicalShapeQueries.h"
#include "CanonicalTypeAdapter.h"
#include "SymbolTable.h"
#include "CompileContext.h"
#include "FrontendContext.h"
#include "ChunkedString.h"
#include "TemplateExpressionEquivalence.h"
#include "TemplateFunctionSignatureShape.h"
#include "TemplateTypes.h" // For FunctionSignatureKey
#include "MigrationStats.h"
#include "InlineVector.h"
#include "LambdaHelpers.h"
#include "TypeVisitSets.h"
#include <algorithm>
#include <array>
#include <span>
#include <vector>
#include <optional>
#include <unordered_map>
#include <unordered_set>

// Conversion rank for overload resolution
// Lower rank = better match.
// QualificationAdjustment sits between ExactMatch and Promotion: per C++20
// [over.best.ics.general] Table 12, qualification conversions (e.g. T*→const T*)
// are in the "exact match" category, but by [over.ics.rank]/3.2.1 a sequence
// without a qualification step is a proper subsequence of one with it, so it is
// strictly preferred.  Modelling this as a separate rank between ExactMatch and
// Promotion achieves the same observable tie-breaking without any changes to the
// rank-comparison logic throughout overload resolution.
enum class ConversionRank {
	ExactMatch = 0, // Identity — no conversion needed
	QualificationAdjustment = 1, // T*→const T*, ExactMatch category per standard but weaker than identity
	Promotion = 2, // Integral or floating-point promotion
	Conversion = 3, // Standard conversion (int to double, etc.)
	PointerToBoolean = 4, // Conversion rank; loses to other conversions under [over.ics.rank]/4.1
	UserDefined = 5, // User-defined conversion via conversion operator
	Ellipsis = 6, // Ellipsis conversion sequence (worst viable conversion)
	NoMatch = 7 // No valid conversion
};

// Result of checking if one type can convert to another
struct TypeConversionResult {
	ConversionRank rank;
	bool is_valid;

	TypeConversionResult(ConversionRank r, bool valid) : rank(r), is_valid(valid) {}

	static TypeConversionResult exact_match() { return {ConversionRank::ExactMatch, true}; }
	static TypeConversionResult qualification_adjustment() { return {ConversionRank::QualificationAdjustment, true}; }
	static TypeConversionResult promotion() { return {ConversionRank::Promotion, true}; }
	static TypeConversionResult conversion() { return {ConversionRank::Conversion, true}; }
	static TypeConversionResult no_match() { return {ConversionRank::NoMatch, false}; }
};

// Check whether two canonical type IDs represent the same type for overload resolution
// signature matching (C++20 [over.match]).  Because all types are interned, equality of
// the handles implies equality of the descriptors — this helper exists so call sites can
// express the intent without hardcoding the == operator on CanonicalTypeId.
inline bool canonical_types_match(CanonicalTypeId a, CanonicalTypeId b) {
	return a == b; // interned: equal IDs ⟺ equal canonical types
}

inline bool isPlainNoexceptFunctionPointerConversion(
	const FunctionSignature& from,
	const FunctionSignature& to) {
	if (!from.is_noexcept || to.is_noexcept ||
		from.noexcept_expression.has_value() ||
		to.noexcept_expression.has_value()) {
		return false;
	}
	FunctionSignature non_noexcept_from = from;
	non_noexcept_from.is_noexcept = false;
	return FlashCpp::equalFunctionSignatureIdentity(non_noexcept_from, to);
}

inline constexpr uint32_t kInvalidUserDefinedConversionOrdinal = 0xFFFFFFFFu;

// [over.ics.rank]/3.3: two user-defined conversion sequences are ordered by
// their second standard conversion sequence only when both contain the same
// conversion function or constructor. Durable keys are canonical structural
// identities published by the owner's member-function or constructor schema:
// a canonical conversion-target shape, a canonical constructor parameter
// shape, or an interned template specialization. No spelling, source
// location, raw address, or hash-only value participates. The separate
// CompatibilityConstructor kind is explicitly non-durable and records the
// remaining within-snapshot index boundary.
struct UserDefinedConversionIdentity {
	enum class Kind : uint8_t {
		None = 0,
		CanonicalMemberFunction = 1,
		CanonicalConstructor = 2,
		ConversionFunctionTemplate = 3,
		// Compatibility boundary: a constructor declaration with no canonical
		// parameter shape (for example a constructor template) is keyed by its
		// within-snapshot schema index. It is not durable and never claims to be;
		// both routes must report the same index for the same snapshot.
		CompatibilityConstructor = 4,
	};

	Kind kind = Kind::None;
	// Declaring class of the selected member conversion function or constructor.
	TypeId owner{};
	// Canonical declaration key: the conversion target plus cv/ref shape for a
	// conversion operator, or the canonical parameter shape for a constructor.
	TypeId declaration{};
	// Compatibility-only schema index, meaningful for CompatibilityConstructor.
	uint32_t ordinal = kInvalidUserDefinedConversionOrdinal;
	// Interned key of one conversion function template specialization: the
	// published template declaration, the declaring class's canonical
	// specialization when the declaration is a cloned member pattern, and the
	// canonical deduced arguments. It is not a type to substitute or lay out;
	// only equality of the key is used.
	TypeId template_specialization{};
};

inline bool hasUserDefinedConversionIdentity(const UserDefinedConversionIdentity& identity) {
	if (identity.kind == UserDefinedConversionIdentity::Kind::None) {
		return false;
	}
	if (identity.kind == UserDefinedConversionIdentity::Kind::ConversionFunctionTemplate) {
		return static_cast<bool>(identity.template_specialization);
	}
	if (identity.kind == UserDefinedConversionIdentity::Kind::CompatibilityConstructor) {
		return static_cast<bool>(identity.owner) && identity.ordinal != kInvalidUserDefinedConversionOrdinal;
	}
	return static_cast<bool>(identity.owner && identity.declaration);
}

inline bool sameUserDefinedConversionIdentity(const UserDefinedConversionIdentity& lhs, const UserDefinedConversionIdentity& rhs) {
	if (!hasUserDefinedConversionIdentity(lhs) || lhs.kind != rhs.kind) {
		return false;
	}
	if (lhs.kind == UserDefinedConversionIdentity::Kind::ConversionFunctionTemplate) {
		return lhs.template_specialization == rhs.template_specialization;
	}
	if (lhs.kind == UserDefinedConversionIdentity::Kind::CompatibilityConstructor) {
		return lhs.owner == rhs.owner && lhs.ordinal == rhs.ordinal;
	}
	return lhs.owner == rhs.owner && lhs.declaration == rhs.declaration;
}

// Unified conversion plan: combines ConversionRank (for overload resolution ranking)
// with StandardConversionKind (for semantic annotation).
// Replaces the previous two-call pattern of can_convert_type() + determineConversionKind().
struct ConversionPlan {
	ConversionRank rank = ConversionRank::NoMatch;
	StandardConversionKind kind = StandardConversionKind::None;
	bool is_valid = false;
	ConversionRank trailing_standard_rank = ConversionRank::NoMatch;
	UserDefinedConversionIdentity user_defined_identity{};
	// Class target of a viable pointer conversion: an unqualified pointee for
	// derived-to-base object pointers, or the destination owner for pointers to
	// members. The rank comparison knows the direction from the target types.
	TypeId derived_base_pointer_target{};

	// Convert to TypeConversionResult for backward compatibility with callers
	// that only need rank + validity.
	TypeConversionResult toResult() const { return {rank, is_valid}; }

	static ConversionPlan exact_match() {
		return {ConversionRank::ExactMatch, StandardConversionKind::None, true};
	}
	static ConversionPlan qualification_adjustment() {
		return {ConversionRank::QualificationAdjustment,
			StandardConversionKind::QualificationAdjustment, true};
	}
	static ConversionPlan no_match() {
		return {ConversionRank::NoMatch, StandardConversionKind::None, false};
	}
	static ConversionPlan derivedBasePointer(TypeId target) {
		return {.rank = ConversionRank::Conversion, .kind = StandardConversionKind::DerivedToBase, .is_valid = true, .derived_base_pointer_target = target};
	}
};

struct ArgumentConversionInfo {
	ConversionRank rank = ConversionRank::NoMatch;
	const TypeSpecifierNode* parameter_type = nullptr;
	bool is_valid = false;
	ConversionRank trailing_standard_rank = ConversionRank::NoMatch;
	UserDefinedConversionIdentity user_defined_identity{};
	TypeId derived_base_pointer_target{};

	TypeConversionResult toResult() const { return {rank, is_valid}; }

	static ArgumentConversionInfo no_match() {
		return {ConversionRank::NoMatch, nullptr, false};
	}

	static ArgumentConversionInfo ellipsis_match_variadic() {
		return {ConversionRank::Ellipsis, nullptr, true};
	}
};

using ArgumentConversionInfoVector =
	OverloadVector<ArgumentConversionInfo, 4>;
using OverloadResolutionTypeSpecifierVector =
	OverloadVector<TypeSpecifierNode, 4>;
using OverloadResolutionSizeIndexVector =
	OverloadVector<size_t, 4>;
using OverloadResolutionAstNodePtrVector =
	OverloadVector<const ASTNode*, 4>;

inline TypeId canonicalTypeWithoutReference(
	CanonicalTypeTable& table,
	TypeId type) {
	while (true) {
		const CanonicalTypeNode node = table.node(type);
		if (node.kind != CanonicalTypeKind::LValueReference &&
			node.kind != CanonicalTypeKind::RValueReference) {
			return type;
		}
		type = node.child;
	}
}

inline TypeId canonicalTypeWithoutTopLevelQualifiers(
	CanonicalTypeTable& table,
	TypeId type) {
	return table.withoutTopLevelQualifiers(type);
}

inline size_t canonicalPointerDepth(
	CanonicalTypeTable& table,
	TypeId type) {
	size_t depth = 0;
	type = canonicalTypeWithoutTopLevelQualifiers(table, type);
	while (table.node(type).kind == CanonicalTypeKind::Pointer) {
		++depth;
		type = canonicalTypeWithoutTopLevelQualifiers(table, table.node(type).child);
	}
	return depth;
}

inline CVQualifier canonicalTopLevelCvThroughArrays(
	CanonicalTypeTable& table,
	TypeId type) {
	while (table.node(type).kind == CanonicalTypeKind::Array) {
		type = table.node(type).child;
	}
	const CanonicalTypeNode node = table.node(type);
	return node.kind == CanonicalTypeKind::Qualified
		? node.qualifiers
		: CVQualifier::None;
}

inline bool canonicalTypesMatchIgnoringTopLevelCv(
	CanonicalTypeTable& table,
	TypeId lhs,
	TypeId rhs) {
	while (true) {
		const CanonicalTypeNode lhs_node = table.node(lhs);
		const CanonicalTypeNode rhs_node = table.node(rhs);
		if (lhs_node.kind == CanonicalTypeKind::Array ||
			rhs_node.kind == CanonicalTypeKind::Array) {
			if (lhs_node.kind != CanonicalTypeKind::Array ||
				rhs_node.kind != CanonicalTypeKind::Array ||
				lhs_node.flags != rhs_node.flags ||
				lhs_node.array_extent != rhs_node.array_extent) {
				return false;
			}
			lhs = lhs_node.child;
			rhs = rhs_node.child;
			continue;
		}
		if (lhs_node.kind == CanonicalTypeKind::Qualified) {
			lhs = lhs_node.child;
		}
		if (rhs_node.kind == CanonicalTypeKind::Qualified) {
			rhs = rhs_node.child;
		}
		return lhs == rhs;
	}
}

inline std::optional<bool> tryCanonicalTypesMatchIgnoringTopLevelCvAndRef(
	const TypeSpecifierNode& lhs,
	const TypeSpecifierNode& rhs) {
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport lhs_import = importCanonicalType(table, lhs);
	const CanonicalTypeImport rhs_import = importCanonicalType(table, rhs);
	if (lhs_import.status == CanonicalTypeImportStatus::Invalid ||
		rhs_import.status == CanonicalTypeImportStatus::Invalid) {
		return false;
	}
	if (lhs_import.status != CanonicalTypeImportStatus::Supported ||
		rhs_import.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	return canonicalTypesMatchIgnoringTopLevelCv(
		table,
		canonicalTypeWithoutReference(table, lhs_import.type),
		canonicalTypeWithoutReference(table, rhs_import.type));
}

// Compatibility boundary for types the canonical importer cannot handle yet.
inline bool isSameTypeIgnoringTopLevelCvAndRefCompatibility(
	const TypeSpecifierNode& lhs,
	const TypeSpecifierNode& rhs) {
	const CanonicalTypeAlias lhs_canonical = canonicalize_type_alias(lhs.type_index());
	const CanonicalTypeAlias rhs_canonical = canonicalize_type_alias(rhs.type_index());
	const TypeIndex lhs_resolved = lhs_canonical.resolvedTypeIndex();
	const TypeIndex rhs_resolved = rhs_canonical.resolvedTypeIndex();

	if (lhs.type() != rhs.type() ||
		lhs_resolved != rhs_resolved ||
		lhs.pointer_depth() != rhs.pointer_depth() ||
		lhs.pointer_levels().size() != rhs.pointer_levels().size() ||
		lhs.has_pointee_array_declarator() != rhs.has_pointee_array_declarator() ||
		!std::ranges::equal(lhs.array_dimensions(), rhs.array_dimensions()) ||
		lhs.has_member_class() != rhs.has_member_class() ||
		lhs.has_function_signature() != rhs.has_function_signature()) {
		return false;
	}

	// Skip the outermost pointer level: its cv-qualifiers are the top-level
	// cv-qualifiers of a pointer referent, which this helper deliberately
	// disregards.  Inner pointer cv-qualifiers remain part of the identity.
	for (size_t i = 0; i + 1 < lhs.pointer_levels().size(); ++i) {
		if (lhs.pointer_levels()[i].cv_qualifier != rhs.pointer_levels()[i].cv_qualifier) {
			return false;
		}
	}

	if (lhs.has_member_class() && lhs.member_class_name() != rhs.member_class_name()) {
		return false;
	}

	if (lhs.has_function_signature()) {
		const FunctionSignature& lhs_sig = lhs.function_signature();
		const FunctionSignature& rhs_sig = rhs.function_signature();
		if (!FlashCpp::equalFunctionSignatureIdentity(lhs_sig, rhs_sig)) {
			return false;
		}
	}

	return true;
}

inline bool isSameTypeIgnoringTopLevelCvAndRef(
	const TypeSpecifierNode& lhs,
	const TypeSpecifierNode& rhs) {
	const std::optional<bool> canonical_match =
		tryCanonicalTypesMatchIgnoringTopLevelCvAndRef(lhs, rhs);
	if (canonical_match.has_value()) {
		return *canonical_match;
	}
	return isSameTypeIgnoringTopLevelCvAndRefCompatibility(lhs, rhs);
}

inline std::optional<int> tryCompareCanonicalQualificationConversionDestinations(
	const TypeSpecifierNode& argument_type,
	const TypeSpecifierNode& lhs_param,
	const TypeSpecifierNode& rhs_param) {
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport argument_import = importCanonicalType(table, argument_type);
	const CanonicalTypeImport lhs_import = importCanonicalType(table, lhs_param);
	const CanonicalTypeImport rhs_import = importCanonicalType(table, rhs_param);
	if (argument_import.status == CanonicalTypeImportStatus::Invalid ||
		lhs_import.status == CanonicalTypeImportStatus::Invalid ||
		rhs_import.status == CanonicalTypeImportStatus::Invalid) {
		return 0;
	}
	if (argument_import.status != CanonicalTypeImportStatus::Supported ||
		lhs_import.status != CanonicalTypeImportStatus::Supported ||
		rhs_import.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}

	const TypeId argument = canonicalTypeWithoutTopLevelQualifiers(
		table,
		canonicalTypeWithoutReference(table, argument_import.type));
	const TypeId lhs = canonicalTypeWithoutTopLevelQualifiers(
		table,
		canonicalTypeWithoutReference(table, lhs_import.type));
	const TypeId rhs = canonicalTypeWithoutTopLevelQualifiers(
		table,
		canonicalTypeWithoutReference(table, rhs_import.type));
	if (canonicalPointerDepth(table, argument) == 0 ||
		canonicalPointerDepth(table, argument) != canonicalPointerDepth(table, lhs) ||
		canonicalPointerDepth(table, lhs) != canonicalPointerDepth(table, rhs) ||
		table.node(argument).kind != CanonicalTypeKind::Pointer ||
		table.node(lhs).kind != CanonicalTypeKind::Pointer ||
		table.node(rhs).kind != CanonicalTypeKind::Pointer) {
		return 0;
	}

	const TypeId argument_pointee = table.node(argument).child;
	const TypeId lhs_pointee = table.node(lhs).child;
	const TypeId rhs_pointee = table.node(rhs).child;
	if (!canonicalTypesMatchIgnoringTopLevelCv(table, lhs_pointee, rhs_pointee)) {
		return 0;
	}

	const uint8_t from_cv = static_cast<uint8_t>(
		canonicalTopLevelCvThroughArrays(table, argument_pointee));
	const uint8_t lhs_cv = static_cast<uint8_t>(
		canonicalTopLevelCvThroughArrays(table, lhs_pointee));
	const uint8_t rhs_cv = static_cast<uint8_t>(
		canonicalTopLevelCvThroughArrays(table, rhs_pointee));
	const uint8_t lhs_extra = static_cast<uint8_t>(lhs_cv & ~from_cv);
	const uint8_t rhs_extra = static_cast<uint8_t>(rhs_cv & ~from_cv);
	const bool lhs_is_subset = (lhs_extra & ~rhs_extra) == 0;
	const bool rhs_is_subset = (rhs_extra & ~lhs_extra) == 0;
	if (lhs_is_subset && !rhs_is_subset) {
		return -1;
	}
	if (rhs_is_subset && !lhs_is_subset) {
		return 1;
	}
	return 0;
}

// Compatibility boundary for types the canonical importer cannot handle yet.
inline int compareQualificationConversionDestinationsCompatibility(
	const TypeSpecifierNode& argument_type,
	const TypeSpecifierNode& lhs_param,
	const TypeSpecifierNode& rhs_param) {
	if (lhs_param.pointer_depth() == 0 ||
		lhs_param.pointer_depth() != rhs_param.pointer_depth() ||
		argument_type.pointer_depth() != lhs_param.pointer_depth()) {
		return 0;
	}

	const CanonicalTypeAlias lhs_canonical = canonicalize_type_alias(lhs_param.type_index());
	const CanonicalTypeAlias rhs_canonical = canonicalize_type_alias(rhs_param.type_index());
	const TypeIndex lhs_resolved = lhs_canonical.resolvedTypeIndex();
	const TypeIndex rhs_resolved = rhs_canonical.resolvedTypeIndex();
	if (lhs_param.type() != rhs_param.type()) {
		return 0;
	}
	if (lhs_resolved.isStruct() && rhs_resolved.isStruct() && lhs_resolved != rhs_resolved) {
		return 0;
	}

	const uint8_t from_cv = static_cast<uint8_t>(argument_type.pointee_cv_for_pointer_conversion());
	const uint8_t lhs_cv = static_cast<uint8_t>(lhs_param.pointee_cv_for_pointer_conversion());
	const uint8_t rhs_cv = static_cast<uint8_t>(rhs_param.pointee_cv_for_pointer_conversion());
	const uint8_t lhs_extra = static_cast<uint8_t>(lhs_cv & ~from_cv);
	const uint8_t rhs_extra = static_cast<uint8_t>(rhs_cv & ~from_cv);
	const bool lhs_is_subset = (lhs_extra & ~rhs_extra) == 0;
	const bool rhs_is_subset = (rhs_extra & ~lhs_extra) == 0;
	if (lhs_is_subset && !rhs_is_subset) {
		return -1;
	}
	if (rhs_is_subset && !lhs_is_subset) {
		return 1;
	}
	return 0;
}

// C++20 [over.ics.rank]/3.2.1: when two conversion sequences have the same rank
// and convert similar pointer types, the destination that adds fewer cv-qualifiers
// is a proper subsequence of the other and is therefore better.  This prefers
// volatile T* over const volatile T* for a T* argument (MSVC <atomic>
// __iso_volatile_store32).
inline int compareQualificationConversionDestinations(
	const TypeSpecifierNode& argument_type,
	const TypeSpecifierNode& lhs_param,
	const TypeSpecifierNode& rhs_param) {
	const std::optional<int> canonical_comparison =
		tryCompareCanonicalQualificationConversionDestinations(
			argument_type, lhs_param, rhs_param);
	if (canonical_comparison.has_value()) {
		return *canonical_comparison;
	}
	return compareQualificationConversionDestinationsCompatibility(
		argument_type, lhs_param, rhs_param);
}

inline bool isRvalueLikeArgumentForReferenceBinding(const TypeSpecifierNode& argument_type) {
	return !argument_type.is_reference() || argument_type.is_rvalue_reference();
}

inline std::optional<int> tryCompareFixedEnumPromotionTargets(
	const TypeSpecifierNode& argument_type,
	const TypeSpecifierNode& lhs_parameter,
	const TypeSpecifierNode& rhs_parameter);

inline int compareReferenceBindingCvDestinations(const TypeSpecifierNode& lhs_param, const TypeSpecifierNode& rhs_param) {
	if (!lhs_param.is_reference() || !rhs_param.is_reference() ||
		!isSameTypeIgnoringTopLevelCvAndRef(lhs_param, rhs_param)) {
		return 0;
	}
	const uint8_t lhs_cv = static_cast<uint8_t>(lhs_param.top_level_cv_qualifier());
	const uint8_t rhs_cv = static_cast<uint8_t>(rhs_param.top_level_cv_qualifier());
	const bool lhs_is_subset = (lhs_cv & ~rhs_cv) == 0;
	const bool rhs_is_subset = (rhs_cv & ~lhs_cv) == 0;
	if (lhs_is_subset && !rhs_is_subset) {
		return -1;
	}
	if (rhs_is_subset && !lhs_is_subset) {
		return 1;
	}
	return 0;
}

inline bool hasUserDefinedConversionIdentity(const ArgumentConversionInfo& info) {
	return hasUserDefinedConversionIdentity(info.user_defined_identity);
}

inline bool sameUserDefinedConversionIdentity(const ArgumentConversionInfo& lhs, const ArgumentConversionInfo& rhs) {
	return sameUserDefinedConversionIdentity(lhs.user_defined_identity, rhs.user_defined_identity);
}

inline int compareDerivedBasePointerTargets(TypeId lhs, TypeId rhs);

// Object-pointer and reference conversions run from a derived class toward a
// base, while pointer-to-member conversions run from the base owner toward a
// derived owner. Both rank by proximity, but the target relation is reversed.
inline bool conversionTargetsAreMemberPointers(const ArgumentConversionInfo& lhs, const ArgumentConversionInfo& rhs) {
	const auto is_member_pointer = [](const TypeSpecifierNode* type) {
		if (type == nullptr) {
			return false;
		}
		return type->is_member_function_pointer() || type->is_member_object_pointer() ||
			type->category() == TypeCategory::MemberFunctionPointer ||
			type->category() == TypeCategory::MemberObjectPointer;
	};
	return is_member_pointer(lhs.parameter_type) && is_member_pointer(rhs.parameter_type);
}

// The second standard conversion sequence of a user-defined conversion sequence
// is ranked only when both sequences selected the same conversion function or
// constructor; different conversions stay indistinguishable ([over.ics.rank]/3.3).
inline int compareUserDefinedSecondStandardSequences(const ArgumentConversionInfo& lhs, const ArgumentConversionInfo& rhs) {
	const bool lhs_has_tail = lhs.trailing_standard_rank != ConversionRank::NoMatch;
	const bool rhs_has_tail = rhs.trailing_standard_rank != ConversionRank::NoMatch;
	if (lhs_has_tail && rhs_has_tail) {
		if (lhs.trailing_standard_rank < rhs.trailing_standard_rank) {
			return -1;
		}
		if (lhs.trailing_standard_rank > rhs.trailing_standard_rank) {
			return 1;
		}
	}
	if (lhs.derived_base_pointer_target && rhs.derived_base_pointer_target &&
		lhs.derived_base_pointer_target != rhs.derived_base_pointer_target) {
		if (conversionTargetsAreMemberPointers(lhs, rhs)) {
			return compareDerivedBasePointerTargets(rhs.derived_base_pointer_target, lhs.derived_base_pointer_target);
		}
		return compareDerivedBasePointerTargets(lhs.derived_base_pointer_target, rhs.derived_base_pointer_target);
	}
	if (lhs.parameter_type == nullptr || rhs.parameter_type == nullptr) {
		return 0;
	}
	// [over.ics.rank]/3.2.3: binding an rvalue to an rvalue reference is better
	// than binding it to an lvalue reference, also inside a second sequence.
	if (lhs.parameter_type->is_reference() && rhs.parameter_type->is_reference() &&
		lhs.parameter_type->is_rvalue_reference() != rhs.parameter_type->is_rvalue_reference()) {
		const bool prefer_rvalue_ref = lhs.parameter_type->category() != TypeCategory::Function;
		return lhs.parameter_type->is_rvalue_reference() == prefer_rvalue_ref ? -1 : 1;
	}
	return compareReferenceBindingCvDestinations(*lhs.parameter_type, *rhs.parameter_type);
}

inline int compareArgumentConversionInfo(const TypeSpecifierNode& argument_type, const ArgumentConversionInfo& lhs, const ArgumentConversionInfo& rhs) {
	if (lhs.rank < rhs.rank) {
		return -1;
	}
	if (lhs.rank > rhs.rank) {
		return 1;
	}
	if (lhs.rank == ConversionRank::UserDefined) {
		// A sequence that claims a standard tail must name the conversion it
		// contains; otherwise the tail can never be ranked and the omission is
		// an invariant violation rather than an ambiguity.
		const bool lhs_has_tail = lhs.trailing_standard_rank != ConversionRank::NoMatch;
		const bool rhs_has_tail = rhs.trailing_standard_rank != ConversionRank::NoMatch;
		const bool lhs_missing_identity = lhs_has_tail && !hasUserDefinedConversionIdentity(lhs);
		const bool rhs_missing_identity = rhs_has_tail && !hasUserDefinedConversionIdentity(rhs);
		if (lhs_missing_identity || rhs_missing_identity) {
			throw InternalError("User-defined conversion sequence carries a standard conversion tail without a selected conversion function or constructor identity");
		}
		// Different conversion functions or constructors are indistinguishable
		// ([over.ics.rank]/3.3), so no tie-breaker may order their tails.
		if (!sameUserDefinedConversionIdentity(lhs, rhs)) {
			return 0;
		}
		const int second_sequence_comparison = compareUserDefinedSecondStandardSequences(lhs, rhs);
		if (second_sequence_comparison != 0) {
			return second_sequence_comparison;
		}
	}
	if (lhs.rank == ConversionRank::Promotion &&
		lhs.parameter_type != nullptr && rhs.parameter_type != nullptr) {
		const std::optional<int> enum_promotion_comparison =
			tryCompareFixedEnumPromotionTargets(
				argument_type,
				*lhs.parameter_type,
				*rhs.parameter_type);
		if (enum_promotion_comparison.has_value() &&
			*enum_promotion_comparison != 0) {
			return *enum_promotion_comparison;
		}
	}

	if (lhs.rank != ConversionRank::UserDefined && lhs.derived_base_pointer_target && rhs.derived_base_pointer_target &&
		lhs.derived_base_pointer_target != rhs.derived_base_pointer_target) {
		if (conversionTargetsAreMemberPointers(lhs, rhs)) {
			return compareDerivedBasePointerTargets(rhs.derived_base_pointer_target, lhs.derived_base_pointer_target);
		}
		return compareDerivedBasePointerTargets(lhs.derived_base_pointer_target, rhs.derived_base_pointer_target);
	}

	if (lhs.parameter_type != nullptr && rhs.parameter_type != nullptr) {
		const int qualification_comparison = compareQualificationConversionDestinations(
			argument_type,
			*lhs.parameter_type,
			*rhs.parameter_type);
		if (qualification_comparison != 0) {
			return qualification_comparison;
		}
	}

	if (lhs.rank != ConversionRank::ExactMatch ||
		lhs.parameter_type == nullptr || rhs.parameter_type == nullptr) {
		return 0;
	}

	const TypeSpecifierNode& lhs_param = *lhs.parameter_type;
	const TypeSpecifierNode& rhs_param = *rhs.parameter_type;

	if (!isSameTypeIgnoringTopLevelCvAndRef(lhs_param, rhs_param)) {
		return 0;
	}

	// [over.ics.rank]/3.2.6: when two reference bindings refer to types that
	// differ only in top-level cv-qualification, binding to the less
	// cv-qualified referenced type is better.  This is what lets T& beat
	// const T& for an lvalue argument now that adding a top-level cv-qualifier
	// through reference binding is ranked as an identity conversion.
	const int reference_cv_comparison = compareReferenceBindingCvDestinations(lhs_param, rhs_param);
	if (reference_cv_comparison != 0) {
		return reference_cv_comparison;
	}

	if (!isRvalueLikeArgumentForReferenceBinding(argument_type)) {
		return 0;
	}

	const bool lhs_is_rvalue_ref = lhs_param.is_rvalue_reference();
	const bool rhs_is_rvalue_ref = rhs_param.is_rvalue_reference();
	const bool lhs_is_const_lvalue_ref = lhs_param.is_lvalue_reference() && lhs_param.is_const();
	const bool rhs_is_const_lvalue_ref = rhs_param.is_lvalue_reference() && rhs_param.is_const();

	if (lhs_is_rvalue_ref && rhs_is_const_lvalue_ref) {
		return -1;
	}
	if (rhs_is_rvalue_ref && lhs_is_const_lvalue_ref) {
		return 1;
	}

	return 0;
}

struct ConversionInfoComparison {
	bool lhs_is_better = false;
	bool lhs_is_worse = false;
};

inline ConversionInfoComparison compareConversionInfoLists(
	std::span<const TypeSpecifierNode> argument_types,
	std::span<const ArgumentConversionInfo> lhs_infos,
	std::span<const ArgumentConversionInfo> rhs_infos) {
	ConversionInfoComparison comparison;
	const size_t count = std::min(argument_types.size(), std::min(lhs_infos.size(), rhs_infos.size()));
	for (size_t i = 0; i < count; ++i) {
		const int arg_comparison = compareArgumentConversionInfo(argument_types[i], lhs_infos[i], rhs_infos[i]);
		if (arg_comparison < 0) {
			comparison.lhs_is_better = true;
		} else if (arg_comparison > 0) {
			comparison.lhs_is_worse = true;
		}
	}
	return comparison;
}

// Build a unified conversion plan for two primitive TypeCategory values.
// Returns both the ConversionRank (for overload resolution) and the
// StandardConversionKind (for semantic annotation) in a single call.
// Implements C++20 [conv], [conv.prom], [conv.rank] rules.
inline ConversionPlan buildConversionPlan(TypeCategory from_category, TypeCategory to_category) {
	// Exact match (including Struct==Struct — same type, different struct variants
	// are handled by the TypeSpecifierNode overload which has type_index).
	if (from_category == to_category) {
		return ConversionPlan::exact_match();
	}

	// --- Target is bool: BooleanConversion [conv.bool] ---
	if (to_category == TypeCategory::Bool) {
		// nullptr_t is not an ordinary conversion to bool for overload resolution.
		if (isIntegralType(from_category) || isFloatingPointType(from_category) || from_category == TypeCategory::Enum) {
			return {ConversionRank::Conversion, StandardConversionKind::BooleanConversion, true};
		}
		if (from_category == TypeCategory::Struct) {
			// Struct → Bool: fall through to user-defined conversion check below (operator bool()).
		} else {
			return ConversionPlan::no_match();
		}
	}

	// --- Source is bool ---
	if (from_category == TypeCategory::Bool) {
		// Bool -> int is integral promotion [conv.prom]/6
		if (to_category == TypeCategory::Int) {
			return {ConversionRank::Promotion, StandardConversionKind::IntegralPromotion, true};
		}
		// Bool -> other integral type is integral conversion
		if (isIntegralType(to_category)) {
			return {ConversionRank::Conversion, StandardConversionKind::IntegralConversion, true};
		}
		// Bool -> floating-point is floating-integral conversion
		if (isFloatingPointType(to_category)) {
			return {ConversionRank::Conversion, StandardConversionKind::FloatingIntegralConversion, true};
		}
		if (to_category == TypeCategory::Struct) {
			// Bool → Struct: fall through to user-defined conversion check below (converting constructor).
		} else {
			return ConversionPlan::no_match();
		}
	}

	// --- Integral -> Integral ---
	if (isIntegralType(from_category) && isIntegralType(to_category)) {
		const int INT_RANK = 3; // rank of int/unsigned int in get_integer_rank()
		const int from_rank = get_integer_rank(from_category);

		// C++20 [conv.prom]: the target of integral promotion is determined from
		// the source type and target data model.  int and unsigned int share an
		// integer conversion rank, but only promote_integer_type(from_category)
		// is a promotion target; conversion to the other type is an integral
		// conversion and therefore ranks lower in overload resolution.
		if (from_rank < INT_RANK &&
			to_category == promote_integer_type(from_category)) {
			return {ConversionRank::Promotion, StandardConversionKind::IntegralPromotion, true};
		}
		return {ConversionRank::Conversion, StandardConversionKind::IntegralConversion, true};
	}

	// --- Floating-point promotion: float -> double [conv.fpprom] ---
	if (from_category == TypeCategory::Float && to_category == TypeCategory::Double) {
		return {ConversionRank::Promotion, StandardConversionKind::FloatingPromotion, true};
	}

	// --- Floating-point -> Floating-point ---
	if (isFloatingPointType(from_category) && isFloatingPointType(to_category)) {
		return {ConversionRank::Conversion, StandardConversionKind::FloatingConversion, true};
	}

	// --- Integral -> Floating-point ---
	if (isIntegralType(from_category) && isFloatingPointType(to_category)) {
		return {ConversionRank::Conversion, StandardConversionKind::FloatingIntegralConversion, true};
	}

	// --- Floating-point -> Integral ---
	if (isFloatingPointType(from_category) && isIntegralType(to_category)) {
		return {ConversionRank::Conversion, StandardConversionKind::FloatingIntegralConversion, true};
	}

	// --- Unscoped enum -> integer/floating-point [conv.prom]/4, [conv.integral] ---
	if (from_category == TypeCategory::Enum) {
		if (to_category == TypeCategory::Int) {
			return {ConversionRank::Promotion, StandardConversionKind::IntegralPromotion, true};
		}
		if (isIntegralType(to_category)) {
			return {ConversionRank::Conversion, StandardConversionKind::IntegralConversion, true};
		}
		if (isFloatingPointType(to_category)) {
			return {ConversionRank::Conversion, StandardConversionKind::FloatingIntegralConversion, true};
		}
		// Enum → Struct: falls through to user-defined conversion check below.
		// Enum → Enum (different types): falls through to no_match() at end; no implicit conversion in C++.
	}

	// Note: Integer to unscoped enum is NOT an implicit conversion in C++11+.
	// It requires a static_cast. Do NOT add a conversion path here.

	// --- User-defined conversions ---
	// Struct-to-primitive: optimistically assume conversion operator exists, CodeGen will verify
	if (from_category == TypeCategory::Struct && to_category != TypeCategory::Struct) {
		return {ConversionRank::UserDefined, StandardConversionKind::UserDefined, true};
	}
	// Primitive-to-struct: converting constructors
	if (to_category == TypeCategory::Struct && from_category != TypeCategory::Struct) {
		return {ConversionRank::UserDefined, StandardConversionKind::UserDefined, true};
	}

	// No valid conversion
	return ConversionPlan::no_match();
}

inline std::pair<TypeId, CVQualifier> stripCanonicalTopCv(
	const CanonicalTypeTable& table,
	TypeId type) {
	CanonicalTypeNode node = table.node(type);
	CVQualifier qualifiers = CVQualifier::None;
	while (node.kind == CanonicalTypeKind::Qualified) {
		qualifiers |= node.qualifiers;
		type = node.child;
		node = table.node(type);
	}
	return {type, qualifiers};
}

inline TypeId canonicalFunctionPointerTarget(const CanonicalTypeTable& table, TypeId type) {
	TypeId current = stripCanonicalTopCv(table, type).first;
	if (table.node(current).kind != CanonicalTypeKind::Pointer) {
		return {};
	}
	while (table.node(current).kind == CanonicalTypeKind::Pointer) {
		current = stripCanonicalTopCv(table, table.node(current).child).first;
	}
	return table.node(current).kind == CanonicalTypeKind::Function ? current : TypeId{};
}

inline ConversionPlan buildCanonicalStructuralConversionPlan(
	CanonicalTypeTable& table,
	TypeId source_type,
	TypeId target_type) {
	if (!source_type || !target_type) {
		return ConversionPlan::no_match();
	}
	if (source_type == target_type) {
		return ConversionPlan::exact_match();
	}

	auto compatibleFunctionTarget = [&table](TypeId source, TypeId target) {
		const CanonicalTypeNode source_function = table.node(source);
		const CanonicalTypeNode target_function = table.node(target);
		if (source_function.kind != CanonicalTypeKind::Function ||
			target_function.kind != CanonicalTypeKind::Function ||
			source_function.child != target_function.child ||
			source_function.builtin != target_function.builtin ||
			source_function.qualifiers != target_function.qualifiers) {
			return false;
		}
		const uint8_t source_flags = static_cast<uint8_t>(source_function.flags);
		const uint8_t target_flags = static_cast<uint8_t>(target_function.flags);
		const uint8_t noexcept_flag =
			static_cast<uint8_t>(CanonicalTypeNodeFlags::NoexceptFunction);
		const bool source_is_noexcept = (source_flags & noexcept_flag) != 0;
		const bool target_is_noexcept = (target_flags & noexcept_flag) != 0;
		if (target_is_noexcept && !source_is_noexcept) {
			return false;
		}
		if ((source_flags & ~noexcept_flag) != (target_flags & ~noexcept_flag) ||
			table.functionDependentNoexcept(source) !=
				table.functionDependentNoexcept(target)) {
			return false;
		}
		TypeId source_parameter = table.functionParameters(source);
		TypeId target_parameter = table.functionParameters(target);
		while (source_parameter && target_parameter) {
			if (table.functionParameterType(source_parameter) !=
				table.functionParameterType(target_parameter)) {
				return false;
			}
			source_parameter = table.functionParameterNext(source_parameter);
			target_parameter = table.functionParameterNext(target_parameter);
		}
		return !source_parameter && !target_parameter;
	};
	auto isBuiltin = [&table](TypeId type, CanonicalBuiltinKind builtin) {
		const TypeId unqualified = stripCanonicalTopCv(table, type).first;
		const CanonicalTypeNode node = table.node(unqualified);
		return node.kind == CanonicalTypeKind::Builtin && node.builtin == builtin;
	};
	while (table.node(source_type).kind == CanonicalTypeKind::LValueReference ||
		table.node(source_type).kind == CanonicalTypeKind::RValueReference) {
		source_type = table.node(source_type).child;
	}
	while (table.node(target_type).kind == CanonicalTypeKind::LValueReference ||
		table.node(target_type).kind == CanonicalTypeKind::RValueReference) {
		// Reference binding needs value-category and materialization facts that
		// are not represented by this TypeId-only structural conversion slice.
		return ConversionPlan::no_match();
	}
	if (source_type == target_type) {
		return ConversionPlan::exact_match();
	}

	if (isBuiltin(source_type, CanonicalBuiltinKind::Nullptr)) {
		const CanonicalTypeNode target =
			table.node(stripCanonicalTopCv(table, target_type).first);
		if (target.kind == CanonicalTypeKind::Pointer ||
			target.kind == CanonicalTypeKind::MemberObjectPointer ||
			target.kind == CanonicalTypeKind::MemberFunctionPointer) {
			return {ConversionRank::Conversion,
				StandardConversionKind::PointerConversion, true};
		}
	}

	if (isBuiltin(target_type, CanonicalBuiltinKind::Bool)) {
		const CanonicalTypeNode source =
			table.node(stripCanonicalTopCv(table, source_type).first);
		if (source.kind == CanonicalTypeKind::Pointer ||
			source.kind == CanonicalTypeKind::MemberObjectPointer ||
			source.kind == CanonicalTypeKind::MemberFunctionPointer ||
			source.kind == CanonicalTypeKind::Array ||
			source.kind == CanonicalTypeKind::Function) {
			return {ConversionRank::PointerToBoolean,
				StandardConversionKind::BooleanConversion, true};
		}
	}

	const CanonicalTypeNode unqualified_source_node =
		table.node(stripCanonicalTopCv(table, source_type).first);
	const CanonicalTypeNode unqualified_target_node =
		table.node(stripCanonicalTopCv(table, target_type).first);
	if (unqualified_source_node.kind == CanonicalTypeKind::Builtin &&
		unqualified_target_node.kind == CanonicalTypeKind::Builtin) {
		const std::optional<TypeCategory> source_category =
			canonicalBuiltinToTypeCategory(unqualified_source_node.builtin);
		const std::optional<TypeCategory> target_category =
			canonicalBuiltinToTypeCategory(unqualified_target_node.builtin);
		if (source_category.has_value() && target_category.has_value()) {
			const ConversionPlan arithmetic_plan = buildConversionPlan(
				*source_category, *target_category);
			if (arithmetic_plan.is_valid) {
				return arithmetic_plan;
			}
		}
	}

	StandardConversionKind decay_kind = StandardConversionKind::None;
	const auto [unqualified_source, source_qualifiers] =
		stripCanonicalTopCv(table, source_type);
	const CanonicalTypeNode source_node = table.node(unqualified_source);
	if (source_node.kind == CanonicalTypeKind::Array) {
		TypeId element_type = source_node.child;
		if (source_qualifiers != CVQualifier::None) {
			element_type = table.qualify(element_type, source_qualifiers);
		}
		source_type = table.pointer(element_type);
		decay_kind = StandardConversionKind::ArrayToPointer;
	} else if (source_node.kind == CanonicalTypeKind::Function) {
		source_type = table.pointer(unqualified_source);
		decay_kind = StandardConversionKind::FunctionToPointer;
	}

	const CanonicalTypeNode source_pointer =
		table.node(stripCanonicalTopCv(table, source_type).first);
	const CanonicalTypeNode target_pointer =
		table.node(stripCanonicalTopCv(table, target_type).first);
	if (source_pointer.kind == CanonicalTypeKind::Pointer &&
		target_pointer.kind == CanonicalTypeKind::Pointer) {
		const CVQualifier source_pointer_cv =
			stripCanonicalTopCv(table, source_type).second;
		const CVQualifier target_pointer_cv =
			stripCanonicalTopCv(table, target_type).second;
		const TypeId source_function =
			stripCanonicalTopCv(table, source_pointer.child).first;
		const TypeId target_function =
			stripCanonicalTopCv(table, target_pointer.child).first;
		if (table.node(source_function).kind == CanonicalTypeKind::Function &&
			table.node(target_function).kind == CanonicalTypeKind::Function &&
			compatibleFunctionTarget(source_function, target_function)) {
			if (decay_kind != StandardConversionKind::None) {
				const bool needs_qualification_adjustment =
					source_function != target_function ||
					source_pointer_cv != target_pointer_cv;
				return {
					needs_qualification_adjustment
						? ConversionRank::QualificationAdjustment
						: ConversionRank::ExactMatch,
					decay_kind,
					true};
			}
			return ConversionPlan::qualification_adjustment();
		}
		const TypeId source_pointee =
			stripCanonicalTopCv(table, source_pointer.child).first;
		const auto [target_pointee, target_pointee_cv] =
			stripCanonicalTopCv(table, target_pointer.child);
		const CanonicalTypeNode source_pointee_node = table.node(source_pointee);
		const CanonicalTypeNode target_pointee_node = table.node(target_pointee);
		const CVQualifier source_object_cv = canonicalTopObjectCv(table, source_pointer.child);
		// A source pointee that is already cv void still needs the ordinary
		// pointer cv comparison below; only a conversion to cv void from another
		// object type is a pointer conversion.
		if (source_pointee_node.kind != CanonicalTypeKind::Function &&
			!isBuiltin(source_pointer.child, CanonicalBuiltinKind::Void) &&
			target_pointee_node.kind == CanonicalTypeKind::Builtin &&
			target_pointee_node.builtin == CanonicalBuiltinKind::Void &&
			(static_cast<uint8_t>(source_object_cv) &
				~static_cast<uint8_t>(target_pointee_cv)) == 0) {
			return {ConversionRank::Conversion,
				decay_kind == StandardConversionKind::None
					? StandardConversionKind::PointerConversion
					: decay_kind,
				true};
		}
	}

	std::vector<CVQualifier> target_intermediate_pointer_cv;
	size_t pointer_depth = 0;
	bool qualification_changed = false;
	TypeId from = source_type;
	TypeId to = target_type;
	for (;;) {
		const auto [from_unqualified, from_cv] = stripCanonicalTopCv(table, from);
		const auto [to_unqualified, to_cv] = stripCanonicalTopCv(table, to);
		const CanonicalTypeNode from_node = table.node(from_unqualified);
		const CanonicalTypeNode to_node = table.node(to_unqualified);
		if (pointer_depth != 0) {
			const bool added_qualification =
				(static_cast<uint8_t>(from_cv) &
					~static_cast<uint8_t>(to_cv)) == 0;
			if (!added_qualification) {
				return ConversionPlan::no_match();
			}
			if (from_cv != to_cv) {
				qualification_changed = true;
				for (size_t index = 0; index + 1 < pointer_depth; ++index) {
					if ((static_cast<uint8_t>(target_intermediate_pointer_cv[index]) &
						static_cast<uint8_t>(CVQualifier::Const)) == 0) {
						return ConversionPlan::no_match();
					}
				}
			}
		}
		if (from_node.kind != to_node.kind) {
			return ConversionPlan::no_match();
		}
		switch (from_node.kind) {
		case CanonicalTypeKind::Pointer:
			if (pointer_depth != 0) {
				target_intermediate_pointer_cv.push_back(to_cv);
			}
			++pointer_depth;
			from = from_node.child;
			to = to_node.child;
			break;
		case CanonicalTypeKind::Array:
			if (from_node.array_extent != to_node.array_extent ||
				from_node.flags != to_node.flags) {
				return ConversionPlan::no_match();
			}
			from = from_node.child;
			to = to_node.child;
			break;
		case CanonicalTypeKind::Builtin:
			if (from_node.builtin != to_node.builtin) {
				return ConversionPlan::no_match();
			}
			if (decay_kind != StandardConversionKind::None) {
				return {
					qualification_changed
						? ConversionRank::QualificationAdjustment
						: ConversionRank::ExactMatch,
					decay_kind,
					true};
			}
			return qualification_changed
				? ConversionPlan::qualification_adjustment()
				: ConversionPlan::exact_match();
		case CanonicalTypeKind::Record:
		case CanonicalTypeKind::Enum:
		case CanonicalTypeKind::TemplateParameter:
			if (from_unqualified != to_unqualified ||
				from_node.array_extent != to_node.array_extent) {
				return ConversionPlan::no_match();
			}
			if (decay_kind != StandardConversionKind::None) {
				return {
					qualification_changed
						? ConversionRank::QualificationAdjustment
						: ConversionRank::ExactMatch,
					decay_kind,
					true};
			}
			return qualification_changed
				? ConversionPlan::qualification_adjustment()
				: ConversionPlan::exact_match();
		case CanonicalTypeKind::MemberObjectPointer:
			if (table.memberPointerOwner(from_unqualified) !=
				table.memberPointerOwner(to_unqualified)) {
				return ConversionPlan::no_match();
			}
			++pointer_depth;
			from = from_node.child;
			to = to_node.child;
			break;
		default:
			// Dependent/template composite payloads need their own TypeId
			// conversion rules before this slice can safely compare them.
			if (from_unqualified == to_unqualified) {
				if (decay_kind != StandardConversionKind::None) {
					return {
						qualification_changed
							? ConversionRank::QualificationAdjustment
							: ConversionRank::ExactMatch,
						decay_kind,
						true};
				}
				return qualification_changed
					? ConversionPlan::qualification_adjustment()
					: ConversionPlan::exact_match();
			}
			if (from_node.kind == CanonicalTypeKind::Function &&
				to_node.kind == CanonicalTypeKind::Function &&
				decay_kind == StandardConversionKind::FunctionToPointer &&
				compatibleFunctionTarget(from_unqualified, to_unqualified)) {
				return {ConversionRank::Conversion,
					StandardConversionKind::FunctionToPointer, true};
			}
			if (from_node.kind == CanonicalTypeKind::MemberFunctionPointer &&
				to_node.kind == CanonicalTypeKind::MemberFunctionPointer) {
				const CanonicalTypeNode source_member = table.node(from_unqualified);
				const CanonicalTypeNode target_member = table.node(to_unqualified);
				if (table.memberPointerOwner(from_unqualified) !=
					table.memberPointerOwner(to_unqualified) ||
					!compatibleFunctionTarget(
						stripCanonicalTopCv(table, source_member.child).first,
						stripCanonicalTopCv(table, target_member.child).first)) {
					return ConversionPlan::no_match();
				}
				return ConversionPlan::qualification_adjustment();
			}
			return ConversionPlan::no_match();
		}
	}
}

// Resolve Enum to its underlying integer category.
// Returns the category unchanged if it is not an enum or the TypeIndex is invalid.
inline TypeCategory resolveEnumUnderlyingTypeCategory(TypeIndex type_index) {
	TypeCategory cat = type_index.category();
	if (cat == TypeCategory::Enum && type_index.is_valid()) {
		if (const EnumTypeInfo* ei = getTypeInfo(type_index).getEnumInfo())
			return ei->underlying_type;
	}
	return cat;
}

// Check if one type can be implicitly converted to another.
// Returns the conversion rank. Delegates to buildConversionPlan() for the
// unified conversion logic.
inline TypeConversionResult can_convert_type(TypeCategory from, TypeCategory to) {
	return buildConversionPlan(from, to).toResult();
}

inline TypeConversionResult can_convert_type(const TypeSpecifierNode& from, const TypeSpecifierNode& to);
inline std::optional<ConversionPlan> tryBuildCanonicalProjectableConversionPlan(
	const TypeSpecifierNode& from,
	const TypeSpecifierNode& to,
	ValueCategory source_category);
inline std::optional<ConversionPlan> tryBuildCanonicalConversionValueTailPlan(CanonicalTypeTable& table, TypeId return_type,
	TypeId target_type, bool& use_compatibility);
inline std::optional<ConversionPlan> tryBuildCanonicalConversionFunctionTailPlan(const TypeSpecifierNode& return_type, const TypeSpecifierNode& target_type,
	ValueCategory source_category);

struct UserDefinedConversionOperatorSelection {
	const FunctionDeclarationNode* function = nullptr;
	const TemplateFunctionDeclarationNode* conversion_template = nullptr;
	TypeIndex compatibility_declaring_type_index{};
	TypeId declaring_type{};
	// Canonical declaration key published by the declaring class's schema and
	// substituted with that class's template arguments. Empty when no canonical
	// target exists, so the selection stays unkeyed.
	TypeId declaration_signature{};
	// Interned canonical key of the conversion function template specialization:
	// template declaration, declaring class specialization when the member
	// pattern was cloned, plus deduced arguments. Empty when the selection has
	// no recoverable specialization key.
	TypeId template_specialization{};
	StandardConversionKind trailing_standard_kind = StandardConversionKind::None;
	ConversionRank trailing_standard_rank = ConversionRank::NoMatch;
	// Base target of a derived-to-base second sequence, kept so the tail can be
	// ranked against another sequence that uses the same conversion function.
	TypeId trailing_base_target{};
	CVQualifier member_cv_qualifier = CVQualifier::None;
	AccessSpecifier access = AccessSpecifier::Public;
	bool ambiguous = false;
};

// Ref-qualified conversion operators are viable only for a matching source
// value category: & requires an lvalue, && requires an xvalue or prvalue.
inline bool canonicalConversionOperatorAllowsValueCategory(ReferenceQualifier ref_qualifier, ValueCategory value_category) {
	switch (ref_qualifier) {
	case ReferenceQualifier::LValueReference:
		return value_category == ValueCategory::LValue;
	case ReferenceQualifier::RValueReference:
		return value_category != ValueCategory::LValue;
	case ReferenceQualifier::None:
		return true;
	}
	return true;
}

// A conversion operator is declared by its target type and its cv/ref
// qualification; its schema already publishes both as canonical facts. The
// resulting function-type key is a durable declaration identity even when the
// full member signature cannot be imported (for example an alias-dependent
// result). A schema without a canonical target keeps no identity.
inline TypeId makeCanonicalConversionOperatorDeclarationKey(CanonicalTypeTable& table, TypeId conversion_target,
	CVQualifier cv_qualifier, ReferenceQualifier ref_qualifier) {
	if (!conversion_target) {
		return {};
	}
	CanonicalTypeTransaction transaction(table);
	const TypeId declaration = table.function(conversion_target, {}, false, cv_qualifier, ref_qualifier,
		false, CanonicalCallingConvention::Default, CanonicalDllLinkage::None, ExprId{});
	transaction.commit();
	return declaration;
}

inline TypeId makeCanonicalConversionOperatorDeclarationKey(CanonicalTypeTable& table, const CanonicalMemberFunction& schema) {
	return makeCanonicalConversionOperatorDeclarationKey(table, schema.conversion_target, schema.cv_qualifier, schema.ref_qualifier);
}

// A conversion function is identified by its published canonical declaration
// key or by its template specialization key. A selection with neither keeps no
// identity and therefore no standard tail: the sequence stays unordered
// instead of being ranked against a conversion it may not actually share.
inline UserDefinedConversionIdentity makeUserDefinedConversionFunctionIdentity(const UserDefinedConversionOperatorSelection& selection) {
	UserDefinedConversionIdentity identity;
	if (selection.conversion_template != nullptr || selection.template_specialization) {
		if (selection.template_specialization) {
			identity.kind = UserDefinedConversionIdentity::Kind::ConversionFunctionTemplate;
			identity.template_specialization = selection.template_specialization;
		}
		return identity;
	}
	if (selection.declaring_type && selection.declaration_signature) {
		identity.kind = UserDefinedConversionIdentity::Kind::CanonicalMemberFunction;
		identity.owner = selection.declaring_type;
		identity.declaration = selection.declaration_signature;
	}
	return identity;
}

// A selected conversion function carries the standard tail from its result to
// the destination as well as the function identity that tail may be compared
// under. Both travel on the plan so [over.ics.rank]/3.3 can tell a shared
// conversion function from two different ones. A conversion function template
// specialization publishes its interned declaration-plus-arguments key, and a
// selection without that key stays unordered here.
inline ConversionPlan makeUserDefinedConversionFunctionPlan(const UserDefinedConversionOperatorSelection& selection) {
	ConversionPlan plan{ConversionRank::UserDefined, StandardConversionKind::UserDefined, true};
	plan.user_defined_identity = makeUserDefinedConversionFunctionIdentity(selection);
	if (hasUserDefinedConversionIdentity(plan.user_defined_identity)) {
		plan.trailing_standard_rank = selection.trailing_standard_rank;
		plan.derived_base_pointer_target = selection.trailing_base_target;
	}
	return plan;
}

// A selected converting constructor produces a prvalue of its own class, so the
// second standard conversion sequence reaches the parameter as an identity
// binding. The identity and that tail are set together for the same reason.
inline ConversionPlan makeUserDefinedConstructorConversionPlan(const UserDefinedConversionIdentity& identity) {
	ConversionPlan plan{ConversionRank::UserDefined, StandardConversionKind::UserDefined, true};
	plan.user_defined_identity = identity;
	if (hasUserDefinedConversionIdentity(identity)) {
		plan.trailing_standard_rank = ConversionRank::ExactMatch;
	}
	return plan;
}

inline std::optional<UserDefinedConversionOperatorSelection>
trySelectCanonicalUserDefinedConversionOperator(TypeId source_type_id, const TypeSpecifierNode& target_type, bool allow_explicit,
	ValueCategory source_value_category);

// Shared implementation: walks base_classes recursively and tests for derivation.
// When public_only is true, only Public inheritance paths are considered.
inline bool isTransitivelyDerivedFromImpl(TypeIndex source_idx, TypeIndex base_idx, bool public_only) {
	if (!source_idx.is_valid() || !base_idx.is_valid())
		return false;
	const TypeInfo* source_type = tryGetTypeInfo(source_idx);
	if (!source_type)
		return false;
	const StructTypeInfo* source = source_type->getStructInfo();
	if (!source)
		return false;
	for (const auto& b : source->base_classes) {
		if (public_only && b.access != AccessSpecifier::Public)
			continue;
		if (b.type_index == base_idx)
			return true;
		if (isTransitivelyDerivedFromImpl(b.type_index, base_idx, public_only))
			return true;
	}
	return false;
}

// Check if source_idx is transitively derived from base_idx through public bases only.
// Per C++20 [conv.ptr]/3, implicit derived-to-base conversions require the base to be
// accessible, so private/protected inheritance paths are excluded.
inline bool isTransitivelyDerivedFrom(TypeIndex source_idx, TypeIndex base_idx) {
	return isTransitivelyDerivedFromImpl(source_idx, base_idx, /*public_only=*/true);
}

// Like isTransitivelyDerivedFrom, but ignores access specifiers. Useful to
// distinguish "unrelated types" from "related but inaccessible base" so the
// caller can emit an access-specific diagnostic per C++20 [conv.ptr]/3.
inline bool isTransitivelyDerivedFromAnyAccess(TypeIndex source_idx, TypeIndex base_idx) {
	return isTransitivelyDerivedFromImpl(source_idx, base_idx, /*public_only=*/false);
}

// Relationship between a complete derived object and a requested base subobject.
// Keep this classification separate from the byte-offset lookup: a first-match
// walk is incorrect for ambiguous diamonds and for virtual bases.
enum class DerivedBaseConversionKind : uint8_t {
	NotRelated,
	Inaccessible,
	UniquePublicNonVirtual,
	PublicVirtual,
	Ambiguous,
};

enum class BaseSubobjectAccess : uint8_t { PublicOnly, IgnoreAccess };

struct DerivedBaseConversionInfo {
	DerivedBaseConversionKind kind = DerivedBaseConversionKind::NotRelated;
};

// Classify all inheritance paths from derived_idx to base_idx.  A virtual base
// is recorded by type rather than by path because a virtual base subobject is
// shared by a diamond.  A non-virtual path and a virtual path still describe
// different possible subobjects and are therefore ambiguous.
inline DerivedBaseConversionInfo classifyDerivedBaseConversion(
	TypeIndex derived_idx,
	TypeIndex base_idx,
	TypeIndex access_context_idx) {
	if (!derived_idx.is_valid() || !base_idx.is_valid())
		return {};
	if (derived_idx == base_idx)
		return {DerivedBaseConversionKind::UniquePublicNonVirtual};

	const TypeInfo* derived_type_info = tryGetTypeInfo(derived_idx);
	const StructTypeInfo* derived_struct =
		derived_type_info ? derived_type_info->getStructInfo() : nullptr;
	if (!derived_struct)
		return {};

	bool saw_inaccessible = false;
	uint32_t non_virtual_path_count = 0;
	uint32_t public_non_virtual_path_count = 0;
	std::vector<TypeIndex> public_virtual_subobjects;
	std::vector<TypeIndex> inaccessible_virtual_subobjects;
	auto grants_friend_access = [access_context_idx](const StructTypeInfo& owner) {
		if (!owner.declaration_node) {
			return false;
		}
		const TypeInfo* access_context_info = tryGetTypeInfo(access_context_idx);
		const StructTypeInfo* access_context_struct = access_context_info != nullptr
			? access_context_info->getStructInfo()
			: nullptr;
		if (access_context_struct == nullptr ||
			access_context_struct->declaration_node == nullptr) {
			return false;
		}
		const StructDeclarationNode* access_context_declaration =
			access_context_struct->declaration_node;
		const StructDeclarationNode* access_context_pattern =
			access_context_declaration->injected_class_pattern_declaration();
		const StructDeclarationNode* access_context_template =
			access_context_pattern != nullptr
				? access_context_pattern
				: access_context_declaration;
		for (const ASTNode& friend_node : owner.declaration_node->friend_declarations()) {
			if (!friend_node.is<FriendDeclarationNode>()) {
				continue;
			}
			const FriendDeclarationNode& friend_declaration =
				friend_node.as<FriendDeclarationNode>();
			if (friend_declaration.kind() != FriendKind::Class &&
				friend_declaration.kind() != FriendKind::TemplateClass) {
				continue;
			}
			if (friend_declaration.class_type_index().is_valid() &&
				friend_declaration.class_type_index() == access_context_idx) {
				return true;
			}
			if (friend_declaration.class_declaration() != nullptr &&
				(friend_declaration.class_declaration() == access_context_declaration ||
				 friend_declaration.class_declaration() == access_context_pattern)) {
				return true;
			}
			if (friend_declaration.kind() == FriendKind::TemplateClass &&
				friend_declaration.class_template_decl_id() &&
				access_context_template->has_template_decl_id() &&
				access_context_template->template_decl_id() ==
					friend_declaration.class_template_decl_id()) {
				return true;
			}
		}
		return false;
	};

	auto contains_virtual_subobject = [&](TypeIndex type_index) {
		return std::find(public_virtual_subobjects.begin(), public_virtual_subobjects.end(), type_index) !=
			public_virtual_subobjects.end();
	};
	auto contains_inaccessible_virtual_subobject = [&](TypeIndex type_index) {
		return std::find(inaccessible_virtual_subobjects.begin(), inaccessible_virtual_subobjects.end(), type_index) !=
			inaccessible_virtual_subobjects.end();
	};
	auto base_edge_is_accessible = [&](const StructTypeInfo& owner, AccessSpecifier access) {
		if (access == AccessSpecifier::Public) {
			return true;
		}
		if (!access_context_idx.is_valid() || !owner.own_type_index_.has_value()) {
			return false;
		}

		const TypeIndex owner_type_idx = *owner.own_type_index_;
		if (access_context_idx.index() == owner_type_idx.index()) {
			return true;
		}
		if (grants_friend_access(owner)) {
			return true;
		}
		return access == AccessSpecifier::Protected &&
			isTransitivelyDerivedFromAnyAccess(access_context_idx, owner_type_idx);
	};

	auto visit = [&](const auto& self,
					const StructTypeInfo* current_struct,
					int64_t current_offset,
					bool public_path,
					bool virtual_path) -> void {
		if (!current_struct)
			return;
		for (const auto& base : current_struct->base_classes) {
			const bool next_public_path =
				public_path && base_edge_is_accessible(*current_struct, base.access);
			const bool next_virtual_path = virtual_path || base.is_virtual;
			const int64_t base_offset = current_offset + static_cast<int64_t>(base.offset);
			if (base.type_index == base_idx) {
				if (!next_public_path) {
					saw_inaccessible = true;
					if (next_virtual_path) {
						if (!contains_inaccessible_virtual_subobject(base_idx))
							inaccessible_virtual_subobjects.push_back(base_idx);
					} else {
						++non_virtual_path_count;
					}
				} else if (next_virtual_path) {
					if (!contains_virtual_subobject(base_idx))
						public_virtual_subobjects.push_back(base_idx);
				} else {
					++non_virtual_path_count;
					++public_non_virtual_path_count;
				}
			}

			const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
			const StructTypeInfo* base_struct =
				base_type_info ? base_type_info->getStructInfo() : nullptr;
			self(self, base_struct, base_offset, next_public_path, next_virtual_path);
		}
	};

	visit(visit, derived_struct, 0, true, false);

	if (non_virtual_path_count > 1 ||
		(!public_virtual_subobjects.empty() &&
		 (non_virtual_path_count != 0 || !inaccessible_virtual_subobjects.empty()))) {
		return {DerivedBaseConversionKind::Ambiguous};
	}
	if (public_non_virtual_path_count == 1 && non_virtual_path_count == 1)
		return {DerivedBaseConversionKind::UniquePublicNonVirtual};
	if (!public_virtual_subobjects.empty())
		return {DerivedBaseConversionKind::PublicVirtual};
	if (saw_inaccessible)
		return {DerivedBaseConversionKind::Inaccessible};
	return {};
}

inline DerivedBaseConversionInfo classifyDerivedBaseConversion(
	TypeIndex derived_idx,
	TypeIndex base_idx) {
	return classifyDerivedBaseConversion(derived_idx, base_idx, TypeIndex{});
}

inline bool hasUsablePublicDerivedBaseConversion(TypeIndex derived_idx, TypeIndex base_idx) {
	const DerivedBaseConversionKind kind =
		classifyDerivedBaseConversion(derived_idx, base_idx).kind;
	return kind == DerivedBaseConversionKind::UniquePublicNonVirtual ||
		kind == DerivedBaseConversionKind::PublicVirtual;
}

struct CanonicalBaseGraphEdgeView {
	uint32_t target;
	CanonicalAccess access;
	CanonicalRecordBaseFlags flags;
};

template<typename HasSchema, typename DirectBaseCount, typename DirectBaseAt>
inline std::optional<DerivedBaseConversionKind> classifyCanonicalBaseSubobjectGraph(
	uint32_t derived_id,
	uint32_t base_id,
	const HasSchema& has_schema,
	const DirectBaseCount& direct_base_count,
	const DirectBaseAt& direct_base_at) {
	if (derived_id == 0 || base_id == 0) {
		return std::nullopt;
	}
	if (derived_id == base_id) {
		return DerivedBaseConversionKind::UniquePublicNonVirtual;
	}
	if (!has_schema(derived_id)) {
		return std::nullopt;
	}

	constexpr uint32_t invalid_node = UINT32_MAX;
	constexpr uint8_t accessible_flag = 1 << 0;
	constexpr uint8_t virtual_path_flag = 1 << 1;
	constexpr uint8_t expanded_flag = 1 << 2;
	struct SubobjectNode {
		uint32_t type;
		uint32_t first_child_slot;
		uint16_t child_count;
		uint8_t flags;
	};

	std::vector<SubobjectNode> subobjects;
	std::vector<uint32_t> child_slots;
	std::vector<uint32_t> worklist;
	std::unordered_map<uint32_t, uint32_t> virtual_subobjects;
	subobjects.push_back(SubobjectNode{derived_id, 0, 0, accessible_flag});
	worklist.push_back(0);

	for (size_t work_index = 0; work_index < worklist.size(); ++work_index) {
		const uint32_t parent_id = worklist[work_index];
		SubobjectNode parent = subobjects[parent_id];
		if (parent.type == base_id) {
			continue;
		}
		if ((parent.flags & expanded_flag) == 0) {
			if (!has_schema(parent.type)) {
				return std::nullopt;
			}
			const size_t base_count = direct_base_count(parent.type);
			if (base_count > std::numeric_limits<uint16_t>::max() ||
				child_slots.size() > UINT32_MAX - base_count) {
				return std::nullopt;
			}
			parent.first_child_slot = static_cast<uint32_t>(child_slots.size());
			parent.child_count = static_cast<uint16_t>(base_count);
			parent.flags |= expanded_flag;
			child_slots.resize(child_slots.size() + parent.child_count, invalid_node);
			subobjects[parent_id] = parent;
		}

		for (uint16_t base_index = 0; base_index < parent.child_count; ++base_index) {
			const CanonicalBaseGraphEdgeView edge =
				direct_base_at(parent.type, base_index);
			if (edge.target == 0) {
				return std::nullopt;
			}
			const uint32_t child_slot = parent.first_child_slot + base_index;
			const bool is_virtual = hasCanonicalRecordBaseFlag(
				edge.flags, CanonicalRecordBaseFlags::Virtual);
			const bool path_accessible =
				(parent.flags & accessible_flag) != 0 &&
				edge.access == CanonicalAccess::Public;
			const bool path_uses_virtual =
				(parent.flags & virtual_path_flag) != 0 || is_virtual;
			uint32_t child_id = child_slots[child_slot];
			if (child_id == invalid_node && is_virtual) {
				const auto found = virtual_subobjects.find(edge.target);
				if (found != virtual_subobjects.end()) {
					child_id = found->second;
				}
			}
			if (child_id == invalid_node) {
				if (subobjects.size() >= invalid_node) {
					return std::nullopt;
				}
				child_id = static_cast<uint32_t>(subobjects.size());
				const uint8_t child_flags =
					(path_accessible ? accessible_flag : 0) |
					(path_uses_virtual ? virtual_path_flag : 0);
				subobjects.push_back(SubobjectNode{edge.target, 0, 0, child_flags});
				worklist.push_back(child_id);
				if (is_virtual) {
					virtual_subobjects.emplace(edge.target, child_id);
				}
			} else {
				const uint8_t previous_flags = subobjects[child_id].flags;
				uint8_t updated_flags = previous_flags;
				updated_flags |= path_accessible ? accessible_flag : 0;
				updated_flags |= path_uses_virtual ? virtual_path_flag : 0;
				if (updated_flags != previous_flags) {
					subobjects[child_id].flags = updated_flags;
					worklist.push_back(child_id);
				}
			}
			child_slots[child_slot] = child_id;
		}
	}

	uint32_t matching_subobject = invalid_node;
	for (uint32_t subobject_id = 0; subobject_id < subobjects.size(); ++subobject_id) {
		if (subobjects[subobject_id].type != base_id) {
			continue;
		}
		if (matching_subobject != invalid_node) {
			return DerivedBaseConversionKind::Ambiguous;
		}
		matching_subobject = subobject_id;
	}
	if (matching_subobject == invalid_node) {
		return DerivedBaseConversionKind::NotRelated;
	}
	const uint8_t flags = subobjects[matching_subobject].flags;
	if ((flags & accessible_flag) == 0) {
		return DerivedBaseConversionKind::Inaccessible;
	}
	return (flags & virtual_path_flag) != 0
		? DerivedBaseConversionKind::PublicVirtual
		: DerivedBaseConversionKind::UniquePublicNonVirtual;
}

// Class TypeIds use only published class-base schemas, retaining specialization
// identity throughout the graph. Identity needs no schema; distinct types do.
inline std::optional<DerivedBaseConversionKind> classifyCanonicalDerivedBaseConversion(const CanonicalTypeTable& table,
	TypeId derived_type, TypeId base_type, BaseSubobjectAccess access) {
	if (!derived_type || !base_type) {
		return std::nullopt;
	}
	const CanonicalTypeKind derived_kind = table.node(derived_type).kind;
	const CanonicalTypeKind base_kind = table.node(base_type).kind;
	if ((derived_kind != CanonicalTypeKind::Record && derived_kind != CanonicalTypeKind::TemplateSpecialization) ||
		(base_kind != CanonicalTypeKind::Record && base_kind != CanonicalTypeKind::TemplateSpecialization)) {
		return std::nullopt;
	}
	if (derived_type != base_type && (!table.hasClassBaseSchema(derived_type) || !table.hasClassBaseSchema(base_type))) {
		return std::nullopt;
	}
	const auto has_schema = [&table](uint32_t type_value) {
		return table.hasClassBaseSchema(TypeId{type_value});
	};
	const auto direct_base_count = [&table](uint32_t type_value) {
		return table.classBaseCount(TypeId{type_value});
	};
	const auto direct_base_at = [&table, access](uint32_t type_value, size_t index) {
		const CanonicalClassBase base = table.classBaseAt(TypeId{type_value}, index);
		const CanonicalAccess edge_access = access == BaseSubobjectAccess::IgnoreAccess ? CanonicalAccess::Public : base.access;
		return CanonicalBaseGraphEdgeView{base.type.value, edge_access, base.flags};
	};
	return classifyCanonicalBaseSubobjectGraph(derived_type.value, base_type.value, has_schema, direct_base_count, direct_base_at);
}

inline std::optional<DerivedBaseConversionKind> classifyCanonicalDerivedBaseConversion(const CanonicalTypeTable& table,
	TypeId derived_type, TypeId base_type) {
	return classifyCanonicalDerivedBaseConversion(table, derived_type, base_type, BaseSubobjectAccess::PublicOnly);
}

// [over.ics.rank]/4.4.1: for two pointer conversions from the same derived
// type, prefer the destination derived from the other destination. Both source
// conversions are already viable, so only the destination inheritance matters.
inline int compareDerivedBasePointerTargets(TypeId lhs, TypeId rhs) {
	const CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const auto lhs_to_rhs = classifyCanonicalDerivedBaseConversion(table, lhs, rhs, BaseSubobjectAccess::IgnoreAccess);
	if (lhs_to_rhs.has_value() && *lhs_to_rhs != DerivedBaseConversionKind::NotRelated) {
		return -1;
	}
	const auto rhs_to_lhs = classifyCanonicalDerivedBaseConversion(table, rhs, lhs, BaseSubobjectAccess::IgnoreAccess);
	return rhs_to_lhs.has_value() && *rhs_to_lhs != DerivedBaseConversionKind::NotRelated ? 1 : 0;
}

// Resolve the ABI byte offset for a unique non-virtual TypeId base path.
// The relation check and the offset walk use the same canonical class graph;
// the explicit worklist keeps inheritance depth off the native call stack.
inline std::optional<int64_t> findCanonicalNonVirtualBaseOffset(const CanonicalTypeTable& table, TypeId derived_type, TypeId base_type,
	BaseSubobjectAccess access) {
	if (classifyCanonicalDerivedBaseConversion(table, derived_type, base_type, access) != DerivedBaseConversionKind::UniquePublicNonVirtual) {
		return std::nullopt;
	}

	struct PendingBase {
		TypeId type;
		int64_t offset;
	};
	OverloadVector<PendingBase, 4> pending;
	pending.push_back({derived_type, 0});
	TypeIdSet visited_types;
	for (size_t pending_index = 0; pending_index < pending.size(); ++pending_index) {
		const PendingBase current = pending[pending_index];
		if (current.type == base_type) {
			return current.offset;
		}
		if (!visited_types.insert(current.type)) {
			continue;
		}
		if (!table.hasClassBaseSchema(current.type)) {
			return std::nullopt;
		}
		const size_t base_count = table.classBaseCount(current.type);
		for (size_t base_index = 0; base_index < base_count; ++base_index) {
			const CanonicalClassBase base =
				table.classBaseAt(current.type, base_index);
			if (hasCanonicalRecordBaseFlag(base.flags, CanonicalRecordBaseFlags::Virtual) ||
				(access == BaseSubobjectAccess::PublicOnly && base.access != CanonicalAccess::Public)) {
				continue;
			}
			if (base.offset_bytes >
				std::numeric_limits<int64_t>::max() - current.offset) {
				return std::nullopt;
			}
			pending.push_back({
				base.type,
				current.offset + static_cast<int64_t>(base.offset_bytes)});
		}
	}
	return std::nullopt;
}

// Resolve a complete-object derived-to-base offset through the published
// canonical class graph. Virtual bases use their finalized ABI offset; ordinary
// public bases use the nonvirtual graph walk.
inline std::optional<int64_t> tryFindPublishedDerivedBaseOffset(const CanonicalTypeTable& table, TypeId derived_type, TypeId base_type) {
	const std::optional<DerivedBaseConversionKind> kind = classifyCanonicalDerivedBaseConversion(table, derived_type, base_type);
	if (!kind.has_value()) {
		return std::nullopt;
	}
	if (*kind == DerivedBaseConversionKind::PublicVirtual) {
		const std::optional<uint32_t> index = table.findVirtualBaseIndex(derived_type, base_type);
		if (!index.has_value()) {
			return std::nullopt;
		}
		return static_cast<int64_t>(table.virtualBaseAt(derived_type, *index).offset_bytes);
	}
	if (*kind == DerivedBaseConversionKind::UniquePublicNonVirtual) {
		return findCanonicalNonVirtualBaseOffset(table, derived_type, base_type, BaseSubobjectAccess::PublicOnly);
	}
	return std::nullopt;
}

inline std::optional<int64_t> tryFindPublishedDerivedBaseOffset(
	CanonicalTypeTable& table,
	const TypeInfo& derived_type_info,
	const TypeInfo& base_type_info) {
	const CanonicalTypeImport derived_import = importCanonicalClassTypeInfo(table, derived_type_info);
	const CanonicalTypeImport base_import = importCanonicalClassTypeInfo(table, base_type_info);
	if (derived_import.status != CanonicalTypeImportStatus::Supported ||
		base_import.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	return tryFindPublishedDerivedBaseOffset(table, derived_import.type, base_import.type);
}

inline std::optional<int64_t> tryFindPublishedDerivedBaseOffset(CanonicalTypeTable& table, TypeIndex derived_type_index, TypeIndex base_type_index) {
	const TypeInfo* derived_type_info = resolveAliasTypeInfo(derived_type_index).terminal_type_info;
	const TypeInfo* base_type_info = resolveAliasTypeInfo(base_type_index).terminal_type_info;
	if (derived_type_info == nullptr || base_type_info == nullptr) {
		return std::nullopt;
	}
	return tryFindPublishedDerivedBaseOffset(table, *derived_type_info, *base_type_info);
}

inline size_t countMinRequiredParameters(std::span<const ASTNode> params) {
	size_t min_required = params.size();
	size_t i = params.size();
	while (i > 0) {
		if (!params[i - 1].is<DeclarationNode>())
			break;
		if (!params[i - 1].as<DeclarationNode>().has_default_value())
			break;
		--min_required;
		--i;
	}
	return min_required;
}

// Probe a StructMemberFunction entry to determine whether it is a viable implicit
// converting constructor (non-explicit, at least one parameter, at most one required
// parameter) and return a pointer to its first parameter's TypeSpecifierNode.
// Returns nullptr when the member is not a constructor, is marked explicit, has no
// parameters, or requires more than one argument.
inline const TypeSpecifierNode* getImplicitCtorFirstParamType(const StructMemberFunction& mf) {
	if (!mf.is_constructor)
		return nullptr;
	const auto& ctor_decl = mf.function_decl.as<ConstructorDeclarationNode>();
	if (ctor_decl.is_explicit())
		return nullptr;
	const std::span<const ASTNode> params = ctor_decl.parameter_nodes();
	const size_t min_required = countMinRequiredParameters(params);
	if (params.empty() || min_required > 1)
		return nullptr;
	if (!params[0].is<DeclarationNode>())
		return nullptr;
	const auto& param_type = params[0].as<DeclarationNode>().type_node();
	if (!param_type.is<TypeSpecifierNode>())
		return nullptr;
	return &param_type.as<TypeSpecifierNode>();
}

inline const TypeInfo* tryFindCanonicalOverloadClassTypeInfo(CanonicalTypeTable& table, TypeId class_type);

inline bool isIntegerLiteralZeroNullPointerConstant(const ASTNode& arg_node);

// Similar referents have the same structural spine and terminal identity, ignoring cv.
inline bool areCanonicalReferenceReferentsSimilar(const CanonicalTypeTable& table, TypeId source, TypeId target) {
	for (;;) {
		source = stripCanonicalTopCv(table, source).first;
		target = stripCanonicalTopCv(table, target).first;
		if (source == target) {
			return true;
		}
		const CanonicalTypeNode source_node = table.node(source);
		const CanonicalTypeNode target_node = table.node(target);
		if (source_node.kind != target_node.kind || source_node.flags != target_node.flags) {
			return false;
		}
		switch (source_node.kind) {
		case CanonicalTypeKind::Array:
			if (source_node.array_extent != target_node.array_extent) {
				return false;
			}
			break;
		case CanonicalTypeKind::MemberObjectPointer:
		case CanonicalTypeKind::MemberFunctionPointer:
			if (table.memberPointerOwner(source) != table.memberPointerOwner(target)) {
				return false;
			}
			break;
		case CanonicalTypeKind::Pointer:
			break;
		default:
			return false;
		}
		source = source_node.child;
		target = target_node.child;
	}
}

// Direct reference binding needs only TypeIds and the published class-base graph.
// Differing referents that require a conversion temporary or user-defined conversion stay deferred.
inline std::optional<ConversionPlan> tryBuildCanonicalDirectReferenceBindingPlan(CanonicalTypeTable& table, TypeId source_type,
	TypeId target_type) {
	const CanonicalTypeNode target_node = table.node(target_type);
	const bool target_is_lvalue_reference = target_node.kind == CanonicalTypeKind::LValueReference;
	const bool target_is_rvalue_reference = target_node.kind == CanonicalTypeKind::RValueReference;
	if (!target_is_lvalue_reference && !target_is_rvalue_reference) {
		return std::nullopt;
	}
	const CanonicalTypeNode source_node = table.node(source_type);
	const bool source_is_lvalue = source_node.kind == CanonicalTypeKind::LValueReference;
	const bool source_has_reference = source_is_lvalue || source_node.kind == CanonicalTypeKind::RValueReference;
	const TypeId source_referent = source_has_reference ? source_node.child : source_type;
	const auto [source_base, source_cv] = stripCanonicalTopCv(table, source_referent);
	const auto [target_base, target_cv] = stripCanonicalTopCv(table, target_node.child);
	const CanonicalTypeKind source_kind = table.node(source_base).kind;
	const CanonicalTypeKind target_kind = table.node(target_base).kind;
	if (target_kind == CanonicalTypeKind::Function) {
		if (source_kind != CanonicalTypeKind::Function) {
			const bool can_defer = source_kind == CanonicalTypeKind::Record || source_kind == CanonicalTypeKind::TemplateSpecialization ||
				source_kind == CanonicalTypeKind::TemplateParameter || source_kind == CanonicalTypeKind::AliasTemplateSpecialization ||
				source_kind == CanonicalTypeKind::DependentName || source_kind == CanonicalTypeKind::DependentTemplateMember ||
				source_kind == CanonicalTypeKind::DependentMemberAlias;
			return can_defer ? std::nullopt : std::optional<ConversionPlan>(ConversionPlan::no_match());
		}
		// [dcl.init.ref]/5.3.1 permits a function lvalue to bind directly to either reference kind.
		if (source_base == target_base) {
			return ConversionPlan::exact_match();
		}
		const ConversionPlan conversion = buildCanonicalStructuralConversionPlan(table, table.pointer(source_referent), table.pointer(target_node.child));
		return conversion.is_valid ? ConversionPlan::exact_match() : ConversionPlan::no_match();
	}
	bool qualification_binding = false;
	if (source_base != target_base) {
		if ((source_kind == CanonicalTypeKind::Pointer || source_kind == CanonicalTypeKind::MemberObjectPointer ||
			source_kind == CanonicalTypeKind::MemberFunctionPointer) && areCanonicalReferenceReferentsSimilar(table, source_base, target_base)) {
			if (source_is_lvalue && target_is_rvalue_reference) {
				return ConversionPlan::no_match();
			}
			const ConversionPlan compatibility = buildCanonicalStructuralConversionPlan(
				table, table.pointer(source_referent), table.pointer(target_node.child));
			if (!compatibility.is_valid) {
				return std::nullopt;
			}
			qualification_binding = true;
		} else {
			const auto base_conversion = classifyCanonicalDerivedBaseConversion(table, source_base, target_base);
			if (!base_conversion.has_value() || *base_conversion == DerivedBaseConversionKind::NotRelated) {
				return std::nullopt;
			}
			if (*base_conversion != DerivedBaseConversionKind::UniquePublicNonVirtual && *base_conversion != DerivedBaseConversionKind::PublicVirtual) {
				return ConversionPlan::no_match();
			}
		}
	}
	if ((static_cast<uint8_t>(source_cv) & ~static_cast<uint8_t>(target_cv)) != 0) {
		return ConversionPlan::no_match();
	}
	const bool target_accepts_rvalue = target_cv == CVQualifier::Const;
	if ((target_is_lvalue_reference && !source_is_lvalue && !target_accepts_rvalue) || (target_is_rvalue_reference && source_is_lvalue)) {
		return ConversionPlan::no_match();
	}
	if (qualification_binding) {
		return ConversionPlan::qualification_adjustment();
	}
	return source_base == target_base ? ConversionPlan::exact_match() :
		ConversionPlan{ConversionRank::Conversion, StandardConversionKind::DerivedToBase, true};
}

// Canonical direct-binding authority for syntactic argument/parameter pairs.
// Unimportable shapes return std::nullopt so compatibility resolution decides.
inline std::optional<ConversionPlan> tryBuildCanonicalSyntaxDirectReferenceBindingPlan(const TypeSpecifierNode& argument_type,
	const TypeSpecifierNode& parameter_type) {
	if (!parameter_type.is_reference() && !parameter_type.is_rvalue_reference()) {
		return std::nullopt;
	}
	FrontendContext* context = FrontendContext::active();
	if (context == nullptr) {
		return std::nullopt;
	}
	CanonicalTypeTable& table = context->canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	CanonicalTypeImport imported_argument = importCanonicalType(table, argument_type);
	if (imported_argument.status != CanonicalTypeImportStatus::Supported) {
		imported_argument = importCanonicalStructuralTraitOperand(table, argument_type);
	}
	CanonicalTypeImport imported_parameter = importCanonicalType(table, parameter_type);
	if (imported_parameter.status != CanonicalTypeImportStatus::Supported) {
		imported_parameter = importCanonicalStructuralTraitOperand(table, parameter_type);
	}
	if (imported_argument.status != CanonicalTypeImportStatus::Supported || imported_parameter.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	return tryBuildCanonicalDirectReferenceBindingPlan(table, imported_argument.type, imported_parameter.type);
}

inline std::optional<ConversionPlan> tryBuildCanonicalEnumToBuiltinConversionPlan(CanonicalTypeTable& table, TypeId source_type, TypeId target_type) {
	while (table.node(source_type).kind == CanonicalTypeKind::LValueReference ||
		table.node(source_type).kind == CanonicalTypeKind::RValueReference) {
		source_type = table.node(source_type).child;
	}
	const TypeId source = table.withoutTopLevelQualifiers(source_type);
	const TypeId target = table.withoutTopLevelQualifiers(target_type);
	if (table.node(source).kind != CanonicalTypeKind::Enum || table.node(target).kind != CanonicalTypeKind::Builtin) {
		return std::nullopt;
	}
	const CanonicalBuiltinKind target_builtin = table.node(target).builtin;
	if (target_builtin == CanonicalBuiltinKind::Void || target_builtin == CanonicalBuiltinKind::Nullptr) {
		return ConversionPlan::no_match();
	}
	const EntityId enum_entity = table.enumEntity(source);
	if (!table.hasEnumLayout(enum_entity)) {
		return std::nullopt;
	}
	const CanonicalEnumLayout layout = table.enumLayout(enum_entity);
	if (hasCanonicalEnumLayoutFlag(layout.flags, CanonicalEnumLayoutFlags::Scoped)) {
		return ConversionPlan::no_match();
	}
	const bool has_fixed_underlying = hasCanonicalEnumLayoutFlag(layout.flags, CanonicalEnumLayoutFlags::FixedUnderlying);
	const TypeId promotion_type = has_fixed_underlying ? layout.underlying_type : layout.unfixed_promotion_type;
	if (!promotion_type) {
		return std::nullopt;
	}
	if (target == table.withoutTopLevelQualifiers(promotion_type) ||
		(has_fixed_underlying && target == table.withoutTopLevelQualifiers(layout.underlying_type))) {
		return ConversionPlan{ConversionRank::Promotion, StandardConversionKind::IntegralPromotion, true};
	}
	return buildCanonicalStructuralConversionPlan(table, promotion_type, target_type);
}

// TypeId reference plans return an authoritative answer for supported structural conversions.
// Missing enum facts, nominal relationships, and dependent relations remain deferred.
inline std::optional<ConversionPlan> tryBuildCanonicalReferenceArgumentConversionPlan(CanonicalTypeTable& table, TypeId source_type,
	TypeId target_type) {
	const std::optional<ConversionPlan> direct_binding = tryBuildCanonicalDirectReferenceBindingPlan(table, source_type, target_type);
	if (direct_binding.has_value()) {
		return direct_binding;
	}
	const CanonicalTypeNode target_node = table.node(target_type);
	const bool target_is_lvalue_reference = target_node.kind == CanonicalTypeKind::LValueReference;
	const bool target_is_rvalue_reference = target_node.kind == CanonicalTypeKind::RValueReference;
	if (!target_is_lvalue_reference && !target_is_rvalue_reference) {
		return std::nullopt;
	}
	const CanonicalTypeNode source_node = table.node(source_type);
	const bool source_has_reference = source_node.kind == CanonicalTypeKind::LValueReference || source_node.kind == CanonicalTypeKind::RValueReference;
	const TypeId source_referent = source_has_reference ? source_node.child : source_type;
	const TypeId target_referent = target_node.child;
	const TypeId source_base = stripCanonicalTopCv(table, source_referent).first;
	const auto [target_base, target_cv] = stripCanonicalTopCv(table, target_referent);
	const CanonicalTypeKind source_kind = table.node(source_base).kind;
	const CanonicalTypeKind target_kind = table.node(target_base).kind;
	std::optional<ConversionPlan> conversion;
	if (source_kind == CanonicalTypeKind::Enum && target_kind == CanonicalTypeKind::Builtin) {
		conversion = tryBuildCanonicalEnumToBuiltinConversionPlan(table, source_base, target_base);
	} else {
		const auto is_pointer_like = [](CanonicalTypeKind kind) {
			return kind == CanonicalTypeKind::Pointer || kind == CanonicalTypeKind::MemberObjectPointer ||
				kind == CanonicalTypeKind::MemberFunctionPointer;
		};
		const bool source_can_decay = source_kind == CanonicalTypeKind::Array || source_kind == CanonicalTypeKind::Function;
		const bool boolean_conversion = target_kind == CanonicalTypeKind::Builtin && table.node(target_base).builtin == CanonicalBuiltinKind::Bool &&
			(is_pointer_like(source_kind) || source_can_decay);
		const bool null_pointer_conversion = source_kind == CanonicalTypeKind::Builtin &&
			table.node(source_base).builtin == CanonicalBuiltinKind::Nullptr && is_pointer_like(target_kind);
		const bool pointer_conversion = (is_pointer_like(source_kind) && is_pointer_like(target_kind)) ||
			(source_can_decay && target_kind == CanonicalTypeKind::Pointer);
		if (!boolean_conversion && !null_pointer_conversion && !pointer_conversion &&
			(source_kind != CanonicalTypeKind::Builtin || target_kind != CanonicalTypeKind::Builtin)) {
			return std::nullopt;
		}
		// Similar pointer types are reference-related even when their nested cv differs.
		// An lvalue of a related type cannot initialize an rvalue reference by making a temporary.
		TypeId source_shape = source_base;
		if (source_can_decay) {
			source_shape = source_kind == CanonicalTypeKind::Array ? table.pointer(table.node(source_base).child) : table.pointer(source_base);
		}
		TypeId target_shape = target_base;
		bool unsupported_relation = false;
		const auto needs_relation_facts = [](CanonicalTypeKind kind) {
			return kind == CanonicalTypeKind::Record || kind == CanonicalTypeKind::TemplateSpecialization ||
				kind == CanonicalTypeKind::TemplateParameter || kind == CanonicalTypeKind::AliasTemplateSpecialization ||
				kind == CanonicalTypeKind::DependentName || kind == CanonicalTypeKind::DependentTemplateMember ||
				kind == CanonicalTypeKind::DependentMemberAlias;
		};
		for (;;) {
			source_shape = stripCanonicalTopCv(table, source_shape).first;
			target_shape = stripCanonicalTopCv(table, target_shape).first;
			if (source_shape == target_shape) {
				break;
			}
			const CanonicalTypeNode source_component = table.node(source_shape);
			const CanonicalTypeNode target_component = table.node(target_shape);
			if (source_component.kind != target_component.kind) {
				unsupported_relation = needs_relation_facts(source_component.kind) || needs_relation_facts(target_component.kind);
				break;
			}
			const CanonicalTypeKind kind = source_component.kind;
			if (kind == CanonicalTypeKind::MemberObjectPointer || kind == CanonicalTypeKind::MemberFunctionPointer) {
				if (table.memberPointerOwner(source_shape) != table.memberPointerOwner(target_shape)) {
					unsupported_relation = true;
					break;
				}
			} else if (kind != CanonicalTypeKind::Pointer && kind != CanonicalTypeKind::Array) {
				unsupported_relation = needs_relation_facts(kind);
				if (kind == CanonicalTypeKind::Function) {
					unsupported_relation = table.functionDependentNoexcept(source_shape) || table.functionDependentNoexcept(target_shape);
				}
				break;
			}
			if (kind == CanonicalTypeKind::Array && source_component.array_extent != target_component.array_extent) {
				break;
			}
			source_shape = source_component.child;
			target_shape = target_component.child;
		}
		if (target_is_rvalue_reference && source_node.kind == CanonicalTypeKind::LValueReference &&
			areCanonicalReferenceReferentsSimilar(table, source_base, target_base)) {
			return ConversionPlan::no_match();
		}
		const ConversionPlan structural = buildCanonicalStructuralConversionPlan(table, source_referent, target_referent);
		if (!structural.is_valid && unsupported_relation) {
			return std::nullopt;
		}
		conversion = structural;
	}
	if (!conversion.has_value()) {
		return std::nullopt;
	}
	if (target_is_lvalue_reference && target_cv != CVQualifier::Const) {
		return ConversionPlan::no_match();
	}
	return conversion;
}

std::optional<bool> tryHasCanonicalImplicitConvertingConstructorForArgument(const TypeSpecifierNode& target_type,
	const TypeSpecifierNode& source_type, const ASTNode* argument_node, UserDefinedConversionIdentity* selected_identity);
std::optional<bool> tryCanonicalCtorTemplateArgumentViable(const ConstructorDeclarationNode& constructor,
	const TypeSpecifierNode& parameter_type, const TypeSpecifierNode& argument);

// The constructor schema publishes canonical parameter TypeIds in declaration
// order, but that order is a snapshot detail. The canonical parameter shape is
// a durable structural declaration key: it survives a republication that
// reorders entries and already carries the substituted argument types of a
// class-template specialization. Non-complete entries have no parameter types
// and stay unkeyed rather than inventing an identity.
inline TypeId tryMakeCanonicalConstructorDeclarationKey(CanonicalTypeTable& table, TypeId owner, size_t constructor_index) {
	CanonicalTypeTransaction transaction(table);
	const CanonicalRecordConstructor constructor = table.recordConstructorAt(owner, constructor_index);
	if (constructor.status != CanonicalRecordConstructorStatus::Complete) {
		return {};
	}
	std::vector<TypeId> parameters;
	parameters.reserve(constructor.parameter_count);
	for (size_t parameter_index = 0; parameter_index < constructor.parameter_count; ++parameter_index) {
		parameters.push_back(table.recordConstructorParameterAt(owner, constructor_index, parameter_index));
	}
	const TypeId declaration = table.function(table.builtin(CanonicalBuiltinKind::Void), parameters,
		hasCanonicalRecordFunctionFlag(constructor.flags, CanonicalRecordFunctionFlags::Variadic),
		CVQualifier::None, ReferenceQualifier::None, constructor.is_noexcept != 0,
		CanonicalCallingConvention::Default, CanonicalDllLinkage::None, ExprId{});
	transaction.commit();
	return declaration;
}

// The declaration bridge selects a constructor without naming it numerically,
// but the same declaration is one entry of its owner's published constructor
// schema. Both routes key that entry by its canonical parameter shape, so the
// bridge reports the same constructor instead of a second, unordered identity.
// A class whose schema is unpublished, or whose declaration list does not
// contain the selection, keeps no identity rather than inventing one.
inline UserDefinedConversionIdentity tryMakeCompatibilityConstructorIdentity(const TypeSpecifierNode& target_type_spec, const StructTypeInfo& target,
	const StructMemberFunction& selected) {
	const StructDeclarationNode* declaration = target.declaration_node;
	if (declaration == nullptr || !selected.is_constructor) {
		return UserDefinedConversionIdentity{};
	}
	size_t ordinal = 0;
	bool found = false;
	for (const StructMemberFunctionDecl& declared : declaration->member_functions()) {
		if (!declared.is_constructor || !declared.function_declaration.is<ConstructorDeclarationNode>()) {
			continue;
		}
		if (declared.function_declaration.raw_pointer() == selected.function_decl.raw_pointer()) {
			found = true;
			break;
		}
		++ordinal;
	}
	if (!found || ordinal >= kInvalidUserDefinedConversionOrdinal) {
		return UserDefinedConversionIdentity{};
	}
	FrontendContext* const context = FrontendContext::active();
	if (context == nullptr) {
		return UserDefinedConversionIdentity{};
	}
	CanonicalTypeTable& table = context->canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	TypeSpecifierNode canonical_target = target_type_spec;
	tryBindPublishedTypeEntity(canonical_target);
	const CanonicalTypeImport target_import = importCanonicalTypeWithClassFallback(table, canonical_target);
	if (target_import.status != CanonicalTypeImportStatus::Supported) {
		return UserDefinedConversionIdentity{};
	}
	const TypeId owner = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, target_import.type)).first;
	const CanonicalTypeKind owner_kind = table.node(owner).kind;
	if ((owner_kind != CanonicalTypeKind::Record && owner_kind != CanonicalTypeKind::TemplateSpecialization) ||
		!table.hasRecordConstructors(owner) || ordinal >= table.recordConstructorCount(owner)) {
		return UserDefinedConversionIdentity{};
	}
	// The key must outlive this probe's import transaction.
	transaction.commit();
	UserDefinedConversionIdentity identity;
	identity.owner = owner;
	const TypeId declaration_key = tryMakeCanonicalConstructorDeclarationKey(table, owner, ordinal);
	if (declaration_key) {
		identity.kind = UserDefinedConversionIdentity::Kind::CanonicalConstructor;
		identity.declaration = declaration_key;
		return identity;
	}
	// The declaration has no canonical parameter shape (a constructor template
	// or a non-complete schema entry). Keep the within-snapshot index as an
	// explicitly non-durable compatibility key rather than inventing a TypeId.
	identity.kind = UserDefinedConversionIdentity::Kind::CompatibilityConstructor;
	identity.ordinal = static_cast<uint32_t>(ordinal);
	return identity;
}

// Build the conversion plan for target_struct's implicit converting constructor,
// its same-class route, or its derived-to-base route. Published canonical
// class-base relations are authoritative for supported class pairs, and
// unsupported constructor schemas retain compatibility declaration selection.
// The plan records the selected constructor and its second standard conversion
// sequence so [over.ics.rank]/3.3 can order it against a sequence that uses the
// same constructor. Ordering distinct converting constructors by their
// parameter conversion is still rejected: those sequences are indistinguishable
// and must stay ambiguous.
inline std::optional<ConversionPlan> tryBuildConvertingConstructorConversionPlan(
	const TypeSpecifierNode& target_type_spec, const TypeSpecifierNode& source_type_spec) {
	UserDefinedConversionIdentity selected_identity;
	const auto canonical_constructor_result =
		tryHasCanonicalImplicitConvertingConstructorForArgument(target_type_spec, source_type_spec, nullptr, &selected_identity);
	if (canonical_constructor_result.has_value() && *canonical_constructor_result) {
		return makeUserDefinedConstructorConversionPlan(selected_identity);
	}
	bool has_canonical_class_pair = false;
	FrontendContext* const context = FrontendContext::active();
	if (context != nullptr) {
		CanonicalTypeTable& table = context->canonicalTypes();
		CanonicalTypeTransaction transaction(table);
		TypeSpecifierNode canonical_target = target_type_spec;
		TypeSpecifierNode canonical_source = source_type_spec;
		tryBindPublishedTypeEntity(canonical_target);
		tryBindPublishedTypeEntity(canonical_source);
		const CanonicalTypeImport target_import = importCanonicalTypeWithClassFallback(table, canonical_target);
		const CanonicalTypeImport source_import = importCanonicalTypeWithClassFallback(table, canonical_source);
		if (target_import.status == CanonicalTypeImportStatus::Supported && source_import.status == CanonicalTypeImportStatus::Supported) {
			const TypeId target_class = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, target_import.type)).first;
			const TypeId source_class = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, source_import.type)).first;
			const CanonicalTypeKind target_kind = table.node(target_class).kind;
			const CanonicalTypeKind source_kind = table.node(source_class).kind;
			const bool both_are_classes = (target_kind == CanonicalTypeKind::Record || target_kind == CanonicalTypeKind::TemplateSpecialization) &&
				(source_kind == CanonicalTypeKind::Record || source_kind == CanonicalTypeKind::TemplateSpecialization);
			if (both_are_classes) {
				has_canonical_class_pair = true;
				if (source_class == target_class) {
					return ConversionPlan{ConversionRank::UserDefined, StandardConversionKind::UserDefined, true};
				}
				const auto base_conversion = classifyCanonicalDerivedBaseConversion(table, source_class, target_class);
				if (base_conversion == DerivedBaseConversionKind::UniquePublicNonVirtual || base_conversion == DerivedBaseConversionKind::PublicVirtual) {
					return ConversionPlan{ConversionRank::UserDefined, StandardConversionKind::UserDefined, true};
				}
				// Canonical import covers this class pair; do not fall back to
				// compatibility constructor selection when canonical has no answer.
				return std::nullopt;
			}
		}
	}
	const TypeIndex target_idx = target_type_spec.type_index();
	const TypeIndex source_idx = source_type_spec.type_index();
	if (!target_idx.is_valid() || !source_idx.is_valid())
		return std::nullopt;
	const TypeInfo* target_type = tryGetTypeInfo(target_idx);
	if (!target_type || !tryGetTypeInfo(source_idx))
		return std::nullopt;
	const StructTypeInfo* target = target_type->getStructInfo();
	if (!target)
		return std::nullopt;
	// Only unimportable class pairs may use the compatibility inheritance graph.
	if (!has_canonical_class_pair && hasUsablePublicDerivedBaseConversion(source_idx, target_idx)) {
		return ConversionPlan{ConversionRank::UserDefined, StandardConversionKind::UserDefined, true};
	}
	// Check constructors whose first argument consumes the source and whose
	// remaining arguments are defaulted.
	for (const auto& mf : target->member_functions) {
		const TypeSpecifierNode* first_param = getImplicitCtorFirstParamType(mf);
		if (!first_param)
			continue;
		if (first_param->type_index() == source_idx) {
			return makeUserDefinedConstructorConversionPlan(tryMakeCompatibilityConstructorIdentity(target_type_spec, *target, mf));
		}
	}
	return std::nullopt;
}

// Viability-only view of the same probe, for callers that ask whether the
// conversion exists rather than what it plans.
inline bool hasConvertingConstructorFrom(const TypeSpecifierNode& target_type_spec, const TypeSpecifierNode& source_type_spec) {
	return tryBuildConvertingConstructorConversionPlan(target_type_spec, source_type_spec).has_value();
}

inline bool isDirectCtorTemplateParameterMatch(
	const StructMemberFunction& mf,
	const TypeSpecifierNode& param_spec) {
	if (!mf.function_decl.is<ConstructorDeclarationNode>()) {
		return false;
	}

	const auto& ctor_decl = mf.function_decl.as<ConstructorDeclarationNode>();
	if (!ctor_decl.has_template_parameters()) {
		return false;
	}

	const TypeCategory param_category = param_spec.category();
	if (param_category != TypeCategory::Template &&
		param_category != TypeCategory::TypeAlias &&
		param_category != TypeCategory::UserDefined &&
		!isPlaceholderAutoType(param_category)) {
		return false;
	}

	const StringHandle param_name = param_spec.token().handle();
	if (!param_name.isValid()) {
		return false;
	}

	for (const auto& template_param : ctor_decl.template_parameters()) {
		if (template_param.nameHandle() == param_name) {
			return true;
		}
	}

	return false;
}

inline bool isIntegerLiteralZeroNullPointerConstant(const ASTNode& arg_node);
inline ConversionPlan buildConversionPlan(const TypeSpecifierNode& from, const TypeSpecifierNode& to);
inline ConversionPlan buildConversionPlan(
	const TypeSpecifierNode& from,
	const TypeSpecifierNode& to,
	const ASTNode* argument_node);

inline std::optional<ConversionPlan> tryBuildImplicitConvertingConstructorConversionPlan(const TypeSpecifierNode& target_type_spec,
	const TypeSpecifierNode& source_type, const ASTNode* argument_node) {
	UserDefinedConversionIdentity selected_identity;
	const std::optional<bool> canonical_result =
		tryHasCanonicalImplicitConvertingConstructorForArgument(target_type_spec, source_type, argument_node, &selected_identity);
	if (canonical_result.has_value()) {
		if (!*canonical_result) {
			return std::nullopt;
		}
		return makeUserDefinedConstructorConversionPlan(selected_identity);
	}
	const TypeIndex target_idx = target_type_spec.type_index();
	if (!target_idx.is_valid()) {
		return std::nullopt;
	}
	const TypeInfo* target_type = tryGetTypeInfo(target_idx);
	if (!target_type) {
		return std::nullopt;
	}
	const StructTypeInfo* target = target_type->getStructInfo();
	if (!target) {
		return std::nullopt;
	}
	for (const auto& mf : target->member_functions) {
		const TypeSpecifierNode* first_param = getImplicitCtorFirstParamType(mf);
		if (!first_param) {
			continue;
		}
		// The selected declaration maps to its owner's published schema index, so
		// a sequence that reaches the same constructor through the canonical route
		// compares under one identity; a class without a published schema keeps no
		// standard tail and stays unordered.
		const auto& param_spec = *first_param;
		const auto compatibility_identity = [&]() { return tryMakeCompatibilityConstructorIdentity(target_type_spec, *target, mf); };
		if (param_spec.is_pointer() || param_spec.is_function_pointer() ||
			param_spec.is_member_function_pointer() || param_spec.is_member_object_pointer()) {
			TypeSpecifierNode effective_source_type = source_type;
			if (argument_node != nullptr &&
				isIntegerLiteralZeroNullPointerConstant(*argument_node) &&
				(source_type.category() == TypeCategory::Nullptr ||
				 isIntegralType(source_type.category()))) {
				effective_source_type.set_type_index(nativeTypeIndex(TypeCategory::Nullptr));
				effective_source_type.set_size_in_bits(get_type_size_bits(TypeCategory::Nullptr));
				effective_source_type.set_reference_qualifier(ReferenceQualifier::None);
			}
			const bool source_is_pointer_like = effective_source_type.is_pointer() ||
				effective_source_type.is_function_pointer() ||
				effective_source_type.is_member_function_pointer() ||
				effective_source_type.is_member_object_pointer() ||
				effective_source_type.category() == TypeCategory::Nullptr;
			if (!source_is_pointer_like) {
				continue;
			}
			const ConversionPlan conversion = buildConversionPlan(effective_source_type, param_spec);
			if (conversion.is_valid) {
				return makeUserDefinedConstructorConversionPlan(compatibility_identity());
			}
			continue;
		}
		if (isDirectCtorTemplateParameterMatch(mf, param_spec)) {
			// Constructor templates like `template<class T> _Literal_zero(T)` do
			// not have a concrete first-parameter type to resolve here. Match the
			// ctor's own template parameter name and reject deduced parameters
			// whose reference binding or by-value copy cannot bind the argument.
			if (mf.function_decl.is<ConstructorDeclarationNode>() &&
				tryCanonicalCtorTemplateArgumentViable(mf.function_decl.as<ConstructorDeclarationNode>(), param_spec, source_type) == false) {
				continue;
			}
			return makeUserDefinedConstructorConversionPlan(compatibility_identity());
		}
		if (param_spec.category() == TypeCategory::Struct) {
			if (hasConvertingConstructorFrom(param_spec, source_type)) {
				return makeUserDefinedConstructorConversionPlan(compatibility_identity());
			}
			continue;
		}
		const auto conversion = can_convert_type(source_type.category(), param_spec.category());
		if (conversion.is_valid) {
			return makeUserDefinedConstructorConversionPlan(compatibility_identity());
		}
	}
	return std::nullopt;
}

inline bool hasImplicitConvertingConstructorForArgument(const TypeSpecifierNode& target_type_spec, const TypeSpecifierNode& source_type,
	const ASTNode* argument_node) {
	return tryBuildImplicitConvertingConstructorConversionPlan(target_type_spec, source_type, argument_node).has_value();
}

// C++20 [conv.array]/1: an lvalue or rvalue of type "array of N T" or
// "array of unknown bound of T" converts to a prvalue of type "pointer to T".
// For T[N][M], T is itself an array type, so the result is U(*)[M]. Already-
// pointer types, including T(*)[N], are not array objects and do not decay.
inline void applyArrayToPointerConversion(TypeSpecifierNode& spec) {
	if (spec.has_pointee_array_declarator() || !spec.is_array()) {
		return;
	}
	std::vector<size_t> inner_extents;
	const std::span<const size_t> source_dims = spec.array_dimensions();
	if (source_dims.size() > 1) {
		inner_extents.assign(source_dims.begin() + 1, source_dims.end());
	}
	spec.set_array(false, std::nullopt);
	spec.set_reference_qualifier(ReferenceQualifier::None);
	// The new level is the pointer produced by the conversion. Existing
	// levels belong to the array element type (for example, int*[2] has one
	// before decay and becomes int**).
	spec.add_pointer_level();
	if (!inner_extents.empty()) {
		spec.set_pointee_array_dimensions(inner_extents);
		spec.set_pointee_array_declarator(true);
	}
}

inline bool pointerToArrayExtentsCompatible(
	std::span<const size_t> from_extents,
	std::span<const size_t> to_extents) {
	if (from_extents.empty() || to_extents.empty()) {
		return true;
	}
	if (from_extents.size() != to_extents.size()) {
		return false;
	}
	for (size_t i = 0; i < from_extents.size(); ++i) {
		if (from_extents[i] != to_extents[i]) {
			return false;
		}
	}
	return true;
}

// C++20 [conv.ptr]: pointer conversions compare the complete pointee type.
// T* and T(*)[N] are distinct types; there is no implicit conversion between
// them except when the destination is cv void*.
inline bool pointerPointeeArrayTypesMatch(
	const TypeSpecifierNode& from,
	const TypeSpecifierNode& to) {
	if (from.has_pointee_array_declarator() != to.has_pointee_array_declarator()) {
		return false;
	}
	if (!from.has_pointee_array_declarator()) {
		return true;
	}
	return pointerToArrayExtentsCompatible(from.array_dimensions(), to.array_dimensions());
}

// Restore [dcl.ptr]/1 / [dcl.array] shape from a published struct member.
template <typename MemberLike>
inline void applyMemberDeclaratorShape(TypeSpecifierNode& member_type, const MemberLike& member) {
	if (member.pointer_depth > 0) {
		member_type.add_pointer_levels(member.pointer_depth);
	}
	if (member.pointee_array_declarator) {
		member_type.set_pointee_array_declarator(true);
		if (!member.array_dimensions.empty()) {
			member_type.set_pointee_array_dimensions(member.array_dimensions);
		}
		return;
	}
	if (!member.is_array) {
		return;
	}
	if (!member.array_dimensions.empty()) {
		member_type.set_array_dimensions(member.array_dimensions);
	} else {
		member_type.set_array(true, std::nullopt);
	}
}

// StructStaticMember keeps only the flat pointer/array projection, but retains
// the original declaration AST. Recover a non-projectable ordered declarator
// from it so a static member's exact interleaved shape survives into overload
// resolution and lowering.
inline const TypeSpecifierNode* staticMemberDeclaredType(
	const StructStaticMember& member) {
	if (!member.declaration.has_value()) {
		return nullptr;
	}
	const ASTNode& declaration = *member.declaration;
	if (declaration.is<DeclarationNode>()) {
		return &declaration.as<DeclarationNode>().type_specifier_node();
	}
	if (declaration.is<VariableDeclarationNode>()) {
		return &declaration.as<VariableDeclarationNode>()
				.declaration()
				.type_specifier_node();
	}
	return nullptr;
}

inline std::optional<TypeSpecifierNode> orderedTypeFromStaticMemberDeclaration(
	const StructStaticMember& member) {
	const TypeSpecifierNode* declared_type = staticMemberDeclaredType(member);
	if (declared_type == nullptr || !declared_type->has_ordered_declarator() ||
		declared_type->ordered_declarator_has_legacy_projection()) {
		return std::nullopt;
	}
	return *declared_type;
}

// Materialize the single parser-facing compatibility type for a static member.
// Published TypeId owns the declarator shape; the TypeIndex is retained only
// for legacy consumers that still require a base-type projection.
inline TypeSpecifierNode materializeStaticMemberTypeSpecifier(
	CanonicalTypeTable& canonical_types,
	const StructStaticMember& member,
	const Token& token) {
	if (member.canonical_type_id) {
		const CanonicalDeclaratorExport exported = exportCanonicalDeclarator(
			canonical_types,
			member.canonical_type_id);
		if (exported.status != CanonicalTypeImportStatus::Supported) {
			const TypeSpecifierNode* declared_type = staticMemberDeclaredType(member);
			if (exported.status == CanonicalTypeImportStatus::UnmigratedCallable &&
				declared_type != nullptr && declared_type->has_function_signature()) {
				const CanonicalTypeImport imported_declaration = importCanonicalType(
					canonical_types,
					*declared_type);
				if (imported_declaration.status == CanonicalTypeImportStatus::Supported &&
					imported_declaration.type == member.canonical_type_id) {
					return *declared_type;
				}
			}
			throw InternalError(
				"static member published TypeId cannot be materialized for parser lookup");
		}

		TypeSpecifierNode type(member.type_index, static_cast<int>(member.size * 8), token, CVQualifier::None, ReferenceQualifier::None);
		applyCanonicalDeclaratorBase(type, canonical_types, exported.base);
		type.set_ordered_declarator(exported.components);
		if (const TypeSpecifierNode* declared_type = staticMemberDeclaredType(member);
			declared_type != nullptr && declared_type->has_function_signature()) {
			type.set_function_signature(declared_type->function_signature());
		}
		return type;
	}

	if (std::optional<TypeSpecifierNode> ordered_type =
			orderedTypeFromStaticMemberDeclaration(member);
		ordered_type.has_value()) {
		return *ordered_type;
	}

	TypeSpecifierNode type(
		member.memberType(),
		TypeQualifier::None,
		static_cast<int>(member.size * 8),
		token,
		member.cv_qualifier);
	type.set_type_index(member.type_index);
	applyMemberDeclaratorShape(type, member);
	type.set_reference_qualifier(member.reference_qualifier);
	return type;
}

// A non-projectable ordered declarator cannot be flattened into the legacy
// pointer/array fields, so overload/conversion resolution must consume the
// ordered spine directly. Prefer canonical base identity; the TypeIndex and
// FunctionSignature checks below remain fallbacks when that base cannot import.
inline bool orderedDeclaratorBaseTypeMatches(const TypeSpecifierNode& from, const TypeSpecifierNode& to) {
	FrontendContext& context = requireFrontendContext();
	CanonicalTypeTable& table = context.canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	TypeSpecifierNode from_base = from;
	from_base.clear_declarator_shape();
	from_base.set_cv_qualifier(CVQualifier::None);
	TypeSpecifierNode to_base = to;
	to_base.clear_declarator_shape();
	to_base.set_cv_qualifier(CVQualifier::None);
	const std::optional<TypeId> from_type = tryImportSupportedCanonical(table, from_base);
	const std::optional<TypeId> to_type = tryImportSupportedCanonical(table, to_base);
	if (from_type.has_value() && to_type.has_value()) {
		return stripCanonicalTopCv(table, *from_type).first == stripCanonicalTopCv(table, *to_type).first;
	}
	const CanonicalTypeAlias from_canonical = canonicalize_type_alias(from.type_index());
	const CanonicalTypeAlias to_canonical = canonicalize_type_alias(to.type_index());
	const TypeIndex from_resolved = from_canonical.resolvedTypeIndex();
	const TypeIndex to_resolved = to_canonical.resolvedTypeIndex();
	const TypeCategory from_category = from_resolved.is_valid() ? from_resolved.category() : from.category();
	const TypeCategory to_category = to_resolved.is_valid() ? to_resolved.category() : to.category();
	if (from_category != to_category) {
		return false;
	}
	if (needs_type_index(from_category) && from_resolved.is_valid() && to_resolved.is_valid() && from_resolved != to_resolved) {
		return false;
	}
	if (from.has_function_signature() != to.has_function_signature()) {
		return false;
	}
	if (from.has_function_signature() && !FlashCpp::equalFunctionSignatureIdentity(from.function_signature(), to.function_signature())) {
		return false;
	}
	return true;
}

// Outer pointer pointee cv for an ordered pointer object. Arrays are transparent
// (an array takes its element type's cv), so this is the cv of the first
// non-array wrapper after the outermost pointer. A function or member-pointer
// pointee is not an object pointer and has no void* conversion.
inline std::optional<CVQualifier> orderedPointerVoidPointeeCv(
	const TypeSpecifierNode& type) {
	const std::span<const DeclaratorComponent> components =
		type.declarator_components();
	if (components.empty() ||
		components.front().kind != DeclaratorComponentKind::Pointer) {
		return std::nullopt;
	}
	for (size_t index = 1; index < components.size(); ++index) {
		switch (components[index].kind) {
		case DeclaratorComponentKind::Array:
		case DeclaratorComponentKind::UnknownBoundArray:
			continue;
		case DeclaratorComponentKind::Pointer:
			return components[index].cv_qualifier;
		default:
			return std::nullopt;
		}
	}
	return std::nullopt;
}

// Same ordered wrapper sequence ignoring per-level cv, so the qualification
// plan can decide cv compatibility separately. Kinds, array extents, callable
// positions, and member owners must match exactly.
inline bool sameOrderedDeclaratorShapeIgnoringCv(
	const TypeSpecifierNode& from, const TypeSpecifierNode& to) {
	const std::span<const DeclaratorComponent> from_components =
		from.declarator_components();
	const std::span<const DeclaratorComponent> to_components =
		to.declarator_components();
	if (from_components.size() != to_components.size()) {
		return false;
	}
	for (size_t index = 0; index < from_components.size(); ++index) {
		const DeclaratorComponent& lhs = from_components[index];
		const DeclaratorComponent& rhs = to_components[index];
		if (lhs.kind != rhs.kind || lhs.payload != rhs.payload ||
			lhs.member_owner != rhs.member_owner ||
			lhs.owner_identity_kind != rhs.owner_identity_kind) {
			return false;
		}
	}
	return true;
}

// C++20 [conv.qual] over the ordered pointer chain. Index 0 is the outermost
// pointer object; its cv may be added freely. Deeper pointees (including the
// innermost base) may only add cv when every shallower pointee pointer is
// const in the destination, so `const int (*(*)[3])[4]` is not reachable from
// `int (*(*)[3])[4]` while `int (* const (*)[3])[4]` and
// `const int (* const (*)[3])[4]` are.
inline ConversionPlan orderedDeclaratorCvConversionPlan(
	const TypeSpecifierNode& from, const TypeSpecifierNode& to) {
	auto allowsAddition = [](CVQualifier from_cv, CVQualifier to_cv) {
		return (static_cast<uint8_t>(from_cv) & ~static_cast<uint8_t>(to_cv)) == 0;
	};
	auto isConst = [](CVQualifier cv) {
		return (static_cast<uint8_t>(cv) &
			static_cast<uint8_t>(CVQualifier::Const)) != 0;
	};
	std::vector<CVQualifier> from_pointer_cv;
	std::vector<CVQualifier> to_pointer_cv;
	for (const DeclaratorComponent& component : from.declarator_components()) {
		if (component.kind == DeclaratorComponentKind::Pointer) {
			from_pointer_cv.push_back(component.cv_qualifier);
		}
	}
	for (const DeclaratorComponent& component : to.declarator_components()) {
		if (component.kind == DeclaratorComponentKind::Pointer) {
			to_pointer_cv.push_back(component.cv_qualifier);
		}
	}
	if (from_pointer_cv.size() != to_pointer_cv.size()) {
		return ConversionPlan::no_match();
	}
	bool changed = false;
	for (size_t index = 0; index < from_pointer_cv.size(); ++index) {
		if (!allowsAddition(from_pointer_cv[index], to_pointer_cv[index])) {
			return ConversionPlan::no_match();
		}
		if (from_pointer_cv[index] == to_pointer_cv[index]) {
			continue;
		}
		changed = true;
		// Deeper pointer level: every shallower pointee pointer must be const.
		for (size_t shallower = 1; shallower < index; ++shallower) {
			if (!isConst(to_pointer_cv[shallower])) {
				return ConversionPlan::no_match();
			}
		}
	}
	if (!allowsAddition(from.cv_qualifier(), to.cv_qualifier())) {
		return ConversionPlan::no_match();
	}
	if (from.cv_qualifier() != to.cv_qualifier()) {
		changed = true;
		// Changing the innermost base requires every pointee pointer to be const.
		for (size_t index = 1; index < to_pointer_cv.size(); ++index) {
			if (!isConst(to_pointer_cv[index])) {
				return ConversionPlan::no_match();
			}
		}
	}
	return changed ? ConversionPlan::qualification_adjustment()
			   : ConversionPlan::exact_match();
}

// Outermost ordered component is a pointer object. Flat pointer types that
// are not themselves array objects count too, so a decayed ordered array can
// target `T*` or `cv void*`.
inline bool orderedDeclaratorIsPointerObject(const TypeSpecifierNode& type) {
	if (type.has_ordered_declarator() && !type.declarator_components().empty()) {
		return type.declarator_components().front().kind ==
			DeclaratorComponentKind::Pointer;
	}
	return type.is_pointer() && !type.is_array();
}

// Outermost ordered component is a pointer-to-member object. This is a
// [conv.bool] source in its own right but must not be treated as an object
// pointer for decay or pointer-conversion targets, so it stays a separate
// predicate from orderedDeclaratorIsPointerObject.
inline bool orderedDeclaratorIsMemberPointerObject(const TypeSpecifierNode& type) {
	if (type.has_ordered_declarator() && !type.declarator_components().empty()) {
		const DeclaratorComponentKind kind = type.declarator_components().front().kind;
		return kind == DeclaratorComponentKind::MemberObjectPointer ||
			kind == DeclaratorComponentKind::MemberFunctionPointer;
	}
	return type.is_member_object_pointer() || type.is_member_function_pointer();
}

// Outermost ordered component is an array object. Pointer-to-array shapes are
// pointer objects and do not decay ([conv.array]/1).
inline bool orderedDeclaratorIsArrayObject(const TypeSpecifierNode& type) {
	if (!type.has_ordered_declarator() || type.declarator_components().empty()) {
		return false;
	}
	const DeclaratorComponentKind kind = type.declarator_components().front().kind;
	return kind == DeclaratorComponentKind::Array ||
		kind == DeclaratorComponentKind::UnknownBoundArray;
}

// [stmt.ranged]: one outermost element of a non-projectable array object.
// int (*a[N])[4] yields int (*)[4]. An unknown or empty bound is not a range.
inline bool tryGetOrderedArrayObjectElement(const TypeSpecifierNode& type, TypeSpecifierNode& element, size_t& element_count) {
	if (!orderedDeclaratorIsArrayObject(type) || type.is_array() || type.declarator_components().empty()) {
		return false;
	}
	const DeclaratorComponent& outer = type.declarator_components().front();
	if (outer.kind != DeclaratorComponentKind::Array || outer.payload == 0) {
		return false;
	}
	element = type;
	if (!element.remove_outermost_ordered_declarator_component()) {
		return false;
	}
	element_count = static_cast<size_t>(outer.payload);
	return true;
}

// C++20 [conv.array]/1 for a non-projectable array: the outermost bound becomes
// a pointer and the element type, including further interleaving, stays put.
inline void decayOrderedArrayToPointer(TypeSpecifierNode& spec) {
	spec.remove_outermost_ordered_declarator_component();
	spec.prepend_ordered_declarator_component(
		DeclaratorComponent::pointer(CVQualifier::None));
}

// Outermost ordered component is a function object. A pointer to a function
// is already a pointer object and does not decay ([conv.func]/1).
inline bool orderedDeclaratorIsFunctionObject(const TypeSpecifierNode& type) {
	if (!type.has_ordered_declarator() || type.declarator_components().empty()) {
		return false;
	}
	return type.declarator_components().front().kind ==
		DeclaratorComponentKind::Function;
}

// C++20 [conv.func]/1: the function type stays, and a pointer is added outside it.
inline void decayOrderedFunctionToPointer(TypeSpecifierNode& spec) {
	spec.prepend_ordered_declarator_component(
		DeclaratorComponent::pointer(CVQualifier::None));
}

inline bool orderedDeclaratorIsLvalueReference(
	const TypeSpecifierNode& type) {
	if (!type.has_ordered_declarator() || type.declarator_components().empty()) {
		return false;
	}
	return type.declarator_components().front().kind ==
		DeclaratorComponentKind::LValueReference;
}

inline bool orderedDeclaratorIsRvalueReference(
	const TypeSpecifierNode& type) {
	if (!type.has_ordered_declarator() || type.declarator_components().empty()) {
		return false;
	}
	return type.declarator_components().front().kind ==
		DeclaratorComponentKind::RValueReference;
}

inline bool orderedDeclaratorIsReference(const TypeSpecifierNode& type) {
	return orderedDeclaratorIsLvalueReference(type) ||
		orderedDeclaratorIsRvalueReference(type);
}

// Peel an outermost ordered reference and the flat reference qualifier so the
// remaining spine is the referred-to type.
inline void stripOrderedReference(TypeSpecifierNode& spec) {
	if (orderedDeclaratorIsReference(spec)) {
		spec.remove_outermost_ordered_declarator_component();
	}
	spec.set_reference_qualifier(ReferenceQualifier::None);
}

inline TypeId canonicalPromotedFixedEnumUnderlyingType(
	CanonicalTypeTable& table,
	TypeId underlying_type) {
	const CanonicalTypeNode underlying = table.node(
		stripCanonicalTopCv(table, underlying_type).first);
	if (underlying.kind != CanonicalTypeKind::Builtin) {
		return {};
	}
	const std::optional<TypeCategory> underlying_category =
		canonicalBuiltinToTypeCategory(underlying.builtin);
	if (!underlying_category.has_value() ||
		!isIntegralType(*underlying_category)) {
		return {};
	}
	const TypeCategory promoted_category =
		promote_integer_type(*underlying_category);
	if (promoted_category == *underlying_category) {
		return {};
	}
	const TypeSpecifierNode promoted_syntax(
		promoted_category,
		TypeQualifier::None,
		get_type_size_bits(promoted_category),
		Token{},
		CVQualifier::None);
	const std::optional<TypeId> imported = tryImportSupportedCanonical(table, promoted_syntax);
	if (!imported.has_value()) {
		throw InternalError("canonical enum promotion type is not importable");
	}
	return *imported;
}

inline std::optional<int> tryCompareFixedEnumPromotionTargets(
	const TypeSpecifierNode& argument_type,
	const TypeSpecifierNode& lhs_parameter,
	const TypeSpecifierNode& rhs_parameter) {
	FrontendContext* const context = FrontendContext::active();
	if (context == nullptr) {
		return std::nullopt;
	}
	CanonicalTypeTable& table = context->canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	TypeSpecifierNode canonical_argument = argument_type;
	if (canonical_argument.category() == TypeCategory::Enum) {
		tryBindPublishedTypeEntity(canonical_argument);
	}
	const std::optional<TypeId> argument_import = tryImportSupportedCanonical(table, canonical_argument);
	const std::optional<TypeId> lhs_import = tryImportSupportedCanonical(table, lhs_parameter);
	const std::optional<TypeId> rhs_import = tryImportSupportedCanonical(table, rhs_parameter);
	if (!argument_import.has_value() || !lhs_import.has_value() ||
		!rhs_import.has_value()) {
		return std::nullopt;
	}
	const TypeId argument = stripCanonicalTopCv(
		table,
		canonicalTypeWithoutReference(table, *argument_import)).first;
	if (table.node(argument).kind != CanonicalTypeKind::Enum) {
		return 0;
	}
	const EntityId entity = table.enumEntity(argument);
	if (!table.hasEnumLayout(entity)) {
		return std::nullopt;
	}
	const CanonicalEnumLayout layout = table.enumLayout(entity);
	if (hasCanonicalEnumLayoutFlag(
			layout.flags, CanonicalEnumLayoutFlags::Scoped) ||
		!hasCanonicalEnumLayoutFlag(
			layout.flags, CanonicalEnumLayoutFlags::FixedUnderlying)) {
		return 0;
	}
	const TypeId promoted_underlying =
		canonicalPromotedFixedEnumUnderlyingType(table, layout.underlying_type);
	if (!promoted_underlying || promoted_underlying == layout.underlying_type) {
		return 0;
	}
	const TypeId lhs_target = stripCanonicalTopCv(
		table,
		canonicalTypeWithoutReference(table, *lhs_import)).first;
	const TypeId rhs_target = stripCanonicalTopCv(
		table,
		canonicalTypeWithoutReference(table, *rhs_import)).first;
	if (lhs_target == layout.underlying_type &&
		rhs_target == promoted_underlying) {
		return -1;
	}
	if (rhs_target == layout.underlying_type &&
		lhs_target == promoted_underlying) {
		return 1;
	}
	return 0;
}

// Plan the C++20 pointer-to-member conversions from canonical identities. A
// member pointer conversion may change only the owner; a member-function
// pointer may additionally relax a noexcept function type.
inline std::optional<ConversionPlan> tryBuildCanonicalMemberPointerConversionPlan(CanonicalTypeTable& table, TypeId source_type, TypeId target_type) {
	const TypeId source_member = stripCanonicalTopCv(table, source_type).first;
	const TypeId target_member = stripCanonicalTopCv(table, target_type).first;
	const CanonicalTypeNode source_node = table.node(source_member);
	const CanonicalTypeNode target_node = table.node(target_member);
	const bool source_is_member_pointer =
		source_node.kind == CanonicalTypeKind::MemberObjectPointer ||
		source_node.kind == CanonicalTypeKind::MemberFunctionPointer;
	if (source_node.kind != target_node.kind || !source_is_member_pointer) {
		return ConversionPlan::no_match();
	}
	if (source_node.kind == CanonicalTypeKind::MemberFunctionPointer) {
		const TypeId source_function = stripCanonicalTopCv(table, source_node.child).first;
		const TypeId target_function = stripCanonicalTopCv(table, target_node.child).first;
		const ExprId source_dependent_noexcept = table.functionDependentNoexcept(source_function);
		const ExprId target_dependent_noexcept = table.functionDependentNoexcept(target_function);
		if ((source_dependent_noexcept || target_dependent_noexcept) && source_dependent_noexcept != target_dependent_noexcept) {
			return std::nullopt;
		}
	}
	const TypeId source_owner = table.memberPointerOwner(source_member);
	const TypeId target_owner = table.memberPointerOwner(target_member);
	if (source_owner == target_owner) {
		return buildCanonicalStructuralConversionPlan(table, source_member, target_member);
	}
	const std::optional<DerivedBaseConversionKind> owner_conversion = classifyCanonicalDerivedBaseConversion(table, target_owner, source_owner);
	if (!owner_conversion.has_value()) {
		// The owner conversion is unavailable until its canonical relation is
		// published. A syntax retry cannot prove that relation for these TypeIds.
		return ConversionPlan::no_match();
	}
	if (*owner_conversion != DerivedBaseConversionKind::UniquePublicNonVirtual) {
		return ConversionPlan::no_match();
	}
	TypeId normalized_source{};
	if (source_node.kind == CanonicalTypeKind::MemberObjectPointer) {
		normalized_source = table.memberObjectPointer(target_owner, table.memberPointerPointee(source_member));
	} else {
		normalized_source = table.memberFunctionPointer(target_owner, source_node.child);
	}
	const ConversionPlan member_type_plan = buildCanonicalStructuralConversionPlan(table, normalized_source, target_member);
	if (!member_type_plan.is_valid || (member_type_plan.kind != StandardConversionKind::None &&
		member_type_plan.kind != StandardConversionKind::QualificationAdjustment)) {
		return ConversionPlan::no_match();
	}
	return ConversionPlan{
		ConversionRank::Conversion,
		StandardConversionKind::PointerConversion,
		true,
		ConversionRank::NoMatch,
		{},
		target_owner};
}

// Try the structural planner for an ordered overload conversion. Imports are
// speculative: overload candidate checks must not publish temporary TypeIds.
// A null result means the importer or reference-binding rules still need the
// syntax compatibility path; a returned no-match is authoritative for a
// supported non-reference canonical type pair.
inline std::optional<ConversionPlan> tryBuildCanonicalOrderedConversionPlan(const TypeSpecifierNode& from, const TypeSpecifierNode& to) {
	if (to.is_reference() || to.is_rvalue_reference() ||
		orderedDeclaratorIsReference(from) ||
		orderedDeclaratorIsReference(to)) {
		return std::nullopt;
	}
	FrontendContext* const context = FrontendContext::active();
	if (context == nullptr) {
		return std::nullopt;
	}
	CanonicalTypeTable& table = context->canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	// By-value conversion uses the referred-to object type; source value category
	// is already handled by reference-binding candidates.
	TypeSpecifierNode source_value = from;
	source_value.set_reference_qualifier(ReferenceQualifier::None);
	const CanonicalTypeImport from_import = importCanonicalType(table, source_value);
	if (from_import.status == CanonicalTypeImportStatus::Invalid) {
		return ConversionPlan::no_match();
	}
	if (from_import.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	const CanonicalTypeImport to_import = importCanonicalType(table, to);
	if (to_import.status == CanonicalTypeImportStatus::Invalid) {
		return ConversionPlan::no_match();
	}
	if (to_import.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	const CanonicalTypeKind from_kind = table.node(
		table.withoutTopLevelQualifiers(from_import.type)).kind;
	const CanonicalTypeKind to_kind = table.node(
		table.withoutTopLevelQualifiers(to_import.type)).kind;
	if (from_kind == CanonicalTypeKind::LValueReference ||
		from_kind == CanonicalTypeKind::RValueReference ||
		to_kind == CanonicalTypeKind::LValueReference ||
		to_kind == CanonicalTypeKind::RValueReference) {
		return std::nullopt;
	}
	if ((from_kind == CanonicalTypeKind::MemberObjectPointer || from_kind == CanonicalTypeKind::MemberFunctionPointer) && from_kind == to_kind) {
		return tryBuildCanonicalMemberPointerConversionPlan(table, from_import.type, to_import.type);
	}
	return buildCanonicalStructuralConversionPlan(
		table, from_import.type, to_import.type);
}

inline CanonicalTypeImport importCanonicalOverloadNominalType(CanonicalTypeTable& table, const TypeSpecifierNode& syntax) {
	CanonicalTypeImport imported = importCanonicalType(table, syntax);
	if ((imported.status != CanonicalTypeImportStatus::Unresolved &&
		imported.status != CanonicalTypeImportStatus::UnmigratedNominal) ||
		!syntax.type_index().is_valid() || syntax.has_ordered_declarator() ||
		!syntax.pointer_levels().empty() || syntax.is_array() ||
		syntax.reference_qualifier() != ReferenceQualifier::None) {
		return imported;
	}
	const TypeInfo* type_info = tryGetTypeInfo(syntax.type_index());
	if (type_info == nullptr || canonicalClassStructInfoFromTypeInfo(*type_info) == nullptr) {
		return imported;
	}
	imported = importCanonicalClassTypeInfo(table, *type_info);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return imported;
	}
	const CanonicalTypeKind kind = table.node(imported.type).kind;
	if (kind != CanonicalTypeKind::Record &&
		kind != CanonicalTypeKind::TemplateSpecialization) {
		return CanonicalTypeImport{{}, CanonicalTypeImportStatus::Unresolved};
	}
	imported.type = table.qualify(imported.type, syntax.cv_qualifier());
	return imported;
}

// Use canonical identity for scalar builtin, projectable pointer/array, and
// imported function and member-function pointer pairs. Unsupported callable
// families remain on their compatibility paths.
inline std::optional<ConversionPlan> tryBuildCanonicalProjectableConversionPlan(
	const TypeSpecifierNode& from,
	const TypeSpecifierNode& to,
	ValueCategory source_category) {
	// The source is already a by-value type. source_category carries the
	// expression's value category so no specifier marker has to be stripped.
	// The canonical plan distinguishes scalar values from pointer shapes and
	// checks qualifiers at each pointee level.
	if (source_category == ValueCategory::LValue && from.is_lvalue_reference()) {
		throw InternalError("canonical projectable conversion: lvalue marker on by-value source");
	}
	const auto isCallablePointer = [](const TypeSpecifierNode& type) {
		return type.is_function_pointer() || type.is_member_function_pointer() || type.is_member_object_pointer();
	};
	// An array object has no implicit conversion to a non-bool builtin scalar;
	// its standard conversions are array-to-pointer decay and pointer-like to
	// bool. Class targets stay on their converting-constructor path.
	if (from.is_array() && !from.has_pointee_array_declarator() && to.runtime_pointer_depth() == 0 &&
		!to.is_array_object() && !to.is_reference() && !to.is_rvalue_reference() &&
		!orderedDeclaratorIsReference(to) && is_builtin_type(to.category()) &&
		to.category() != TypeCategory::Bool && to.category() != TypeCategory::Void) {
		return ConversionPlan::no_match();
	}
	if (from.is_member_object_pointer_type() && to.is_member_object_pointer_type()) {
		FrontendContext* const context = FrontendContext::active();
		if (context == nullptr) {
			return std::nullopt;
		}
		CanonicalTypeTable& table = context->canonicalTypes();
		CanonicalTypeTransaction transaction(table);
		const CanonicalTypeImport from_import = importCanonicalType(table, from);
		if (from_import.status == CanonicalTypeImportStatus::Invalid) {
			return ConversionPlan::no_match();
		}
		if (from_import.status != CanonicalTypeImportStatus::Supported) {
			return std::nullopt;
		}
		const CanonicalTypeImport to_import = importCanonicalType(table, to);
		if (to_import.status == CanonicalTypeImportStatus::Invalid) {
			return ConversionPlan::no_match();
		}
		if (to_import.status != CanonicalTypeImportStatus::Supported) {
			return std::nullopt;
		}
		TypeId source_type = from_import.type;
		while (table.node(source_type).kind == CanonicalTypeKind::LValueReference ||
			table.node(source_type).kind == CanonicalTypeKind::RValueReference) {
			source_type = table.node(source_type).child;
		}
		const CanonicalTypeKind target_kind = table.node(
			stripCanonicalTopCv(table, to_import.type).first).kind;
		if (target_kind == CanonicalTypeKind::LValueReference ||
			target_kind == CanonicalTypeKind::RValueReference) {
			return std::nullopt;
		}
		return tryBuildCanonicalMemberPointerConversionPlan(table, source_type, to_import.type);
	}
	const bool may_be_pointer_to_bool = to.category() == TypeCategory::Bool && to.runtime_pointer_depth() == 0 &&
		(from.runtime_pointer_depth() > 0 || from.has_function_signature() || from.is_member_object_pointer_type() || isCallablePointer(from));
	if ((from.has_function_signature() && to.has_function_signature()) || may_be_pointer_to_bool) {
		if (to.is_reference() || to.is_rvalue_reference() ||
			orderedDeclaratorIsReference(to)) {
			return std::nullopt;
		}
		FrontendContext* const context = FrontendContext::active();
		if (context == nullptr) {
			return std::nullopt;
		}
		CanonicalTypeTable& table = context->canonicalTypes();
		CanonicalTypeTransaction transaction(table);
		const CanonicalTypeImport from_import = may_be_pointer_to_bool ? importCanonicalNominalComponent(table, from, CanonicalTypeImportContext::Exact)
			: importCanonicalType(table, from);
		if (from_import.status == CanonicalTypeImportStatus::Invalid) {
			return ConversionPlan::no_match();
		}
		if (from_import.status != CanonicalTypeImportStatus::Supported) {
			return std::nullopt;
		}
		const CanonicalTypeImport to_import = importCanonicalType(table, to);
		if (to_import.status == CanonicalTypeImportStatus::Invalid) {
			return ConversionPlan::no_match();
		}
		if (to_import.status != CanonicalTypeImportStatus::Supported) {
			return std::nullopt;
		}
		TypeId source_type = from_import.type;
		for (;;) {
			const CanonicalTypeNode source_node = table.node(source_type);
			if (source_node.kind != CanonicalTypeKind::LValueReference &&
				source_node.kind != CanonicalTypeKind::RValueReference) {
				break;
			}
			source_type = source_node.child;
		}
		source_type = stripCanonicalTopCv(table, source_type).first;
		const TypeId target_type = stripCanonicalTopCv(table, to_import.type).first;
		if (may_be_pointer_to_bool) {
			const CanonicalTypeNode target = table.node(target_type);
			const CanonicalTypeKind source_kind = table.node(source_type).kind;
			// [conv.bool]: pointer Boolean conversions follow the source lvalue
			// transformation or function decay, independent of the pointee type.
			if (target.kind == CanonicalTypeKind::Builtin && target.builtin == CanonicalBuiltinKind::Bool &&
				(source_kind == CanonicalTypeKind::Pointer || source_kind == CanonicalTypeKind::Function ||
					source_kind == CanonicalTypeKind::MemberFunctionPointer || source_kind == CanonicalTypeKind::MemberObjectPointer)) {
				return buildCanonicalStructuralConversionPlan(table, source_type, target_type);
			}
			return std::nullopt;
		}
		if (table.node(source_type).kind == CanonicalTypeKind::Function && table.node(target_type).kind == CanonicalTypeKind::Pointer) {
			return buildCanonicalStructuralConversionPlan(table, source_type, target_type);
		}
		auto isMemberFunctionPointer = [&table](TypeId type) {
			return table.node(stripCanonicalTopCv(table, type).first).kind == CanonicalTypeKind::MemberFunctionPointer;
		};
		const bool is_function_pointer_pair = canonicalFunctionPointerTarget(table, source_type) && canonicalFunctionPointerTarget(table, target_type);
		const bool is_member_function_pointer_pair = isMemberFunctionPointer(source_type) && isMemberFunctionPointer(target_type);
		if (!is_function_pointer_pair && !is_member_function_pointer_pair) {
			return std::nullopt;
		}
		if (is_member_function_pointer_pair) {
			return tryBuildCanonicalMemberPointerConversionPlan(table, source_type, target_type);
		}
		return buildCanonicalStructuralConversionPlan(table, source_type, target_type);
	}
	auto hasNonRecursiveBaseType = [](const TypeSpecifierNode& type) {
		if (type.has_function_signature() || type.has_template_specialization() ||
			type.has_dependent_name_type() || type.has_template_parameter_identity() ||
			type.has_template_parameter_decl() || type.has_member_class() ||
			type.has_concept_constraint() || type.is_pack_expansion()) {
			return false;
		}
		for (const DeclaratorComponent& component : type.declarator_components()) {
			if (component.kind == DeclaratorComponentKind::Function ||
				component.kind == DeclaratorComponentKind::MemberObjectPointer ||
				component.kind == DeclaratorComponentKind::MemberFunctionPointer) {
				return false;
			}
		}
		const TypeCategory category = type.category();
		return is_builtin_type(category) || category == TypeCategory::Struct ||
			category == TypeCategory::Enum;
	};
	const bool from_pointer = from.is_pointer();
	const bool to_pointer = to.is_pointer();
	const bool from_scalar = !from_pointer && !from.is_array();
	const bool to_scalar = !to_pointer && !to.is_array();
	const bool may_be_pointer_pair = from_pointer && to_pointer;
	const bool may_be_array_decay = from.is_array() && to_pointer;
	const bool may_be_boolean_conversion = !from_scalar && to.category() == TypeCategory::Bool && to_scalar;
	const bool may_be_builtin_to_pointer = is_builtin_type(from.category()) && from_scalar && to_pointer;
	const bool may_be_builtin_conversion = (is_builtin_type(from.category()) || from.category() == TypeCategory::Enum) &&
		is_builtin_type(to.category()) && from_scalar && to_scalar;
	const bool may_be_nominal_object_conversion = from.category() == TypeCategory::Struct && to.category() == TypeCategory::Struct &&
		from_scalar && to_scalar && !from.has_ordered_declarator() && !to.has_ordered_declarator();
	// The nominal-component recovery exists only to rebuild identity from a
	// published TypeIndex. Entity-stamped pointers without one must keep the
	// regular import so distinct records still reach the base-relation check.
	const bool may_be_same_record_pointer_conversion = may_be_pointer_pair && from.category() == TypeCategory::Struct &&
		to.category() == TypeCategory::Struct && from.runtime_pointer_depth() == 1 && to.runtime_pointer_depth() == 1 &&
		from.type_index().is_valid() && to.type_index().is_valid() && from.type_index() == to.type_index() &&
		!from.is_array() && !to.is_array();
	// [over.match.copy]/1: a non-class argument can initialize a class parameter
	// through that class's converting constructor. Ask the published constructor
	// schema before deferring to the syntax compatibility tail.
	if (from_scalar && to_scalar && to.category() == TypeCategory::Struct &&
		from.category() != TypeCategory::Struct && !to.has_ordered_declarator()) {
		if (const std::optional<ConversionPlan> constructor_plan = tryBuildConvertingConstructorConversionPlan(to, from);
			constructor_plan.has_value()) {
			return *constructor_plan;
		}
	}
	if (((from.is_reference() || orderedDeclaratorIsReference(from)) && !may_be_nominal_object_conversion && !may_be_same_record_pointer_conversion) ||
		to.is_reference() || orderedDeclaratorIsReference(to) ||
		(!may_be_pointer_pair && !may_be_array_decay &&
			!may_be_boolean_conversion && !may_be_builtin_to_pointer &&
			!may_be_builtin_conversion && !may_be_nominal_object_conversion) ||
		(!may_be_nominal_object_conversion &&
			(!hasNonRecursiveBaseType(from) || !hasNonRecursiveBaseType(to)))) {
		return std::nullopt;
	}
	FrontendContext* const context = FrontendContext::active();
	if (context == nullptr) {
		return std::nullopt;
	}
	CanonicalTypeTable& table = context->canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	if (may_be_nominal_object_conversion) {
		const CanonicalTypeImport source_import = from.is_reference() ? importCanonicalNominalComponent(table, from, CanonicalTypeImportContext::Exact)
			: importCanonicalOverloadNominalType(table, from);
		const CanonicalTypeImport target_import = importCanonicalOverloadNominalType(table, to);
		if (source_import.status == CanonicalTypeImportStatus::Invalid || target_import.status == CanonicalTypeImportStatus::Invalid) {
			return ConversionPlan::no_match();
		}
		if (source_import.status != CanonicalTypeImportStatus::Supported || target_import.status != CanonicalTypeImportStatus::Supported) {
			return std::nullopt;
		}
		const TypeId source = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, source_import.type)).first;
		const TypeId target = stripCanonicalTopCv(table, target_import.type).first;
		// [over.best.ics]/6: a same-class argument is an identity conversion to a
		// by-value parameter. Initialization still selects the copy or move constructor.
		if (source == target) {
			return ConversionPlan::exact_match();
		}
		if (from.is_reference() || !table.hasClassBaseSchema(source) || !table.hasClassBaseSchema(target)) {
			return std::nullopt;
		}
		const auto base_conversion = classifyCanonicalDerivedBaseConversion(table, source, target);
		if (base_conversion == DerivedBaseConversionKind::UniquePublicNonVirtual || base_conversion == DerivedBaseConversionKind::PublicVirtual) {
			return ConversionPlan{ConversionRank::Conversion, StandardConversionKind::DerivedToBase, true};
		}
		// Defer to the caller's user-defined conversion selection. Accessibility
		// is checked after overload selection ([class.access]/4-5).
		return std::nullopt;
	}
	TypeSpecifierNode canonical_from = from;
	if (from.category() == TypeCategory::Enum) {
		tryBindPublishedTypeEntity(canonical_from);
	}
	const CanonicalTypeImport from_import = may_be_same_record_pointer_conversion
		? importCanonicalNominalComponent(table, canonical_from, CanonicalTypeImportContext::Exact) : importCanonicalType(table, canonical_from);
	if (from_import.status == CanonicalTypeImportStatus::Invalid) {
		return ConversionPlan::no_match();
	}
	if (from_import.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	const CanonicalTypeImport to_import = may_be_same_record_pointer_conversion
		? importCanonicalNominalComponent(table, to, CanonicalTypeImportContext::Exact) : importCanonicalType(table, to);
	if (to_import.status == CanonicalTypeImportStatus::Invalid) {
		return ConversionPlan::no_match();
	}
	if (to_import.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	const CanonicalTypeNode from_node = table.node(stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, from_import.type)).first);
	const CanonicalTypeNode to_node = table.node(
		stripCanonicalTopCv(table, to_import.type).first);
	if (may_be_same_record_pointer_conversion) {
		if (from_node.kind != CanonicalTypeKind::Pointer || to_node.kind != CanonicalTypeKind::Pointer) {
			return std::nullopt;
		}
		const TypeId pointee = stripCanonicalTopCv(table, from_node.child).first;
		if (!isCanonicalClassTypeKind(table.node(pointee).kind) || pointee != stripCanonicalTopCv(table, to_node.child).first) {
			return std::nullopt;
		}
		// [conv.lval] drops the pointer object's cv. A pointer alias can carry
		// that cv in the legacy base projection, so recover the pointee cv
		// before comparing these canonical pointer types under [conv.qual].
		const TypeId source = table.pointer(table.qualify(pointee, from.pointee_cv_for_pointer_conversion()));
		const TypeId target = table.pointer(table.qualify(pointee, to.pointee_cv_for_pointer_conversion()));
		return buildCanonicalStructuralConversionPlan(table, source, target);
	}
	const bool is_enum_arithmetic_conversion =
		from_node.kind == CanonicalTypeKind::Enum &&
		to_node.kind == CanonicalTypeKind::Builtin &&
		(isIntegralType(to.category()) || isFloatingPointType(to.category()));
	if (is_enum_arithmetic_conversion) {
		const EntityId enum_entity = table.enumEntity(
			stripCanonicalTopCv(table, from_import.type).first);
		if (!table.hasEnumLayout(enum_entity)) {
			return std::nullopt;
		}
		const CanonicalEnumLayout layout = table.enumLayout(enum_entity);
		if (hasCanonicalEnumLayoutFlag(
				layout.flags, CanonicalEnumLayoutFlags::Scoped)) {
			// Keep the scoped-enum compatibility route until overload failure can
			// emit ScopedEnumImplicitConversion instead of a generic no-viable-call
			// diagnostic. Semantic analysis still rejects the selected conversion.
			return std::nullopt;
		}
		const bool has_fixed_underlying_type = hasCanonicalEnumLayoutFlag(
			layout.flags, CanonicalEnumLayoutFlags::FixedUnderlying);
		const TypeId promotion_type = has_fixed_underlying_type
			? layout.underlying_type
			: layout.unfixed_promotion_type;
		if (!promotion_type) {
			return std::nullopt;
		}
		const TypeId target_type = stripCanonicalTopCv(
			table, to_import.type).first;
		if (has_fixed_underlying_type) {
			const TypeId promoted_underlying =
				canonicalPromotedFixedEnumUnderlyingType(
					table, layout.underlying_type);
			const TypeId underlying_type = stripCanonicalTopCv(
				table, layout.underlying_type).first;
			if (target_type == underlying_type ||
				(promoted_underlying &&
					stripCanonicalTopCv(table, promoted_underlying).first == target_type)) {
				return ConversionPlan{ConversionRank::Promotion,
					StandardConversionKind::IntegralPromotion, true};
			}
		} else if (stripCanonicalTopCv(table, promotion_type).first == target_type) {
			return ConversionPlan{ConversionRank::Promotion,
				StandardConversionKind::IntegralPromotion, true};
		}
		if (to_node.builtin == CanonicalBuiltinKind::Bool) {
			return ConversionPlan{ConversionRank::Conversion,
				StandardConversionKind::BooleanConversion, true};
		}
		return ConversionPlan{ConversionRank::Conversion,
			isFloatingPointType(to.category())
				? StandardConversionKind::FloatingIntegralConversion
				: StandardConversionKind::IntegralConversion,
			true};
	}
	const bool is_pointer_pair = from_node.kind == CanonicalTypeKind::Pointer &&
		to_node.kind == CanonicalTypeKind::Pointer;
	const bool is_array_decay = from_node.kind == CanonicalTypeKind::Array &&
		to_node.kind == CanonicalTypeKind::Pointer;
	const bool is_boolean_conversion =
		to_node.kind == CanonicalTypeKind::Builtin &&
		to_node.builtin == CanonicalBuiltinKind::Bool &&
		(from_node.kind == CanonicalTypeKind::Pointer ||
			from_node.kind == CanonicalTypeKind::Array);
	const bool is_builtin_conversion =
		from_node.kind == CanonicalTypeKind::Builtin &&
		to_node.kind == CanonicalTypeKind::Builtin;
	const bool is_builtin_to_pointer = from_node.kind == CanonicalTypeKind::Builtin && to_node.kind == CanonicalTypeKind::Pointer;
	if (!is_pointer_pair && !is_array_decay && !is_boolean_conversion && !is_builtin_conversion && !is_builtin_to_pointer) {
		return std::nullopt;
	}
	if (is_pointer_pair) {
		const CanonicalTypeNode source_pointer = table.node(stripCanonicalTopCv(table, from_import.type).first);
		const CanonicalTypeNode target_pointer = table.node(stripCanonicalTopCv(table, to_import.type).first);
		const auto [source_pointee, source_pointee_cv] = stripCanonicalTopCv(table, source_pointer.child);
		const auto [target_pointee, target_pointee_cv] = stripCanonicalTopCv(table, target_pointer.child);
		const CanonicalTypeNode source_pointee_node = table.node(source_pointee);
		const CanonicalTypeNode target_pointee_node = table.node(target_pointee);
		if (source_pointee_node.kind == CanonicalTypeKind::Record && target_pointee_node.kind == CanonicalTypeKind::Record &&
			source_pointee != target_pointee) {
			if ((static_cast<uint8_t>(source_pointee_cv) & ~static_cast<uint8_t>(target_pointee_cv)) != 0) {
				return ConversionPlan::no_match();
			}
			const auto base_conversion = classifyCanonicalDerivedBaseConversion(table, source_pointee, target_pointee);
			if (base_conversion == DerivedBaseConversionKind::UniquePublicNonVirtual || base_conversion == DerivedBaseConversionKind::PublicVirtual) {
				// The class schema is prepublished, so its TypeId survives the
				// transaction that rolls back the imported pointer wrappers.
				return ConversionPlan::derivedBasePointer(target_pointee);
			}
			// Distinct record pointees require published class-base facts.
			// Missing schemas, inaccessible and ambiguous paths fail closed.
			return ConversionPlan::no_match();
		}
	}
	const ConversionPlan plan = buildCanonicalStructuralConversionPlan(
		table, from_import.type, to_import.type);
	if (!plan.is_valid) {
		// The canonical shape distinguishes a builtin value from a pointer
		// to that builtin. A rejected pointer conversion is authoritative.
		// Unsized and dependent arrays still need their extent and decay facts.
		if (is_pointer_pair || is_builtin_to_pointer || (is_array_decay && !from.has_unsized_outer_array_dimension() &&
			!table.hasDependentTypeComponents(from_import.type) && !table.hasDependentTypeComponents(to_import.type))) {
			return plan;
		}
		return std::nullopt;
	}
	return plan;
}

// Conversion-function schema publication is still pending. Resolve the
// compatibility declaration container by canonical class identity.
inline const TypeInfo* tryFindCanonicalOverloadClassTypeInfo(CanonicalTypeTable& table, TypeId class_type) {
	const CanonicalTypeKind kind = table.node(class_type).kind;
	if (kind == CanonicalTypeKind::Record) {
		return tryFindTypeInfoByEntityId(table.recordEntity(class_type));
	}
	if (kind != CanonicalTypeKind::TemplateSpecialization) {
		return nullptr;
	}
	for (size_t slot = 1; slot < getTypeInfoCount(); ++slot) {
		const TypeInfo* const type_info = tryGetTypeInfo(TypeIndex{slot});
		if (type_info == nullptr || type_info->getStructInfo() == nullptr) {
			continue;
		}
		CanonicalTypeTransaction transaction(table);
		const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, *type_info);
		if (imported.status == CanonicalTypeImportStatus::Supported && imported.type == class_type) {
			transaction.commit();
			return type_info;
		}
	}
	return nullptr;
}

// Enumerate a record's member functions through the canonical member-function
// schema. The schema supplies the lookup identity and ordinal; the legacy
// declaration remains the payload for AST-level conversion ranking. A record
// whose schema cannot be published keeps the legacy walk as a fallback.
template <typename Predicate, typename Visitor>
inline void forEachCanonicalMemberFunction(CanonicalTypeTable& table, TypeId owner, const StructTypeInfo& record,
	Predicate&& predicate, Visitor&& visitor) {
	if (tryPublishCanonicalMemberFunctionSignatures(table, owner, record)) {
		const size_t count = table.memberFunctionSchemaCount(owner);
		for (size_t index = 0; index < count; ++index) {
			const CanonicalMemberFunction function = table.memberFunctionAt(owner, index);
			if (function.ordinal >= record.member_functions.size()) {
				continue;
			}
			const StructMemberFunction& member = record.member_functions[function.ordinal];
			if (predicate(&function, member)) {
				visitor(member);
			}
		}
		return;
	}
	for (const StructMemberFunction& member : record.member_functions) {
		if (predicate(nullptr, member)) {
			visitor(member);
		}
	}
}

inline bool canonicalMemberFunctionMatchesOperator(
	const CanonicalMemberFunction* function, const StructMemberFunction& member, OverloadableOperator operator_kind) {
	const OverloadableOperator candidate_kind = function ? static_cast<OverloadableOperator>(function->operator_kind) : member.operator_kind;
	return operator_kind == OverloadableOperator::Assign ? isAssignOperator(candidate_kind) : candidate_kind == operator_kind;
}

inline bool canonicalMemberFunctionIsConversionOperator(const CanonicalMemberFunction* function, const StructMemberFunction& member) {
	if (function != nullptr) {
		return hasCanonicalMemberFunctionFlag(function->flags, CanonicalMemberFunctionFlags::ConversionOperator);
	}
	return member.is_conversion_operator();
}

inline bool canonicalClassHasLocalOperatorName(CanonicalTypeTable& table, TypeId owner, OverloadableOperator operator_kind) {
	if (!table.hasMemberFunctionSchema(owner)) {
		return false;
	}
	if (operator_kind == OverloadableOperator::Assign) {
		return table.tryFindMemberFunctionByOperator(owner, static_cast<uint8_t>(OverloadableOperator::Assign)).has_value() ||
			table.tryFindMemberFunctionByOperator(owner, static_cast<uint8_t>(OverloadableOperator::CopyAssign)).has_value() ||
			table.tryFindMemberFunctionByOperator(owner, static_cast<uint8_t>(OverloadableOperator::MoveAssign)).has_value();
	}
	return table.tryFindMemberFunctionByOperator(owner, static_cast<uint8_t>(operator_kind)).has_value();
}

// Candidate TypeIds are used only within the caller's canonical type transaction.
struct CanonicalConversionOperatorCandidate {
	UserDefinedConversionOperatorSelection selection;
	TypeId return_type;
	size_t depth;
};

// A caller can rank these conversion functions against either a known target
// type or the operand types of built-in operator candidates.
inline std::vector<CanonicalConversionOperatorCandidate>
collectCanonicalConversionOperators(CanonicalTypeTable& table, TypeId source_type_id, ConversionFunctionContext conversion_context,
	ValueCategory source_value_category) {
	std::vector<CanonicalConversionOperatorCandidate> candidates;
	if (!source_type_id) {
		return candidates;
	}
	const TypeId source_type = canonicalTypeWithoutReference(table, source_type_id);
	const auto [source_class_type, source_cv_qualifier] = stripCanonicalTopCv(table, source_type);
	const CanonicalTypeKind source_kind = table.node(source_class_type).kind;
	if (source_kind != CanonicalTypeKind::Record && source_kind != CanonicalTypeKind::TemplateSpecialization) {
		return candidates;
	}
	if (!table.hasClassBaseSchema(source_class_type)) {
		return candidates;
	}
	std::unordered_map<uint32_t, const TypeInfo*> class_type_info_cache;
	auto find_class_type_info = [&table, &class_type_info_cache](TypeId class_type) {
		const auto cached = class_type_info_cache.find(class_type.value);
		if (cached != class_type_info_cache.end()) {
			return cached->second;
		}
		const TypeInfo* const type_info = tryFindCanonicalOverloadClassTypeInfo(table, class_type);
		class_type_info_cache.emplace(class_type.value, type_info);
		return type_info;
	};
	struct PendingType {
		TypeId type;
		size_t depth;
	};
	struct NearestDeclaration {
		TypeId conversion_target;
		size_t depth;
	};
	std::vector<PendingType> pending_types{{source_class_type, 0}};
	TypeIdSet visited_types;
	std::vector<const FunctionDeclarationNode*> visited_functions;
	std::vector<NearestDeclaration> nearest_declarations;
	const uint8_t source_cv_bits = static_cast<uint8_t>(source_cv_qualifier);
	for (size_t pending_index = 0; pending_index < pending_types.size(); ++pending_index) {
		const PendingType pending_type = pending_types[pending_index];
		if (!visited_types.insert(pending_type.type)) {
			continue;
		}
		if (!table.hasClassBaseSchema(pending_type.type)) {
			candidates.clear();
			return candidates;
		}
		const TypeInfo* const type_info = find_class_type_info(pending_type.type);
		if (type_info == nullptr) {
			continue;
		}
		const StructTypeInfo* const struct_info = type_info->getStructInfo();
		if (struct_info == nullptr) {
			continue;
		}
		const CanonicalMemberFunction* current_conversion_schema = nullptr;
		forEachCanonicalMemberFunction(table, pending_type.type, *struct_info,
			[&current_conversion_schema](const CanonicalMemberFunction* schema, const StructMemberFunction& member_function) {
				current_conversion_schema = schema;
				return canonicalMemberFunctionIsConversionOperator(schema, member_function);
			},
			[&](const StructMemberFunction& member_function) {
				const CanonicalMemberFunction* schema = current_conversion_schema;
				if (!member_function.function_decl.is<FunctionDeclarationNode>()) {
					return;
				}
				const FunctionDeclarationNode& function = member_function.function_decl.as<FunctionDeclarationNode>();
				if (conversion_context == ConversionFunctionContext::Implicit && (member_function.is_explicit || function.is_explicit())) {
					return;
				}
				const TypeSpecifierNode& return_type = function.decl_node().type_specifier_node();
				TypeId conversion_target{};
				if (schema != nullptr && hasCanonicalMemberFunctionFlag(schema->flags, CanonicalMemberFunctionFlags::ConversionTarget)) {
					conversion_target = schema->conversion_target;
				} else {
					if (!member_function.conversion_target_type.is_valid()) {
						return;
					}
					TypeSpecifierNode canonical_return_type = return_type;
					tryBindPublishedTypeEntity(canonical_return_type);
					const CanonicalTypeImport return_type_import = importCanonicalTypeWithClassFallback(table, canonical_return_type);
					if (return_type_import.status != CanonicalTypeImportStatus::Supported) {
						return;
					}
					conversion_target = return_type_import.type;
				}
				auto nearest_declaration = std::find_if(
					nearest_declarations.begin(),
					nearest_declarations.end(),
					[conversion_target](const NearestDeclaration& declaration) {
						return declaration.conversion_target == conversion_target;
					});
				if (nearest_declaration == nearest_declarations.end()) {
					nearest_declarations.push_back({conversion_target, pending_type.depth});
				} else {
					nearest_declaration->depth = std::min(nearest_declaration->depth, pending_type.depth);
				}
				if (std::find(visited_functions.begin(), visited_functions.end(), &function) != visited_functions.end()) {
					return;
				}
				visited_functions.push_back(&function);
				const uint8_t member_cv_bits = static_cast<uint8_t>(member_function.cv_qualifier);
				if ((source_cv_bits & ~member_cv_bits) != 0) {
					return;
				}
				if (!canonicalConversionOperatorAllowsValueCategory(member_function.ref_qualifier, source_value_category)) {
					return;
				}
				// The canonical schema supplies the substituted conversion target,
				// which is a durable declaration identity for this conversion
				// operator. A class without a canonical target keeps no identity
				// rather than falling back to a within-snapshot ordinal.
				UserDefinedConversionOperatorSelection candidate;
				candidate.function = &function;
				candidate.declaring_type = pending_type.type;
				if (schema != nullptr) {
					candidate.declaration_signature = makeCanonicalConversionOperatorDeclarationKey(table, *schema);
					if (!candidate.declaration_signature) {
						candidate.declaration_signature = schema->signature;
					}
				}
				if (!candidate.declaration_signature) {
					candidate.declaration_signature = makeCanonicalConversionOperatorDeclarationKey(table,
						conversion_target, member_function.cv_qualifier, member_function.ref_qualifier);
				}
				candidate.member_cv_qualifier = member_function.cv_qualifier;
				candidate.access = member_function.access;
				candidates.push_back({candidate, conversion_target, pending_type.depth});
			});
		const size_t base_count = table.classBaseCount(pending_type.type);
		for (size_t base_index = 0; base_index < base_count; ++base_index) {
			pending_types.push_back({
				table.classBaseAt(pending_type.type, base_index).type,
				pending_type.depth + 1});
		}
	}

	std::erase_if(candidates, [&nearest_declarations](const CanonicalConversionOperatorCandidate& candidate) {
		const auto nearest_declaration = std::find_if(
			nearest_declarations.begin(),
			nearest_declarations.end(),
			[&candidate](const NearestDeclaration& declaration) {
				return declaration.conversion_target == candidate.return_type;
			});
		return nearest_declaration == nearest_declarations.end() || candidate.depth != nearest_declaration->depth;
	});
	return candidates;
}

inline std::optional<UserDefinedConversionOperatorSelection>
trySelectCanonicalUserDefinedConversionOperator(TypeId source_type_id, const TypeSpecifierNode& target_type, bool allow_explicit,
	ValueCategory source_value_category) {
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction conversion_candidate_transaction(table);
	TypeSpecifierNode canonical_target_type = target_type;
	tryBindPublishedTypeEntity(canonical_target_type);
	const CanonicalTypeImport target_import = importCanonicalOverloadNominalType(table, canonical_target_type);
	const ConversionFunctionContext conversion_context = allow_explicit ? ConversionFunctionContext::Explicit : ConversionFunctionContext::Implicit;
	const auto candidates = collectCanonicalConversionOperators(table, source_type_id, conversion_context, source_value_category);
	// [over.match.ref]/1 selects the conversion functions that can bind the target
	// reference directly before [dcl.init.ref] falls back to materializing a
	// temporary. For an lvalue target the direct candidates are the conversion
	// functions returning lvalue references; for an rvalue target they are the
	// non-reference and rvalue-reference results. A direct candidate makes the
	// copy-initialization fallback inapplicable, so its second sequence is not
	// ranked against a value-producing conversion function.
	const CanonicalTypeKind target_kind = target_import.status == CanonicalTypeImportStatus::Supported
		? table.node(target_import.type).kind
		: CanonicalTypeKind::Builtin;
	const bool target_is_reference = target_kind == CanonicalTypeKind::LValueReference || target_kind == CanonicalTypeKind::RValueReference;
	const bool target_is_lvalue_reference = target_kind == CanonicalTypeKind::LValueReference;
	struct VisibleConversionCandidate {
		UserDefinedConversionOperatorSelection selection;
		ConversionRank trailing_rank;
		bool direct_reference_binding;
	};
	std::vector<VisibleConversionCandidate> ranked_candidates;
	for (const CanonicalConversionOperatorCandidate& candidate : candidates) {
		std::optional<ConversionPlan> trailing_plan;
		bool use_compatibility = true;
		if (target_import.status == CanonicalTypeImportStatus::Supported) {
			trailing_plan = tryBuildCanonicalConversionValueTailPlan(table, candidate.return_type, target_import.type, use_compatibility);
		}
		if (use_compatibility) {
			recordCanonicalConversionCompatibilityFallback();
			trailing_plan = tryBuildCanonicalConversionFunctionTailPlan(candidate.selection.function->decl_node().type_specifier_node(), target_type,
				source_value_category);
		}
		if (!trailing_plan.has_value() || !trailing_plan->is_valid || trailing_plan->rank == ConversionRank::UserDefined) {
			continue;
		}
		bool direct_reference_binding = true;
		if (target_is_reference) {
			const CanonicalTypeKind result_kind = table.node(candidate.return_type).kind;
			direct_reference_binding = target_is_lvalue_reference
				? result_kind == CanonicalTypeKind::LValueReference
				: result_kind != CanonicalTypeKind::LValueReference;
			if (direct_reference_binding) {
				const std::optional<ConversionPlan> direct_plan = tryBuildCanonicalDirectReferenceBindingPlan(table, candidate.return_type, target_import.type);
				direct_reference_binding = !direct_plan.has_value() || direct_plan->is_valid;
			}
		}
		UserDefinedConversionOperatorSelection selection = candidate.selection;
		selection.trailing_standard_kind = trailing_plan->kind;
		selection.trailing_standard_rank = trailing_plan->rank;
		selection.trailing_base_target = trailing_plan->derived_base_pointer_target;
		ranked_candidates.push_back({selection, trailing_plan->rank, direct_reference_binding});
	}
	const bool has_direct_reference_candidate = target_is_reference && std::any_of(
		ranked_candidates.begin(),
		ranked_candidates.end(),
		[](const VisibleConversionCandidate& candidate) { return candidate.direct_reference_binding; });
	if (has_direct_reference_candidate) {
		std::erase_if(ranked_candidates, [](const VisibleConversionCandidate& candidate) { return !candidate.direct_reference_binding; });
	}
	std::optional<ConversionRank> best_trailing_rank;
	std::vector<UserDefinedConversionOperatorSelection> visible_candidates;
	for (const VisibleConversionCandidate& candidate : ranked_candidates) {
		if (!best_trailing_rank.has_value() || candidate.trailing_rank < *best_trailing_rank) {
			best_trailing_rank = candidate.trailing_rank;
			visible_candidates.clear();
		}
		if (candidate.trailing_rank == *best_trailing_rank) {
			visible_candidates.push_back(candidate.selection);
		}
	}
	if (visible_candidates.empty()) {
		return std::nullopt;
	}
	const UserDefinedConversionOperatorSelection* best_candidate = nullptr;
	size_t best_candidate_count = 0;
	for (const UserDefinedConversionOperatorSelection& candidate : visible_candidates) {
		const uint8_t candidate_cv_bits = static_cast<uint8_t>(candidate.member_cv_qualifier);
		const bool is_dominated = std::any_of(
			visible_candidates.begin(),
			visible_candidates.end(),
			[&candidate, candidate_cv_bits](
				const UserDefinedConversionOperatorSelection& other) {
				if (other.function == candidate.function) {
					return false;
				}
				const uint8_t other_cv_bits = static_cast<uint8_t>(other.member_cv_qualifier);
				return (other_cv_bits & ~candidate_cv_bits) == 0 && other_cv_bits != candidate_cv_bits;
			});
		if (!is_dominated) {
			best_candidate = &candidate;
			++best_candidate_count;
		}
	}
	if (best_candidate == nullptr) {
		return std::nullopt;
	}
	UserDefinedConversionOperatorSelection result = *best_candidate;
	result.ambiguous = best_candidate_count != 1;
	if (result.declaring_type) {
		conversion_candidate_transaction.commit();
	}
	return result;
}

inline bool lambdaClosureHasGenericCallOperator(const StructTypeInfo& struct_info) {
	for (const StructMemberFunction& member : struct_info.member_functions) {
		if (member.getName() != StringTable::getOrInternStringHandle("operator()") || !member.function_decl.is<FunctionDeclarationNode>()) {
			continue;
		}
		const FunctionDeclarationNode& function = member.function_decl.as<FunctionDeclarationNode>();
		for (const ASTNode& parameter : function.parameter_nodes()) {
			if (!parameter.is<DeclarationNode>()) {
				continue;
			}
			const TypeSpecifierNode& parameter_type = parameter.as<DeclarationNode>().type_specifier_node();
			const bool unresolved_template_parameter = parameter_type.type() == TypeCategory::UserDefined && !parameter_type.type_index().is_valid();
			if (isPlaceholderAutoType(parameter_type.type()) || unresolved_template_parameter || typeSpecStillUsesDependentPlaceholder(parameter_type)) {
				return true;
			}
		}
	}
	return false;
}

inline bool lambdaDeclarationIsGeneric(const LambdaExpressionNode& lambda) {
	if (lambda.has_template_params()) {
		return true;
	}
	for (const ASTNode& parameter : lambda.parameters()) {
		if (parameter.is<DeclarationNode>() &&
			isPlaceholderAutoType(parameter.as<DeclarationNode>().type_specifier_node().type())) {
			return true;
		}
	}
	return false;
}

inline std::optional<size_t> lambdaTemplateParameterIndex(const LambdaExpressionNode& lambda, const TypeSpecifierNode& type) {
	if (type.type() != TypeCategory::UserDefined || type.type_index().is_valid() || type.runtime_pointer_depth() != 0) {
		return std::nullopt;
	}
	const std::string_view spelling = type.token().value();
	const auto template_params = lambda.template_params();
	for (size_t index = 0; index < template_params.size(); ++index) {
		if (template_params[index] == spelling) {
			return index;
		}
	}
	return std::nullopt;
}

inline bool isBareLambdaPlaceholderParameter(const TypeSpecifierNode& type) {
	if (type.runtime_pointer_depth() != 0 || type.is_array()) {
		return false;
	}
	return isPlaceholderAutoType(type.type()) ||
		(type.type() == TypeCategory::UserDefined && !type.type_index().is_valid());
}

// Deduce the template parameter itself (not the substituted parameter type)
// from the target function-pointer parameter. The pattern's own cv-qualifiers
// are removed from the deduction and re-applied when the call operator
// parameter type is composed.
inline bool deduceLambdaParameterBaseFromTarget(
	const TypeSpecifierNode& declared, const TypeSpecifierNode& target, bool forwarding_placeholder,
	TypeSpecifierNode& deduced_base) {
	if (!isBareLambdaPlaceholderParameter(declared)) {
		return false;
	}
	const ReferenceQualifier declared_reference = declared.reference_qualifier();
	const ReferenceQualifier target_reference = target.reference_qualifier();
	deduced_base = target;
	deduced_base.set_reference_qualifier(ReferenceQualifier::None);
	const uint8_t target_cv = static_cast<uint8_t>(deduced_base.cv_qualifier());
	const uint8_t declared_cv = static_cast<uint8_t>(declared.cv_qualifier());
	deduced_base.set_cv_qualifier(static_cast<CVQualifier>(target_cv & static_cast<uint8_t>(~declared_cv)));
	if (declared_reference == ReferenceQualifier::None) {
		if (target_reference != ReferenceQualifier::None) {
			return false;
		}
		// [temp.deduct.call] ignores top-level cv on a by-value parameter.
		deduced_base.set_cv_qualifier(CVQualifier::None);
		return true;
	}
	if (declared_reference == ReferenceQualifier::LValueReference) {
		return target_reference == ReferenceQualifier::LValueReference;
	}
	if (target_reference == ReferenceQualifier::RValueReference) {
		return true;
	}
	if (forwarding_placeholder && target_reference == ReferenceQualifier::LValueReference) {
		deduced_base = target;
		return true;
	}
	return false;
}

inline TypeSpecifierNode composeLambdaParameterType(const TypeSpecifierNode& declared, const TypeSpecifierNode& deduced_base) {
	TypeSpecifierNode composed = deduced_base;
	const uint8_t cv_bits = static_cast<uint8_t>(declared.cv_qualifier()) | static_cast<uint8_t>(deduced_base.cv_qualifier());
	composed.set_cv_qualifier(static_cast<CVQualifier>(cv_bits));
	const ReferenceQualifier declared_reference = declared.reference_qualifier();
	if (declared_reference == ReferenceQualifier::LValueReference) {
		composed.set_reference_qualifier(ReferenceQualifier::LValueReference);
	} else if (declared_reference == ReferenceQualifier::RValueReference &&
		deduced_base.reference_qualifier() != ReferenceQualifier::LValueReference) {
		composed.set_reference_qualifier(ReferenceQualifier::RValueReference);
	}
	return composed;
}

inline TypeSpecifierNode materializeLambdaTargetParameter(const FunctionType& target_parameter) {
	TypeSpecifierNode parameter_type = typeSpecifierFromFunctionType(target_parameter);
	parameter_type.set_size_in_bits(getTypeSpecSizeBits(parameter_type));
	return parameter_type;
}

inline UserDefinedConversionOperatorSelection makeLambdaClosureConversionSelection(
	const StructTypeInfo& struct_info, const TypeSpecifierNode& target_type, const TypeInfo& source_type_info);

// [expr.prim.lambda.closure]/8: a generic captureless lambda's conversion
// function template is formed from its call operator's invented and explicit
// template parameters. Deduce those parameters from the target signature,
// substitute the call operator parameter types and its actual return type, and
// only then let the conversion participate in overload ranking.
inline std::optional<UserDefinedConversionOperatorSelection> trySelectGenericLambdaClosureConversionOperator(
	const StructTypeInfo& struct_info, const LambdaExpressionNode& lambda, const TypeSpecifierNode& target_type,
	const TypeInfo& source_type_info) {
	if (!isCapturelessLambdaDeclaration(lambda) || !target_type.has_function_signature()) {
		return std::nullopt;
	}
	const FunctionSignature& target_signature = target_type.function_signature();
	if (!target_signature.hasStructuredTypes()) {
		return std::nullopt;
	}
	// A potentially throwing call operator cannot convert to a pointer to a
	// noexcept function. The opposite direction (noexcept to plain) is the
	// allowed function-pointer qualification adjustment.
	if (target_signature.is_noexcept && !lambda.is_noexcept()) {
		return std::nullopt;
	}
	const auto target_parameters = target_signature.parameter_types();
	const auto lambda_parameters = lambda.parameters();
	if (target_parameters.size() != lambda_parameters.size()) {
		return std::nullopt;
	}

	std::vector<std::optional<TypeSpecifierNode>> explicit_arguments(lambda.template_params().size());
	std::vector<TypeSpecifierNode> parameter_types;
	parameter_types.reserve(lambda_parameters.size());
	for (size_t index = 0; index < lambda_parameters.size(); ++index) {
		if (!lambda_parameters[index].is<DeclarationNode>()) {
			return std::nullopt;
		}
		const TypeSpecifierNode& declared = lambda_parameters[index].as<DeclarationNode>().type_specifier_node();
		const TypeSpecifierNode target = materializeLambdaTargetParameter(target_parameters[index]);
		if (!isPlaceholderAutoType(declared.type()) && !typeSpecStillUsesDependentPlaceholder(declared) &&
			!(declared.type() == TypeCategory::UserDefined && !declared.type_index().is_valid())) {
			if (!declared.matches_signature(target)) {
				return std::nullopt;
			}
			parameter_types.push_back(declared);
			continue;
		}

		const bool invented_parameter = isPlaceholderAutoType(declared.type());
		const std::optional<size_t> explicit_index = invented_parameter ? std::nullopt : lambdaTemplateParameterIndex(lambda, declared);
		if (!invented_parameter && !explicit_index) {
			return std::nullopt;
		}
		if (!isBareLambdaPlaceholderParameter(declared)) {
			return std::nullopt;
		}
		const bool forwarding_placeholder = declared.reference_qualifier() == ReferenceQualifier::RValueReference &&
			declared.cv_qualifier() == CVQualifier::None;
		TypeSpecifierNode deduced_base;
		if (!deduceLambdaParameterBaseFromTarget(declared, target, forwarding_placeholder, deduced_base)) {
			return std::nullopt;
		}
		if (explicit_index.has_value()) {
			if (explicit_arguments[*explicit_index].has_value() &&
				!explicit_arguments[*explicit_index]->matches_signature(deduced_base)) {
				return std::nullopt;
			}
			explicit_arguments[*explicit_index] = deduced_base;
		}
		TypeSpecifierNode parameter_type = composeLambdaParameterType(declared, deduced_base);
		if (!parameter_type.matches_signature(target)) {
			return std::nullopt;
		}
		parameter_types.push_back(parameter_type);
	}
	for (const std::optional<TypeSpecifierNode>& argument : explicit_arguments) {
		if (!argument.has_value()) {
			return std::nullopt;
		}
	}
	if (lambda.has_requires_clause() &&
		!tryEvaluateLambdaConversionConstraints(lambda, explicit_arguments).value_or(false)) {
		return std::nullopt;
	}

	std::optional<TypeSpecifierNode> actual_return;
	if (lambda.return_type().has_value() && lambda.return_type()->is<TypeSpecifierNode>()) {
		TypeSpecifierNode declared_return = lambda.return_type()->as<TypeSpecifierNode>();
		if (!isPlaceholderAutoType(declared_return.type())) {
			if (typeSpecStillUsesDependentPlaceholder(declared_return) ||
				(declared_return.type() == TypeCategory::UserDefined && !declared_return.type_index().is_valid())) {
				const std::optional<size_t> explicit_index = lambdaTemplateParameterIndex(lambda, declared_return);
				if (!explicit_index.has_value() || !explicit_arguments[*explicit_index].has_value()) {
					return std::nullopt;
				}
				declared_return = composeLambdaParameterType(declared_return, *explicit_arguments[*explicit_index]);
			}
			actual_return = declared_return;
		}
	}
	if (!actual_return.has_value()) {
		actual_return = tryDeduceLambdaConversionReturnType(lambda, parameter_types, explicit_arguments);
	}
	if (!actual_return.has_value() || typeSpecStillUsesDependentPlaceholder(*actual_return) ||
		(actual_return->type() == TypeCategory::UserDefined && !actual_return->type_index().is_valid())) {
		return std::nullopt;
	}
	const TypeSpecifierNode target_return = materializeLambdaTargetParameter(target_signature.return_type());
	if (!actual_return->matches_signature(target_return)) {
		return std::nullopt;
	}
	return makeLambdaClosureConversionSelection(struct_info, target_type, source_type_info);
}

inline UserDefinedConversionOperatorSelection makeLambdaClosureConversionSelection(
	const StructTypeInfo& struct_info, const TypeSpecifierNode& target_type, const TypeInfo& source_type_info) {
	Token conversion_token(Token::Type::Identifier, StringBuilder()
		.append("operator ")
		.append(target_type.getReadableString())
		.commit(), target_type.token().line(), target_type.token().column(), target_type.token().file_index());
	ASTNode target_type_node = ASTNode::emplace_node<TypeSpecifierNode>(target_type);
	DeclarationNode& conversion_decl =
		ASTNode::emplace_node<DeclarationNode>(target_type_node, conversion_token).as<DeclarationNode>();
	ASTNode conversion_func_node = ASTNode::emplace_node<FunctionDeclarationNode>(conversion_decl, struct_info.getName());
	FunctionDeclarationNode& conversion_func = conversion_func_node.as<FunctionDeclarationNode>();
	CVQualifier call_operator_cv = CVQualifier::Const;
	for (const StructMemberFunction& member : struct_info.member_functions) {
		if (member.getName() == StringTable::getOrInternStringHandle("operator()")) {
			call_operator_cv = member.cv_qualifier;
			break;
		}
	}
	conversion_func.set_is_const_member_function((static_cast<uint8_t>(call_operator_cv) & static_cast<uint8_t>(CVQualifier::Const)) != 0);
	conversion_func.set_is_volatile_member_function((static_cast<uint8_t>(call_operator_cv) & static_cast<uint8_t>(CVQualifier::Volatile)) != 0);
	conversion_func.set_is_constexpr(true);
	UserDefinedConversionOperatorSelection selection;
	selection.function = &conversion_func;
	selection.compatibility_declaring_type_index = source_type_info.type_index_;
	selection.trailing_standard_kind = StandardConversionKind::None;
	selection.trailing_standard_rank = ConversionRank::ExactMatch;
	selection.member_cv_qualifier = call_operator_cv;
	selection.access = AccessSpecifier::Public;
	return selection;
}

// A synthesized lambda closure has no parsed declaration owner, so its
// canonical conversion operator cannot always be published. The closure still
// carries the generated conversion declaration; match that declaration
// structurally against a function-pointer target. Generic captureless lambdas
// synthesize a per-target conversion declaration on demand.
inline std::optional<UserDefinedConversionOperatorSelection>
trySelectLambdaClosureConversionOperator(const TypeSpecifierNode& source_type, const TypeSpecifierNode& target_type,
	bool allow_explicit, ValueCategory source_value_category) {
	if (!target_type.has_function_signature() || !source_type.type_index().is_valid()) {
		return std::nullopt;
	}
	const TypeInfo* source_type_info = tryGetTypeInfo(source_type.type_index());
	const StructTypeInfo* source_struct_info = source_type_info != nullptr ? source_type_info->getStructInfo() : nullptr;
	if (source_struct_info == nullptr || !isLambdaClosureStruct(*source_struct_info)) {
		return std::nullopt;
	}
	for (const StructMemberFunction& member : source_struct_info->member_functions) {
		if (!member.is_conversion_operator() || !member.function_decl.is<FunctionDeclarationNode>()) {
			continue;
		}
		if (!allow_explicit && member.is_explicit) {
			continue;
		}
		const uint8_t source_cv_bits = static_cast<uint8_t>(source_type.cv_qualifier());
		const uint8_t member_cv_bits = static_cast<uint8_t>(member.cv_qualifier);
		if ((source_cv_bits & ~member_cv_bits) != 0) {
			continue;
		}
		if (!canonicalConversionOperatorAllowsValueCategory(member.ref_qualifier, source_value_category)) {
			continue;
		}
		const FunctionDeclarationNode& function = member.function_decl.as<FunctionDeclarationNode>();
		const TypeSpecifierNode& return_type = function.decl_node().type_specifier_node();
		if (!return_type.has_function_signature() ||
			!FlashCpp::equalFunctionSignatureIdentity(return_type.function_signature(), target_type.function_signature())) {
			continue;
		}
		UserDefinedConversionOperatorSelection selection;
		selection.function = &function;
		selection.compatibility_declaring_type_index = source_type.type_index();
		selection.trailing_standard_kind = StandardConversionKind::None;
		selection.trailing_standard_rank = ConversionRank::ExactMatch;
		selection.member_cv_qualifier = member.cv_qualifier;
		selection.access = member.access;
		return selection;
	}
	const LambdaExpressionNode* lambda = source_struct_info->lambda_expression;
	if (lambda == nullptr) {
		if (!lambdaClosureHasGenericCallOperator(*source_struct_info)) {
			return std::nullopt;
		}
		return makeLambdaClosureConversionSelection(*source_struct_info, target_type, *source_type_info);
	}
	if (!lambdaDeclarationIsGeneric(*lambda)) {
		return std::nullopt;
	}
	return trySelectGenericLambdaClosureConversionOperator(*source_struct_info, *lambda, target_type, *source_type_info);
}

inline std::optional<UserDefinedConversionOperatorSelection>
trySelectUserDefinedConversionOperator(const TypeSpecifierNode& source_type, const TypeSpecifierNode& target_type, bool allow_explicit,
	ValueCategory source_value_category) {
	if (auto lambda_conversion = trySelectLambdaClosureConversionOperator(source_type, target_type, allow_explicit, source_value_category)) {
		return lambda_conversion;
	}
	FrontendContext& context = requireFrontendContext();
	CanonicalTypeTable& table = context.canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	TypeSpecifierNode canonical_source = source_type;
	tryBindPublishedTypeEntity(canonical_source);
	const CanonicalTypeImport imported_source = importCanonicalNominalComponent(table, canonical_source, CanonicalTypeImportContext::Exact);
	if (imported_source.status == CanonicalTypeImportStatus::Supported) {
		const TypeId source_type_without_reference = canonicalTypeWithoutReference(table, imported_source.type);
		const TypeId source_class_type = stripCanonicalTopCv(table, source_type_without_reference).first;
		const CanonicalTypeKind source_kind = table.node(source_class_type).kind;
		if (source_kind == CanonicalTypeKind::Record || source_kind == CanonicalTypeKind::TemplateSpecialization) {
			const auto selected_conversion = trySelectCanonicalUserDefinedConversionOperator(imported_source.type, target_type, allow_explicit,
				source_value_category);
			if (selected_conversion.has_value()) {
				transaction.commit();
			}
			// Canonical import covers this source; compatibility selection is no
			// longer used for user-defined conversion operators.
			return selected_conversion;
		}
	}
	return std::nullopt;
}

inline std::optional<UserDefinedConversionOperatorSelection>
trySelectUserDefinedConversionOperator(const TypeSpecifierNode& source_type, const TypeSpecifierNode& target_type, bool allow_explicit) {
	const ValueCategory source_value_category = source_type.is_lvalue_reference() ? ValueCategory::LValue : ValueCategory::PRValue;
	return trySelectUserDefinedConversionOperator(source_type, target_type, allow_explicit, source_value_category);
}

inline bool conversionOperatorResultBindsLvalueReference(const UserDefinedConversionOperatorSelection& selected, const TypeSpecifierNode& target) {
	if (selected.function == nullptr) {
		return false;
	}
	const TypeSpecifierNode& return_type = selected.function->decl_node().type_specifier_node();
	const uint8_t return_cv = static_cast<uint8_t>(return_type.cv_qualifier());
	const uint8_t target_cv = static_cast<uint8_t>(target.cv_qualifier());
	const bool trailing_preserves_reference =
		selected.trailing_standard_kind == StandardConversionKind::None ||
		selected.trailing_standard_kind == StandardConversionKind::QualificationAdjustment ||
		selected.trailing_standard_kind == StandardConversionKind::DerivedToBase;
	return !target.is_rvalue_reference() && return_type.is_lvalue_reference() && trailing_preserves_reference && (return_cv & ~target_cv) == 0;
}

// [dcl.init.ref]/5.4.3 and /5.4.4: a conversion function result that is itself a
// reference is used as the initializer of the indirect reference binding. When
// the result referent is reference-related to the target referent, dropping cv
// qualification or binding an lvalue to an rvalue reference is ill-formed, so
// the result must not be projected to a value to find an otherwise valid
// standard conversion.
inline bool conversionResultFailsDirectReferenceBinding(CanonicalTypeTable& table, const UserDefinedConversionOperatorSelection& selected,
	const TypeSpecifierNode& target) {
	if (selected.function == nullptr) {
		return false;
	}
	const TypeSpecifierNode& result_type = selected.function->decl_node().type_specifier_node();
	if (!result_type.is_reference() && !result_type.is_rvalue_reference()) {
		return false;
	}
	CanonicalTypeTransaction transaction(table);
	TypeSpecifierNode canonical_result = result_type;
	TypeSpecifierNode canonical_target = target;
	tryBindPublishedTypeEntity(canonical_result);
	tryBindPublishedTypeEntity(canonical_target);
	const CanonicalTypeImport result_import = importCanonicalType(table, canonical_result);
	const CanonicalTypeImport target_import = importCanonicalType(table, canonical_target);
	if (result_import.status != CanonicalTypeImportStatus::Supported || target_import.status != CanonicalTypeImportStatus::Supported) {
		return false;
	}
	const std::optional<ConversionPlan> direct = tryBuildCanonicalDirectReferenceBindingPlan(table, result_import.type, target_import.type);
	return direct.has_value() && !direct->is_valid;
}

// Plan conversion functions and converting constructors for unrelated class
// lvalues. The caller can still deduce conversion function templates against
// the reference target during semantic overload resolution.
inline std::optional<ConversionPlan> tryBuildCanonicalUnrelatedClassReferencePlan(CanonicalTypeTable& table, TypeId source_referent, TypeId target_record,
	const TypeSpecifierNode& from, const TypeSpecifierNode& to, bool target_referent_is_const) {
	UserDefinedConversionIdentity constructor;
	bool has_constructor = false;
	if (target_referent_is_const) {
		// An aggregate can lack a constructor schema when only implicit special
		// members exist. Those constructors cannot convert an unrelated lvalue.
		const bool aggregate = table.hasRecordProperties(target_record) &&
			hasCanonicalRecordFact(table.recordProperties(target_record).facts, CanonicalRecordFacts::Aggregate);
		if (!aggregate || table.hasRecordConstructors(target_record)) {
			const auto result = tryHasCanonicalImplicitConvertingConstructorForArgument(to, from, nullptr, &constructor);
			if (!result.has_value()) {
				return std::nullopt;
			}
			has_constructor = *result;
		}
	}
	const auto selected = trySelectCanonicalUserDefinedConversionOperator(source_referent, to, false, ValueCategory::LValue);
	if (selected.has_value()) {
		return selected->ambiguous || has_constructor ? ConversionPlan::no_match() : makeUserDefinedConversionFunctionPlan(*selected);
	}
	return has_constructor ? makeUserDefinedConstructorConversionPlan(constructor) : ConversionPlan::no_match();
}

// Use canonical TypeIds for reference binding. Value category remains expression
// metadata; same-shape binding preserves qualification ranking, while supported
// standard conversions may materialize a temporary for an eligible reference.
enum class CanonicalReferenceBindingContext : uint8_t { Argument, Initialization, ConversionFunctionTail };

inline std::optional<ConversionPlan> tryBuildCanonicalReferenceBindingPlan(const TypeSpecifierNode& from, const TypeSpecifierNode& to,
	CanonicalReferenceBindingContext context) {
	const bool to_has_lvalue_reference = to.is_lvalue_reference() || orderedDeclaratorIsLvalueReference(to);
	const bool to_has_rvalue_reference = to.is_rvalue_reference() || orderedDeclaratorIsRvalueReference(to);
	if (!to_has_lvalue_reference && !to_has_rvalue_reference) {
		return std::nullopt;
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	TypeSpecifierNode canonical_source = from;
	tryBindPublishedTypeEntity(canonical_source);
	const CanonicalTypeImport source_import = importCanonicalType(table, canonical_source);
	if (source_import.status == CanonicalTypeImportStatus::Invalid) {
		return ConversionPlan::no_match();
	}
	if (source_import.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	TypeSpecifierNode canonical_target = to;
	tryBindPublishedTypeEntity(canonical_target);
	const CanonicalTypeImport target_import = importCanonicalType(table, canonical_target);
	if (target_import.status == CanonicalTypeImportStatus::Invalid) {
		return ConversionPlan::no_match();
	}
	if (target_import.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	const TypeId source_unqualified = stripCanonicalTopCv(table, source_import.type).first;
	const TypeId target_unqualified = stripCanonicalTopCv(table, target_import.type).first;
	const CanonicalTypeNode source_node = table.node(source_unqualified);
	const CanonicalTypeNode target_node = table.node(target_unqualified);
	const bool target_is_lvalue_reference = target_node.kind == CanonicalTypeKind::LValueReference;
	const bool target_is_rvalue_reference = target_node.kind == CanonicalTypeKind::RValueReference;
	if (!target_is_lvalue_reference && !target_is_rvalue_reference) {
		return std::nullopt;
	}
	const bool source_is_lvalue = from.is_lvalue_reference() || orderedDeclaratorIsLvalueReference(from) ||
		source_node.kind == CanonicalTypeKind::LValueReference;
	const bool source_is_rvalue = from.is_rvalue_reference() || orderedDeclaratorIsRvalueReference(from) ||
		source_node.kind == CanonicalTypeKind::RValueReference;
	const bool source_has_reference = source_node.kind == CanonicalTypeKind::LValueReference || source_node.kind == CanonicalTypeKind::RValueReference;
	// Expression value category can live outside the canonical spine; the source object's CV must still survive reference binding.
	const TypeId source_referent = source_has_reference ? source_node.child : source_import.type;
	const TypeId target_referent = target_node.child;
	const auto [source_type, source_referent_cv] = stripCanonicalTopCv(table, source_referent);
	const auto [target_type, target_referent_cv] = stripCanonicalTopCv(table, target_referent);
	const CanonicalTypeKind source_referent_kind = table.node(source_type).kind;
	const CanonicalTypeKind target_referent_kind = table.node(target_type).kind;
	// [dcl.init.ref]/5 and [over.match.ref]/1: a class lvalue can bind to a
	// non-class reference only through a conversion function whose result binds
	// directly. Rank that canonical user-defined sequence here instead of
	// deferring to the syntax compatibility planner.
	if ((source_referent_kind == CanonicalTypeKind::Record || source_referent_kind == CanonicalTypeKind::TemplateSpecialization) &&
		target_referent_kind != CanonicalTypeKind::Record && target_referent_kind != CanonicalTypeKind::TemplateSpecialization) {
		const ValueCategory udc_source_category = source_is_lvalue ? ValueCategory::LValue : ValueCategory::PRValue;
		const auto selected = trySelectCanonicalUserDefinedConversionOperator(source_type, to, /*allow_explicit=*/false, udc_source_category);
		if (!selected.has_value()) {
			return std::nullopt;
		}
		if (selected->ambiguous) {
			return ConversionPlan::no_match();
		}
		return makeUserDefinedConversionFunctionPlan(*selected);
	}
	if (table.node(source_type).kind == CanonicalTypeKind::Function && table.node(target_type).kind == CanonicalTypeKind::Function) {
		return tryBuildCanonicalDirectReferenceBindingPlan(table, source_import.type, target_import.type);
	}
	const bool lvalue_reference_argument = context == CanonicalReferenceBindingContext::Argument && from.is_lvalue_reference() && to.is_lvalue_reference();
	const bool rvalue_reference_argument = context == CanonicalReferenceBindingContext::Argument &&
		(from.is_rvalue_reference() || orderedDeclaratorIsRvalueReference(from)) &&
		(to.is_rvalue_reference() || orderedDeclaratorIsRvalueReference(to));
	const bool rvalue_to_const_lvalue_argument = context == CanonicalReferenceBindingContext::Argument &&
		(from.is_rvalue_reference() || orderedDeclaratorIsRvalueReference(from)) && to.is_lvalue_reference();
	if (context == CanonicalReferenceBindingContext::Argument && source_referent_kind == CanonicalTypeKind::Record && source_type == target_type) {
		if (!lvalue_reference_argument && !rvalue_reference_argument && !rvalue_to_const_lvalue_argument) {
			return std::nullopt;
		}
		// [dcl.init.ref]/5: an lvalue does not bind to an rvalue reference; an
		// xvalue binds to either reference kind when cv permits it.
		if (from.is_lvalue_reference() && (to.is_rvalue_reference() || orderedDeclaratorIsRvalueReference(to))) {
			return ConversionPlan::no_match();
		}
		// [dcl.init.ref]/5.2: a non-const lvalue reference does not bind to an
		// xvalue or prvalue, even when the referent types are identical.
		if ((from.is_rvalue_reference() || orderedDeclaratorIsRvalueReference(from)) &&
			to.is_lvalue_reference() && !to.is_const()) {
			return ConversionPlan::no_match();
		}
		if ((static_cast<uint8_t>(source_referent_cv) & ~static_cast<uint8_t>(target_referent_cv)) != 0) {
			return ConversionPlan::no_match();
		}
		// Match the implicit object parameter rank used for member operators.
		return source_referent_cv == target_referent_cv ? ConversionPlan::exact_match() : ConversionPlan::qualification_adjustment();
	}
	auto arrayBoundsMatchForReferenceBinding = [](
		const CanonicalTypeNode& source_array,
		const CanonicalTypeNode& target_array,
		bool allow_unknown_outer_bound) {
		if (source_array.flags == target_array.flags &&
			source_array.array_extent == target_array.array_extent) {
			return true;
		}
		return allow_unknown_outer_bound &&
			hasCanonicalTypeNodeFlag(
				source_array.flags, CanonicalTypeNodeFlags::KnownArrayBound) &&
			target_array.flags == CanonicalTypeNodeFlags::None;
	};
	auto objectCvThroughArrays = [&table](TypeId type) {
		CVQualifier qualifiers = CVQualifier::None;
		for (;;) {
			const auto [unqualified, top_cv] = stripCanonicalTopCv(table, type);
			qualifiers |= top_cv;
			const CanonicalTypeNode node = table.node(unqualified);
			if (node.kind != CanonicalTypeKind::Array) {
				return qualifiers;
			}
			type = node.child;
		}
	};
	const CVQualifier target_object_cv = objectCvThroughArrays(target_referent);
	const bool target_referent_is_const =
		(static_cast<uint8_t>(target_object_cv) &
			static_cast<uint8_t>(CVQualifier::Const)) != 0;
	const bool can_bind_conversion_temporary =
		(target_is_lvalue_reference && target_referent_is_const) ||
		target_is_rvalue_reference;
	if (target_is_lvalue_reference && !source_is_lvalue &&
		!target_referent_is_const) {
		return ConversionPlan::no_match();
	}
	TypeId source_shape = source_type;
	TypeId target_shape = target_type;
	bool same_shape_ignoring_cv = true;
	bool allow_unknown_outer_array_bound = true;
	for (;;) {
		source_shape = stripCanonicalTopCv(table, source_shape).first;
		target_shape = stripCanonicalTopCv(table, target_shape).first;
		const CanonicalTypeNode source_shape_node = table.node(source_shape);
		const CanonicalTypeNode target_shape_node = table.node(target_shape);
		if (source_shape_node.kind != target_shape_node.kind) {
			same_shape_ignoring_cv = false;
			break;
		}
		if (source_shape_node.kind != CanonicalTypeKind::Pointer &&
			source_shape_node.kind != CanonicalTypeKind::Array) {
			same_shape_ignoring_cv = source_shape == target_shape;
			break;
		}
		const bool component_shape_matches =
			source_shape_node.kind == CanonicalTypeKind::Array
				? arrayBoundsMatchForReferenceBinding(
					source_shape_node,
					target_shape_node,
					allow_unknown_outer_array_bound)
				: source_shape_node.flags == target_shape_node.flags &&
					source_shape_node.array_extent == target_shape_node.array_extent;
		if (source_shape_node.builtin != target_shape_node.builtin ||
			!component_shape_matches) {
			same_shape_ignoring_cv = false;
			break;
		}
		allow_unknown_outer_array_bound = false;
		source_shape = source_shape_node.child;
		target_shape = target_shape_node.child;
	}
	if (!same_shape_ignoring_cv) {
		const CanonicalTypeNode unqualified_source_node = table.node(source_type);
		const CanonicalTypeNode unqualified_target_node = table.node(target_type);
		const bool pointer_pair =
			unqualified_source_node.kind == CanonicalTypeKind::Pointer &&
			unqualified_target_node.kind == CanonicalTypeKind::Pointer;
		const bool member_object_pointer_pair =
			unqualified_source_node.kind ==
				CanonicalTypeKind::MemberObjectPointer &&
			unqualified_target_node.kind ==
				CanonicalTypeKind::MemberObjectPointer;
		const bool member_function_pointer_pair =
			unqualified_source_node.kind ==
				CanonicalTypeKind::MemberFunctionPointer &&
			unqualified_target_node.kind ==
				CanonicalTypeKind::MemberFunctionPointer;
		if (pointer_pair || member_object_pointer_pair ||
			member_function_pointer_pair) {
			TypeSpecifierNode source_value = from;
			TypeSpecifierNode target_value = to;
			stripOrderedReference(source_value);
			stripOrderedReference(target_value);
			// The ordered reference was peeled above, so the source is a
			// by-value type here; the planner only uses the category to reject an
			// unstripped lvalue marker.
			const std::optional<ConversionPlan> pointer_conversion_plan = tryBuildCanonicalProjectableConversionPlan(source_value, target_value, ValueCategory::PRValue);
			if (pointer_conversion_plan.has_value()) {
				if (!can_bind_conversion_temporary &&
					pointer_conversion_plan->is_valid) {
					return ConversionPlan::no_match();
				}
				return pointer_conversion_plan;
			}
		}
		if (unqualified_source_node.kind == CanonicalTypeKind::Array &&
			unqualified_target_node.kind == CanonicalTypeKind::Pointer) {
			if (!can_bind_conversion_temporary) {
				return ConversionPlan::no_match();
			}
			const ConversionPlan array_decay_plan =
				buildCanonicalStructuralConversionPlan(
					table, source_type, target_type);
			if (!array_decay_plan.is_valid ||
				array_decay_plan.kind != StandardConversionKind::ArrayToPointer) {
				return ConversionPlan::no_match();
			}
			return array_decay_plan;
		}
		if (unqualified_source_node.kind == CanonicalTypeKind::Function &&
			unqualified_target_node.kind == CanonicalTypeKind::Pointer) {
			if (!can_bind_conversion_temporary) {
				return ConversionPlan::no_match();
			}
			const ConversionPlan function_decay_plan =
				buildCanonicalStructuralConversionPlan(
					table, source_type, target_type);
			if (!function_decay_plan.is_valid ||
				function_decay_plan.kind !=
					StandardConversionKind::FunctionToPointer) {
				return ConversionPlan::no_match();
			}
			return function_decay_plan;
		}
		if (unqualified_source_node.kind == CanonicalTypeKind::Builtin &&
			unqualified_source_node.builtin == CanonicalBuiltinKind::Nullptr &&
			(unqualified_target_node.kind == CanonicalTypeKind::Pointer ||
			 unqualified_target_node.kind == CanonicalTypeKind::MemberObjectPointer ||
			 unqualified_target_node.kind == CanonicalTypeKind::MemberFunctionPointer)) {
			if (!can_bind_conversion_temporary) {
				return ConversionPlan::no_match();
			}
			const ConversionPlan pointer_conversion_plan =
				buildCanonicalStructuralConversionPlan(
					table, source_type, target_type);
			if (!pointer_conversion_plan.is_valid ||
				pointer_conversion_plan.kind !=
					StandardConversionKind::PointerConversion) {
				return ConversionPlan::no_match();
			}
			return pointer_conversion_plan;
		}
		const bool source_is_nominal_class =
			unqualified_source_node.kind == CanonicalTypeKind::Record ||
			unqualified_source_node.kind == CanonicalTypeKind::TemplateSpecialization;
		const bool target_is_nominal_class =
			unqualified_target_node.kind == CanonicalTypeKind::Record ||
			unqualified_target_node.kind == CanonicalTypeKind::TemplateSpecialization;
		if (source_is_nominal_class && target_is_nominal_class) {
			if (!table.hasClassBaseSchema(source_type) || !table.hasClassBaseSchema(target_type)) {
				return std::nullopt;
			}
			const auto base_conversion = classifyCanonicalDerivedBaseConversion(table, source_type, target_type);
			if (!base_conversion.has_value()) {
				return std::nullopt;
			}
			if (*base_conversion == DerivedBaseConversionKind::NotRelated) {
				if (context == CanonicalReferenceBindingContext::ConversionFunctionTail) {
					return ConversionPlan::no_match();
				}
				if (!lvalue_reference_argument) {
					return std::nullopt;
				}
				const auto plan = tryBuildCanonicalUnrelatedClassReferencePlan(table, source_referent, target_type, from, to, target_referent_is_const);
				if (plan.has_value() && plan->is_valid) {
					transaction.commit();
				}
				return plan;
			}
			if (target_is_rvalue_reference && source_is_lvalue && !source_is_rvalue) {
				return ConversionPlan::no_match();
			}
			if ((static_cast<uint8_t>(source_referent_cv) & ~static_cast<uint8_t>(target_referent_cv)) != 0) {
				return ConversionPlan::no_match();
			}
			if (*base_conversion == DerivedBaseConversionKind::UniquePublicNonVirtual || *base_conversion == DerivedBaseConversionKind::PublicVirtual ||
				(context == CanonicalReferenceBindingContext::ConversionFunctionTail && *base_conversion == DerivedBaseConversionKind::Inaccessible)) {
				return ConversionPlan{ConversionRank::Conversion, StandardConversionKind::DerivedToBase, true};
			}
			if (*base_conversion == DerivedBaseConversionKind::Inaccessible || *base_conversion == DerivedBaseConversionKind::Ambiguous) {
				return ConversionPlan::no_match();
			}
			return std::nullopt;
		}
		if (unqualified_source_node.kind == CanonicalTypeKind::Array &&
			unqualified_target_node.kind == CanonicalTypeKind::Array) {
			return ConversionPlan::no_match();
		}
		if (unqualified_source_node.kind == CanonicalTypeKind::Enum &&
			unqualified_target_node.kind == CanonicalTypeKind::Builtin) {
			TypeSpecifierNode source_value = from;
			TypeSpecifierNode target_value = to;
			stripOrderedReference(source_value);
			stripOrderedReference(target_value);
			// The enum tail also projects a by-value source after peeling the
			// ordered reference above.
			const std::optional<ConversionPlan> conversion_plan = tryBuildCanonicalProjectableConversionPlan(source_value, target_value, ValueCategory::PRValue);
			if (!conversion_plan.has_value()) {
				return std::nullopt;
			}
			if (!conversion_plan->is_valid) {
				return *conversion_plan;
			}
			if (!can_bind_conversion_temporary) {
				return ConversionPlan::no_match();
			}
			return *conversion_plan;
		}
		const bool is_pointer_like_to_bool =
			unqualified_target_node.kind == CanonicalTypeKind::Builtin &&
			unqualified_target_node.builtin == CanonicalBuiltinKind::Bool &&
			(unqualified_source_node.kind == CanonicalTypeKind::Pointer ||
			 unqualified_source_node.kind ==
				CanonicalTypeKind::MemberObjectPointer ||
			 unqualified_source_node.kind ==
				CanonicalTypeKind::MemberFunctionPointer ||
			 unqualified_source_node.kind == CanonicalTypeKind::Array ||
			 unqualified_source_node.kind == CanonicalTypeKind::Function);
		if (is_pointer_like_to_bool) {
			if (!can_bind_conversion_temporary) {
				return ConversionPlan::no_match();
			}
			return buildCanonicalStructuralConversionPlan(
				table, source_type, target_type);
		}
		// An array cannot bind to a reference to a scalar builtin. Only
		// reference-to-array binding reaches this point with matching shapes.
		if (unqualified_source_node.kind == CanonicalTypeKind::Array &&
			unqualified_target_node.kind == CanonicalTypeKind::Builtin) {
			return ConversionPlan::no_match();
		}
		if (unqualified_source_node.kind != CanonicalTypeKind::Builtin ||
			unqualified_target_node.kind != CanonicalTypeKind::Builtin) {
			return std::nullopt;
		}
		if (!can_bind_conversion_temporary) {
			return ConversionPlan::no_match();
		}
		return buildCanonicalStructuralConversionPlan(
			table, source_type, target_type);
	}
	if (target_is_rvalue_reference && source_is_lvalue && !source_is_rvalue) {
		return ConversionPlan::no_match();
	}
	if ((static_cast<uint8_t>(source_referent_cv) &
			~static_cast<uint8_t>(target_referent_cv)) != 0) {
		return ConversionPlan::no_match();
	}
	if (table.node(source_type).kind == CanonicalTypeKind::Array) {
		// Adding top-level cv-qualification to the referenced array (or to its
		// ultimate element) through the binding itself is the identity
		// conversion ([over.ics.ref]/1); the mutable-vs-const preference is left
		// to [over.ics.rank]/3.2.6.  Only a structural qualification of an
		// element type, such as a pointer element gaining pointee cv, is a
		// qualification conversion.
		bool qualification_changed = false;
		bool allow_unknown_array_bound_at_element_level = true;
		TypeId source_element = source_type;
		TypeId target_element = target_type;
		for (;;) {
			const auto [source_element_unqualified, source_element_cv] =
				stripCanonicalTopCv(table, source_element);
			const auto [target_element_unqualified, target_element_cv] =
				stripCanonicalTopCv(table, target_element);
			if ((static_cast<uint8_t>(source_element_cv) &
				~static_cast<uint8_t>(target_element_cv)) != 0) {
				return ConversionPlan::no_match();
			}
			const CanonicalTypeNode source_shape_node =
				table.node(source_element_unqualified);
			const CanonicalTypeNode target_shape_node =
				table.node(target_element_unqualified);
			if (source_shape_node.kind != CanonicalTypeKind::Array ||
				target_shape_node.kind != CanonicalTypeKind::Array) {
				if (source_shape_node.kind != target_shape_node.kind) {
					return ConversionPlan::no_match();
				}
				if (source_element_unqualified != target_element_unqualified) {
					const ConversionPlan element_plan =
						buildCanonicalStructuralConversionPlan(
							table, source_element_unqualified,
							target_element_unqualified);
					if (!element_plan.is_valid ||
						(element_plan.kind != StandardConversionKind::None &&
							element_plan.kind !=
							StandardConversionKind::QualificationAdjustment)) {
						return ConversionPlan::no_match();
					}
					qualification_changed |= element_plan.kind ==
						StandardConversionKind::QualificationAdjustment;
				}
				if (qualification_changed && source_is_lvalue) {
					return ConversionPlan::qualification_adjustment();
				}
				return ConversionPlan::exact_match();
			}
			if (!arrayBoundsMatchForReferenceBinding(
					source_shape_node,
					target_shape_node,
					allow_unknown_array_bound_at_element_level)) {
				return ConversionPlan::no_match();
			}
			allow_unknown_array_bound_at_element_level = false;
			source_element = source_shape_node.child;
			target_element = target_shape_node.child;
		}
	}
	if (source_type != target_type && !can_bind_conversion_temporary) {
		return ConversionPlan::no_match();
	}
	const ConversionPlan referent_plan =
		buildCanonicalStructuralConversionPlan(table, source_type, target_type);
	if (!referent_plan.is_valid) {
		return ConversionPlan::no_match();
	}
	if (referent_plan.kind != StandardConversionKind::None &&
		referent_plan.kind != StandardConversionKind::QualificationAdjustment) {
		return std::nullopt;
	}
	if (source_referent_cv != target_referent_cv &&
		referent_plan.kind == StandardConversionKind::None) {
		// [over.ics.ref]/1: directly binding to a reference whose referenced
		// type differs only by added top-level cv-qualification is the identity
		// conversion.  The preference of T& over const T& is [over.ics.rank]/3.2.6
		// and is applied when comparing candidate conversion sequences.
		return ConversionPlan::exact_match();
	}
	return referent_plan;
}

inline std::optional<ConversionPlan> tryBuildCanonicalConversionValueTailPlan(CanonicalTypeTable& table, TypeId return_type,
	TypeId target_type, bool& use_compatibility) {
	use_compatibility = false;
	CanonicalTypeTransaction transaction(table);
	const TypeId source_type = table.resolveAliasTemplateSpecializations(return_type);
	const TypeId resolved_target = table.resolveAliasTemplateSpecializations(target_type);
	const TypeId source = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, source_type)).first;
	const CanonicalTypeKind target_outer_kind = table.node(resolved_target).kind;
	if (target_outer_kind == CanonicalTypeKind::LValueReference || target_outer_kind == CanonicalTypeKind::RValueReference) {
		if (const std::optional<ConversionPlan> reference_plan =
			tryBuildCanonicalReferenceArgumentConversionPlan(table, source_type, resolved_target);
			reference_plan.has_value()) {
			return reference_plan;
		}
		use_compatibility = true;
		recordCanonicalConversionCompatibilityFallback();
		return std::nullopt;
	}
	const TypeId target = stripCanonicalTopCv(table, resolved_target).first;
	if (source == target) {
		return ConversionPlan::exact_match();
	}
	const CanonicalTypeKind source_kind = table.node(source).kind;
	const CanonicalTypeKind target_kind = table.node(target).kind;
	const auto is_class = [&table](TypeId type) {
		const CanonicalTypeKind kind = table.node(type).kind;
		return kind == CanonicalTypeKind::Record || kind == CanonicalTypeKind::TemplateSpecialization;
	};
	if (source_kind == CanonicalTypeKind::Pointer && target_kind == CanonicalTypeKind::Pointer) {
		const auto [source_pointee, source_cv] = stripCanonicalTopCv(table, table.node(source).child);
		const auto [target_pointee, target_cv] = stripCanonicalTopCv(table, table.node(target).child);
		if (source_pointee != target_pointee && is_class(source_pointee) && is_class(target_pointee)) {
			if ((static_cast<uint8_t>(source_cv) & ~static_cast<uint8_t>(target_cv)) != 0) {
				return ConversionPlan::no_match();
			}
			const auto base_conversion = classifyCanonicalDerivedBaseConversion(table, source_pointee, target_pointee);
			if (!base_conversion.has_value()) {
				return std::nullopt;
			}
			if (base_conversion == DerivedBaseConversionKind::UniquePublicNonVirtual || base_conversion == DerivedBaseConversionKind::PublicVirtual ||
				base_conversion == DerivedBaseConversionKind::Inaccessible) {
				// [class.access.general] applies accessibility after overload selection.
				return ConversionPlan::derivedBasePointer(target_pointee);
			}
			return ConversionPlan::no_match();
		}
	}
	if (source_kind == CanonicalTypeKind::AliasTemplateSpecialization || target_kind == CanonicalTypeKind::AliasTemplateSpecialization) {
		return std::nullopt;
	}
	if (source_kind == CanonicalTypeKind::Array && target_kind == CanonicalTypeKind::Pointer) {
		return buildCanonicalStructuralConversionPlan(table, source, target);
	}
	const bool is_member_pointer_pair =
		(source_kind == CanonicalTypeKind::MemberObjectPointer || source_kind == CanonicalTypeKind::MemberFunctionPointer) &&
		source_kind == target_kind;
	if (is_member_pointer_pair) {
		if (table.hasDependentTypeComponents(source) || table.hasDependentTypeComponents(target)) {
			return std::nullopt;
		}
		return tryBuildCanonicalMemberPointerConversionPlan(table, source, target);
	}
	const bool is_function_pointer_pair = canonicalFunctionPointerTarget(table, source) && canonicalFunctionPointerTarget(table, target);
	if (is_function_pointer_pair) {
		if (table.hasDependentTypeComponents(source) || table.hasDependentTypeComponents(target)) {
			return std::nullopt;
		}
		return buildCanonicalStructuralConversionPlan(table, source, target);
	}
	if (is_class(source) && is_class(target)) {
		if (!table.hasClassBaseSchema(source) || !table.hasClassBaseSchema(target)) {
			return std::nullopt;
		}
		const auto base_conversion = classifyCanonicalDerivedBaseConversion(table, source, target);
		if (!base_conversion.has_value()) {
			return std::nullopt;
		}
		if (base_conversion == DerivedBaseConversionKind::UniquePublicNonVirtual || base_conversion == DerivedBaseConversionKind::PublicVirtual ||
			base_conversion == DerivedBaseConversionKind::Inaccessible) {
			// [class.access.general] applies accessibility after overload selection.
			return ConversionPlan::derivedBasePointer(target);
		}
		return ConversionPlan::no_match();
	}
	if (source_kind == CanonicalTypeKind::Builtin && target_kind == CanonicalTypeKind::Builtin) {
		return buildCanonicalStructuralConversionPlan(table, source, target);
	}
	// Pointer qualification adjustment, object pointer to cv void, pointer to bool,
	// and array decay tails are fully described by the structural planner, so the
	// syntax compatibility tail is only needed for pairs it rejects.
	if (const ConversionPlan structural = buildCanonicalStructuralConversionPlan(table, source, target); structural.is_valid) {
		return structural;
	}
	use_compatibility = true;
	recordCanonicalConversionCompatibilityFallback();
	return std::nullopt;
}

inline std::optional<ConversionPlan> tryBuildCanonicalConversionFunctionTailPlan(const TypeSpecifierNode& return_type, const TypeSpecifierNode& target_type,
	ValueCategory source_category) {
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	if (target_type.is_reference() || target_type.is_rvalue_reference() || orderedDeclaratorIsReference(target_type)) {
		return tryBuildCanonicalReferenceBindingPlan(return_type, target_type, CanonicalReferenceBindingContext::ConversionFunctionTail);
	}
	// Resolve aliases before a compatibility projection can erase callable facts.
	{
		CanonicalTypeTransaction transaction(table);
		TypeSpecifierNode canonical_return_type = return_type;
		TypeSpecifierNode canonical_target_type = target_type;
		tryBindPublishedTypeEntity(canonical_return_type);
		tryBindPublishedTypeEntity(canonical_target_type);
		const CanonicalTypeImport source_import = importCanonicalOverloadNominalType(table, canonical_return_type);
		const CanonicalTypeImport target_import = importCanonicalOverloadNominalType(table, canonical_target_type);
		if (source_import.status == CanonicalTypeImportStatus::Supported && target_import.status == CanonicalTypeImportStatus::Supported) {
			bool use_compatibility = false;
			const auto plan = tryBuildCanonicalConversionValueTailPlan(table, source_import.type, target_import.type, use_compatibility);
			if (!use_compatibility) {
				return plan;
			}
		}
	}
	// The caller's source category is a published expression fact; the declared
	// return type is only the syntax to project into a by-value source.
	TypeSpecifierNode value_source = return_type;
	if (value_source.is_lvalue_reference()) {
		value_source.set_reference_qualifier(ReferenceQualifier::None);
	}
	if (const std::optional<ConversionPlan> plan = tryBuildCanonicalProjectableConversionPlan(value_source, target_type, source_category); plan.has_value()) {
		return plan;
	}
	return tryBuildCanonicalOrderedConversionPlan(return_type, target_type);
}

// Bounded ordered-declarator conversion path: a null pointer constant to an
// ordered pointer, array-to-pointer decay, function-to-pointer decay, ordered
// reference binding, an ordered object pointer to `cv void*`, array-to-pointer
// or function-to-pointer followed by a boolean conversion, an ordered pointer
// object to `bool`, and same-shape qualification conversions. Derived-to-base
// and further callable-component conversions stay deferred and fail closed
// instead of reaching the flat projection guard.
inline ConversionPlan buildOrderedDeclaratorCompatibilityPlan(
	const TypeSpecifierNode& from, const TypeSpecifierNode& to) {
	if (from.category() == TypeCategory::Nullptr) {
		if (!to.declarator_components().empty() &&
			to.declarator_components().front().kind ==
				DeclaratorComponentKind::Pointer) {
			return {ConversionRank::Conversion,
				StandardConversionKind::PointerConversion, true};
		}
		return ConversionPlan::no_match();
	}
	// C++20 [dcl.init.ref]: bind through the outermost ordered reference, then
	// compare the referred-to ordered spines. Derived-to-base stays deferred.
	if (orderedDeclaratorIsReference(to)) {
		const bool to_is_rvalue = orderedDeclaratorIsRvalueReference(to);
		const bool from_is_lvalue = from.is_lvalue_reference() ||
			orderedDeclaratorIsLvalueReference(from);
		const bool from_is_rvalue = from.is_rvalue_reference() ||
			orderedDeclaratorIsRvalueReference(from);
		TypeSpecifierNode referent = to;
		stripOrderedReference(referent);
		TypeSpecifierNode from_value = from;
		stripOrderedReference(from_value);
		auto plan_referent_conversion = [&]() {
			if (from_value.has_ordered_declarator() &&
				referent.has_ordered_declarator() &&
				sameOrderedDeclaratorShapeIgnoringCv(from_value, referent) &&
				orderedDeclaratorBaseTypeMatches(from_value, referent)) {
				return orderedDeclaratorCvConversionPlan(from_value, referent);
			}
			return buildConversionPlan(from_value, referent);
		};
		if (!to_is_rvalue) {
			if (!to.is_const() && !from_is_lvalue) {
				return ConversionPlan::no_match();
			}
			const ConversionPlan plan = plan_referent_conversion();
			if (!plan.is_valid) {
				return ConversionPlan::no_match();
			}
			return plan;
		}
		if (from_is_lvalue && !from_is_rvalue) {
			return ConversionPlan::no_match();
		}
		const ConversionPlan plan = plan_referent_conversion();
		if (!plan.is_valid) {
			return ConversionPlan::no_match();
		}
		return plan;
	}
	if (to.is_reference()) {
		return ConversionPlan::no_match();
	}
	TypeSpecifierNode from_value = from;
	stripOrderedReference(from_value);
	if (orderedDeclaratorIsArrayObject(from_value) &&
		(orderedDeclaratorIsPointerObject(to) ||
			(to.category() == TypeCategory::Void && to.runtime_pointer_depth() == 1 &&
				!to.is_reference()))) {
		TypeSpecifierNode decayed_from = from_value;
		decayOrderedArrayToPointer(decayed_from);
		if (to.category() == TypeCategory::Void && to.runtime_pointer_depth() == 1 &&
			!to.is_function_pointer() && !to.is_reference()) {
			const std::optional<CVQualifier> pointee_cv =
				orderedPointerVoidPointeeCv(decayed_from);
			if (!pointee_cv.has_value() ||
				(static_cast<uint8_t>(*pointee_cv) &
					~static_cast<uint8_t>(to.cv_qualifier())) != 0) {
				return ConversionPlan::no_match();
			}
			return {ConversionRank::Conversion,
				StandardConversionKind::ArrayToPointer, true};
		}
		const ConversionPlan plan = buildConversionPlan(decayed_from, to);
		if (!plan.is_valid) {
			return ConversionPlan::no_match();
		}
		return {plan.rank, StandardConversionKind::ArrayToPointer, true};
	}
	// C++20 [conv.func]/1: a function object decays to a pointer to that function.
	// The function component stays; only an unqualified pointer is prepended.
	if (orderedDeclaratorIsFunctionObject(from_value) &&
		orderedDeclaratorIsPointerObject(to)) {
		TypeSpecifierNode decayed_from = from_value;
		decayOrderedFunctionToPointer(decayed_from);
		const ConversionPlan plan = buildConversionPlan(decayed_from, to);
		if (!plan.is_valid) {
			return ConversionPlan::no_match();
		}
		return {plan.rank, StandardConversionKind::FunctionToPointer, true};
	}
	// C++20 [conv.bool]: a non-projectable pointer object converts to bool, and
	// an array or function object reaches bool through decay first. The decoded
	// address is tested against zero by the boolean conversion.
	if (to.category() == TypeCategory::Bool && !to.is_reference() &&
		to.runtime_pointer_depth() == 0 && !to.has_ordered_declarator() &&
		to.array_dimensions().empty()) {
		TypeSpecifierNode converted_from = from_value;
		if (orderedDeclaratorIsFunctionObject(converted_from)) {
			decayOrderedFunctionToPointer(converted_from);
		}
		if (orderedDeclaratorIsArrayObject(converted_from)) {
			decayOrderedArrayToPointer(converted_from);
		}
		if (orderedDeclaratorIsPointerObject(converted_from) ||
			orderedDeclaratorIsMemberPointerObject(converted_from)) {
			return {ConversionRank::PointerToBoolean,
				StandardConversionKind::BooleanConversion, true};
		}
		return ConversionPlan::no_match();
	}
	if (!from_value.has_ordered_declarator()) {
		return ConversionPlan::no_match();
	}
	if (to.category() == TypeCategory::Void && to.runtime_pointer_depth() == 1 &&
		!to.is_function_pointer() && !to.is_reference()) {
		const std::optional<CVQualifier> pointee_cv =
			orderedPointerVoidPointeeCv(from_value);
		if (!pointee_cv.has_value()) {
			return ConversionPlan::no_match();
		}
		if ((static_cast<uint8_t>(*pointee_cv) &
				~static_cast<uint8_t>(to.cv_qualifier())) != 0) {
			return ConversionPlan::no_match();
		}
		return {ConversionRank::Conversion,
			StandardConversionKind::PointerConversion, true};
	}
	if (!to.has_ordered_declarator() ||
		!sameOrderedDeclaratorShapeIgnoringCv(from_value, to) ||
		!orderedDeclaratorBaseTypeMatches(from_value, to)) {
		return ConversionPlan::no_match();
	}
	return orderedDeclaratorCvConversionPlan(from_value, to);
}

inline ConversionPlan buildOrderedDeclaratorConversionPlan(
	const TypeSpecifierNode& from,
	const TypeSpecifierNode& to) {
	if (const std::optional<ConversionPlan> canonical_plan =
			tryBuildCanonicalOrderedConversionPlan(from, to);
		canonical_plan.has_value()) {
		return *canonical_plan;
	}
	recordCanonicalConversionCompatibilityFallback();
	return buildOrderedDeclaratorCompatibilityPlan(from, to);
}

// [conv.ptr]/3: use the declared class identities when pointer syntax loses its
// pointee identity during canonical import.
inline std::optional<ConversionPlan> tryBuildCanonicalDerivedBasePointerArgumentPlan(const TypeSpecifierNode& from, const TypeSpecifierNode& to) {
	const auto is_single_class_pointer = [](const TypeSpecifierNode& type) {
		return type.runtime_pointer_depth() == 1 && is_struct_type(type.type_index().category()) &&
			!type.is_array_object() && !type.has_pointee_array_declarator() && !type.has_member_class();
	};
	if (!is_single_class_pointer(from) || !is_single_class_pointer(to) || to.is_reference() || orderedDeclaratorIsReference(to) ||
		from.type_index() == to.type_index()) {
		return std::nullopt;
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	TypeSpecifierNode from_class = from;
	TypeSpecifierNode to_class = to;
	from_class.remove_pointer_level();
	to_class.remove_pointer_level();
	tryBindPublishedTypeEntity(from_class);
	tryBindPublishedTypeEntity(to_class);
	const CanonicalTypeImport from_import = importCanonicalNominalComponent(table, from_class, CanonicalTypeImportContext::Exact);
	const CanonicalTypeImport to_import = importCanonicalNominalComponent(table, to_class, CanonicalTypeImportContext::Exact);
	if (from_import.status != CanonicalTypeImportStatus::Supported || to_import.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}

	// [conv.lval]: the source reference marker is not part of the by-value argument type.
	const TypeId derived = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, from_import.type)).first;
	const TypeId base = stripCanonicalTopCv(table, to_import.type).first;
	if (derived == base || !isCanonicalClassTypeKind(table.node(derived).kind) || !isCanonicalClassTypeKind(table.node(base).kind)) {
		return std::nullopt;
	}
	// [conv.qual]: the base relation does not permit dropping pointee qualifiers.
	const uint8_t source_cv = static_cast<uint8_t>(from.pointee_cv_for_pointer_conversion());
	const uint8_t target_cv = static_cast<uint8_t>(to.pointee_cv_for_pointer_conversion());
	if ((source_cv & ~target_cv) != 0) {
		return ConversionPlan::no_match();
	}
	if (const TypeInfo* from_info = tryFindCanonicalOverloadClassTypeInfo(table, derived)) {
		(void)tryPublishCanonicalClassBaseSchema(table, derived, *from_info);
	}
	if (const TypeInfo* to_info = tryFindCanonicalOverloadClassTypeInfo(table, base)) {
		(void)tryPublishCanonicalClassBaseSchema(table, base, *to_info);
	}
	const auto base_conversion = classifyCanonicalDerivedBaseConversion(table, derived, base);
	if (!base_conversion.has_value()) {
		return std::nullopt;
	}
	transaction.commit();
	if (base_conversion == DerivedBaseConversionKind::UniquePublicNonVirtual || base_conversion == DerivedBaseConversionKind::PublicVirtual) {
		return ConversionPlan::derivedBasePointer(base);
	}
	return ConversionPlan::no_match();
}

// Build a unified conversion plan for full TypeSpecifierNode-level conversions.
// Handles the full gamut of TypeSpecifierNode cases:
//   • pointer-to-pointer (depth matching, const qualification, void* conversions)
//   • lvalue / rvalue references (binding rules, ref-qualification compatibility)
//   • user-defined conversions (conversion operators and single-argument constructors)
//   • struct-type matching (by TypeIndex, not just Type::Struct equality)
//   • primitive types — delegates to buildConversionPlan(TypeCategory, TypeCategory)
// Returns ConversionPlan (rank + StandardConversionKind + validity) covering all cases.
//
// IMPORTANT: For correct lvalue-vs-rvalue-reference matching the caller must:
//   • Set is_lvalue_reference(true) on 'from' for lvalue expressions (named variables, etc.)
//   • Leave 'from' as non-reference for rvalue expressions (literals, temporaries, etc.)
inline ConversionPlan buildConversionPlan(const TypeSpecifierNode& from, const TypeSpecifierNode& to, const ASTNode* argument_node) {
	if (const std::optional<ConversionPlan> reference_plan =
			tryBuildCanonicalReferenceBindingPlan(from, to, CanonicalReferenceBindingContext::Argument);
		reference_plan.has_value()) {
		return *reference_plan;
	}
	if (from.category() == TypeCategory::Nullptr && !to.is_reference() &&
		(to.is_pointer() || to.is_function_pointer() ||
		 to.is_member_function_pointer() || to.is_member_object_pointer())) {
		return {ConversionRank::Conversion, StandardConversionKind::PointerConversion, true};
	}
	if ((from.has_ordered_declarator() &&
			!from.ordered_declarator_has_legacy_projection()) ||
		(to.has_ordered_declarator() &&
			!to.ordered_declarator_has_legacy_projection())) {
		return buildOrderedDeclaratorConversionPlan(from, to);
	}
	if (argument_node != nullptr) {
		FrontendContext* const context = FrontendContext::active();
		if (context != nullptr && context->semanticAnalysis() != nullptr) {
			const ValueCategory source_category = context->expressionValueCategory(*argument_node);
			TypeSpecifierNode value_source = from;
			if (source_category == ValueCategory::LValue) {
				value_source.set_reference_qualifier(ReferenceQualifier::None);
			}
			if (const std::optional<ConversionPlan> plan = tryBuildCanonicalProjectableConversionPlan(value_source, to, source_category);
				plan.has_value()) {
				return *plan;
			}
		}
	}
	// A node-less call plans a type, not a published expression: keep the
	// legacy marker as the only available category fact and peel it for the
	// by-value projection, exactly as the expression path above does.
	const ValueCategory marker_category = from.is_lvalue_reference() ? ValueCategory::LValue : from.is_rvalue_reference() ? ValueCategory::XValue
		: ValueCategory::PRValue;
	TypeSpecifierNode marker_value_source = from;
	if (marker_category == ValueCategory::LValue) {
		marker_value_source.set_reference_qualifier(ReferenceQualifier::None);
	}
	if (const std::optional<ConversionPlan> canonical_plan = tryBuildCanonicalProjectableConversionPlan(marker_value_source, to, marker_category);
		canonical_plan.has_value()) {
		return *canonical_plan;
	}
	auto isOrderedPointer = [](const TypeSpecifierNode& type) {
		return type.has_ordered_declarator() &&
			!type.declarator_components().empty() &&
			type.declarator_components().front().kind ==
				DeclaratorComponentKind::Pointer;
	};
	if (from.category() == TypeCategory::Nullptr && isOrderedPointer(to)) {
		return {
			ConversionRank::Conversion,
			StandardConversionKind::PointerConversion,
			true};
	}
	// [over.match.ref]/1 and [temp.deduct.conv]: conversion function templates
	// (for example `template<class U> operator U&()`) need target-directed
	// deduction that the canonical non-template selector cannot perform. Ask
	// sema for the best conversion before using the syntax compatibility
	// planner, while preserving the selected identity and trailing rank.
	if ((to.is_reference() || to.is_rvalue_reference() || orderedDeclaratorIsReference(to)) &&
		from.type_index() != to.type_index()) {
		if (SemanticAnalysis* conversion_sema = requireFrontendContext().semanticAnalysis()) {
			const ValueCategory conversion_source_category = from.is_lvalue_reference() ? ValueCategory::LValue : ValueCategory::PRValue;
			const auto sema_selection = conversion_sema->selectBestUserDefinedConversionForOverloadResolution(
				from, to, ConversionFunctionContext::Implicit, /*allow_explicit=*/false, conversion_source_category,
				FunctionTemplateInstantiation::SignatureOnly);
			const bool result_is_lvalue_reference = sema_selection.has_value() && sema_selection->function != nullptr &&
				sema_selection->function->decl_node().type_specifier_node().is_lvalue_reference();
			if (sema_selection.has_value() && !sema_selection->ambiguous && sema_selection->function != nullptr &&
				!(to.is_rvalue_reference() && result_is_lvalue_reference) &&
				!conversionResultFailsDirectReferenceBinding(requireFrontendContext().canonicalTypes(), *sema_selection, to)) {
				return makeUserDefinedConversionFunctionPlan(*sema_selection);
			}
		}
	}
	// [dcl.init.ref]/5.2: an lvalue never binds to an rvalue reference, even
	// when both sides name the same class. Decide this before entering the
	// syntax compatibility planner so the rejected shape is not counted as a
	// canonical conversion fallback.
	if (from.is_lvalue_reference() && to.is_rvalue_reference() && from.type_index().is_valid() &&
		from.type_index() == to.type_index()) {
		return ConversionPlan::no_match();
	}
	if (const auto pointer_plan = tryBuildCanonicalDerivedBasePointerArgumentPlan(from, to); pointer_plan.has_value()) {
		return *pointer_plan;
	}
	recordCanonicalConversionCompatibilityFallback();
	from.require_legacy_declarator_projection("overload/conversion resolution");
	to.require_legacy_declarator_projection("overload/conversion resolution");
	auto stripReferenceQualifier = [](TypeSpecifierNode spec) {
		spec.set_reference_qualifier(ReferenceQualifier::None);
		return spec;
	};
	auto effectiveCategory = [](const TypeSpecifierNode& spec) -> TypeCategory {
		TypeCategory category = spec.category();
		if (spec.type_index().is_valid()) {
			if (const TypeInfo* type_info = tryGetTypeInfo(spec.type_index())) {
				if (const TypeCategory concrete = type_info->typeEnum();
					concrete != TypeCategory::Invalid) {
					category = concrete;
				}
			}
		}
		return category;
	};
	auto isCompatibilityClassObject = [&effectiveCategory](const TypeSpecifierNode& spec) {
		return !spec.is_pointer() && !spec.is_function_pointer() && !spec.is_member_function_pointer() && !spec.is_member_object_pointer() &&
			!spec.is_array() && (effectiveCategory(spec) == TypeCategory::Struct || spec.type_index().isStruct() ||
				(spec.has_template_specialization() && !spec.is_alias_template_specialization()));
	};
	auto hasCompleteStructInfo = [](TypeIndex type_index) -> bool {
		if (!type_index.is_valid() || type_index.index() >= getTypeInfoCount()) {
			return false;
		}
		if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
			return type_info->getStructInfo() != nullptr;
		}
		return false;
	};

	// C++20 [conv.array]/1: array objects (including multidimensional ones)
	// decay to pointer-to-first-element. Remaining extents become the pointee
	// array type. Pointer-to-array declarators are not array objects.
	if (from.is_array() && !from.has_pointee_array_declarator() &&
		!to.is_array() && to.is_pointer()) {
		TypeSpecifierNode decayed_from = from;
		applyArrayToPointerConversion(decayed_from);
		ConversionPlan plan = buildConversionPlan(decayed_from, to, argument_node);
		if (!plan.is_valid) {
			return ConversionPlan::no_match();
		}
		// Preserve pointer-conversion ranking after the [conv.array] transformation.
		plan.kind = StandardConversionKind::ArrayToPointer;
		return plan;
	}

	if (from.category() == TypeCategory::Nullptr &&
		(to.is_pointer() || to.is_function_pointer() ||
		 to.is_member_function_pointer() || to.is_member_object_pointer())) {
		return {ConversionRank::Conversion, StandardConversionKind::PointerConversion, true};
	}

	// C++20 [conv.bool]: an array lvalue, object pointer, or function pointer
	// converts to bool. Checked before the function-pointer and struct
	// user-defined arms so a pointer with a struct or function pointee is not
	// rejected by their category-only guards. std::nullptr_t is not in the
	// [conv.bool] source list, so it deliberately does not convert here.
	if (to.category() == TypeCategory::Bool && !to.is_reference() &&
		!to.is_array() && to.runtime_pointer_depth() == 0 &&
		(from.is_array() || from.is_pointer() || from.is_function_pointer())) {
		return {ConversionRank::PointerToBoolean, StandardConversionKind::BooleanConversion, true};
	}

	const bool source_is_struct = isCompatibilityClassObject(from);
	const bool class_to_function_pointer_conversion = source_is_struct && to.is_function_pointer();
	if ((from.is_function_pointer() || to.is_function_pointer()) && !class_to_function_pointer_conversion) {
		if (!from.is_function_pointer() || !to.is_function_pointer() || !from.has_function_signature() || !to.has_function_signature()) {
			return ConversionPlan::no_match();
		}
		// Nested function pointers such as int (**)(int) keep their outer
		// wrappers in pointer_levels while remaining FunctionPointer category.
		if (from.pointer_depth() != to.pointer_depth()) {
			return ConversionPlan::no_match();
		}
		const size_t shared_pointer_depth = std::min(from.pointer_levels().size(), to.pointer_levels().size());
		for (size_t index = 0; index < shared_pointer_depth; ++index) {
			if (from.pointer_levels()[index].cv_qualifier != to.pointer_levels()[index].cv_qualifier) {
				return ConversionPlan::no_match();
			}
		}
		const FunctionSignature& from_signature = from.function_signature();
		const FunctionSignature& to_signature = to.function_signature();
		if (FlashCpp::equalFunctionSignatureIdentity(from_signature, to_signature)) {
			return ConversionPlan::exact_match();
		}
		if (isPlainNoexceptFunctionPointerConversion(from_signature, to_signature)) {
			return ConversionPlan::qualification_adjustment();
		}
		return ConversionPlan::no_match();
	}

	// Check pointer-to-pointer compatibility FIRST
	// This handles pointer types with lvalue/rvalue flags (which indicate value category, not actual reference types)
	// Pointers with lvalue flags can still be passed to functions expecting pointer parameters
	// IMPORTANT: We use AND (not OR) here. If only one is a pointer, we fall through to allow
	// other conversions like pointer-to-integer for builtins (e.g., __builtin_va_start).
	// Using OR would break va_args since it returns no_match when from is pointer but to is not.
	if (from.is_pointer() && to.is_pointer()) {
		// Pointer depth must match
		if (from.pointer_depth() != to.pointer_depth()) {
			return ConversionPlan::no_match();
		}
		if (from.has_function_signature() != to.has_function_signature()) {
			return ConversionPlan::no_match();
		}
		if (from.has_function_signature()) {
			const FunctionSignature& from_signature = from.function_signature();
			const FunctionSignature& to_signature = to.function_signature();
			if (FlashCpp::equalFunctionSignatureIdentity(from_signature, to_signature)) {
				return ConversionPlan::exact_match();
			}
			if (isPlainNoexceptFunctionPointerConversion(from_signature, to_signature)) {
				return ConversionPlan::qualification_adjustment();
			}
			return ConversionPlan::no_match();
		}

		// Resolve type aliases for both types before comparing
		// This handles cases where template parameters or typedefs resolve to the same underlying type
		// For example: CharT* (where CharT=wchar_t) should match wchar_t*
		const CanonicalTypeAlias from_canonical = canonicalize_type_alias(from.type_index());
		const CanonicalTypeAlias to_canonical = canonicalize_type_alias(to.type_index());
		TypeIndex from_resolved_index = from_canonical.resolvedTypeIndex();
		TypeIndex to_resolved_index = to_canonical.resolvedTypeIndex();
		const TypeCategory from_resolved_category = from_resolved_index.category();
		const TypeCategory to_resolved_category = to_resolved_index.category();

		// C++20 [conv.ptr]: T* and T(*)[N] are distinct pointer types. The
		// only standard exception is conversion of any object pointer to
		// cv void*, which is applied below.
		if (!pointerPointeeArrayTypesMatch(from, to) &&
			to_resolved_category != TypeCategory::Void) {
			return ConversionPlan::no_match();
		}

		const CVQualifier from_pointee_cv = from.pointee_cv_for_pointer_conversion();
		const CVQualifier to_pointee_cv = to.pointee_cv_for_pointer_conversion();
		const uint8_t from_pointee_cv_bits = static_cast<uint8_t>(from_pointee_cv);
		const uint8_t to_pointee_cv_bits = static_cast<uint8_t>(to_pointee_cv);
		const bool pointee_cv_matches = from_pointee_cv_bits == to_pointee_cv_bits;
		const bool pointee_qualification_is_added =
			(from_pointee_cv_bits & ~to_pointee_cv_bits) == 0;

		// Exact type match for pointers (after resolving aliases).
		// For struct types we must additionally compare type_index so that Foo*
		// and Bar* (both Type::Struct) are not treated as the same type.
		if (from_resolved_category == to_resolved_category && pointee_cv_matches) {
			// For struct pointer types, "same resolved Type" is not sufficient —
			// Foo* and Bar* both resolve to Type::Struct.  Compare type_index too.
			if (from_resolved_index.isStruct() &&
				from_resolved_index.is_valid() && to_resolved_index.is_valid() &&
				from_resolved_index != to_resolved_index) {
				// Derived* → Base* is a valid pointer conversion (C++20 [conv.ptr]/3).
				if (from.runtime_pointer_depth() == 1 && to.runtime_pointer_depth() == 1 &&
					hasUsablePublicDerivedBaseConversion(from_resolved_index, to_resolved_index)) {
					return {ConversionRank::Conversion, StandardConversionKind::DerivedToBase, true};
				}
				return ConversionPlan::no_match();
			}
			return ConversionPlan::exact_match();
		}

		// If base types match but const qualifiers differ.
		// For struct pointer types, different type_index means different types — no match.
		if (from_resolved_category == to_resolved_category) {
			if (from_resolved_index.isStruct() &&
				from_resolved_index.is_valid() && to_resolved_index.is_valid() &&
				from_resolved_index != to_resolved_index) {
				// Derived* → Base* is valid with const qualification adjustment too.
				if (from.runtime_pointer_depth() == 1 && to.runtime_pointer_depth() == 1 &&
					pointee_qualification_is_added &&
					hasUsablePublicDerivedBaseConversion(from_resolved_index, to_resolved_index)) {
					return {ConversionRank::Conversion, StandardConversionKind::DerivedToBase, true};
				}
				return ConversionPlan::no_match();
			}
			// T* → cv T* is a qualification conversion (C++20 [conv.qual]).
			// Per [over.best.ics.general] Table 12 this is an exact-match-category
			// conversion; we use QualificationAdjustment rank so that a pure-identity
			// match (f(T*)) is still preferred over the adjusted one (f(const T*) or
			// f(volatile T*))
			// via [over.ics.rank]/3.2.1 (proper-subsequence rule).
			if (pointee_qualification_is_added) {
				return {ConversionRank::QualificationAdjustment, StandardConversionKind::QualificationAdjustment, true};
			}
			// Removing const or volatile qualification is not allowed.
			return ConversionPlan::no_match();
		}

		// If one type is still UserDefined after resolution attempt, accept as conversion
		// This allows template parameter types to match concrete types during instantiation
		// Use resolved types here to ensure that resolved typedefs still go through
		// const-correctness checks (e.g., const MyInt* → void* where MyInt is typedef for int)
		if (from_resolved_index.category() == TypeCategory::UserDefined ||
			to_resolved_index.category() == TypeCategory::UserDefined) {
			// Still enforce cv-correctness: cv T* → T* is not allowed.
			if (!pointee_qualification_is_added) {
				return ConversionPlan::no_match();
			}
			return {ConversionRank::Conversion, StandardConversionKind::PointerConversion, true};
		}

		// Pointer conversions: any object pointer can implicitly convert to void*.
		// The conversion may add const/volatile qualification to the pointed-to
		// type, but it cannot remove either qualifier (C++20 [conv.ptr], [conv.qual]).
		if (to_resolved_category == TypeCategory::Void) {
			if (!pointee_qualification_is_added) {
				return ConversionPlan::no_match();
			}
			return {ConversionRank::Conversion, StandardConversionKind::PointerConversion, true};
		}

		return ConversionPlan::no_match();
	}

	// Check reference compatibility
	if (from.is_reference() || to.is_reference()) {
		// If 'to' is a reference, 'from' must be compatible
		if (to.is_reference()) {
			// Check if both are references
			if (from.is_reference()) {
				// Both are references - check reference kind
				bool from_is_rvalue = from.is_rvalue_reference();
				bool to_is_rvalue = to.is_rvalue_reference();

				FLASH_LOG(Parser, Debug, "can_convert_type: both are references. from_is_rvalue=", from_is_rvalue, ", to_is_rvalue=", to_is_rvalue, ", from.type()=", (int)from.type(), ", to.type()=", (int)to.type(), ", from.type_index()=", from.type_index(), ", to.type_index()=", to.type_index());

				// Exact match: both lvalue ref or both rvalue ref, same base type
				const CanonicalTypeAlias from_canonical = canonicalize_type_alias(from.type_index());
				const CanonicalTypeAlias to_canonical = canonicalize_type_alias(to.type_index());
				TypeIndex from_base_index = from_canonical.resolvedTypeIndex();
				TypeIndex to_base_index = to_canonical.resolvedTypeIndex();
				const TypeCategory from_base_category = from_base_index.category();
				const TypeCategory to_base_category = to_base_index.category();
				if (from_is_rvalue == to_is_rvalue && from_base_category == to_base_category) {
					// Two different struct types (e.g. Bar& vs Foo&) both resolve to
					// Type::Struct, so we must also compare type_index.
					if (from_base_index.isStruct() &&
						from_base_index.is_valid() && to_base_index.is_valid() &&
						from_base_index != to_base_index) {
						// Per C++20 [conv.ref]/4: derived lvalue ref binds to base lvalue ref
						// (standard derived-to-base reference conversion).
						if (!from_is_rvalue && !to_is_rvalue &&
							from.runtime_pointer_depth() == 0 && to.runtime_pointer_depth() == 0) {
							FrontendContext* const db_context = FrontendContext::active();
							if (db_context != nullptr) {
								CanonicalTypeTable& db_table = db_context->canonicalTypes();
								CanonicalTypeTransaction db_transaction(db_table);
								const CanonicalTypeImport db_from_import = importCanonicalType(db_table, from);
								const CanonicalTypeImport db_to_import = importCanonicalType(db_table, to);
								if (db_from_import.status == CanonicalTypeImportStatus::Supported &&
									db_to_import.status == CanonicalTypeImportStatus::Supported) {
									const TypeId db_from_class = stripCanonicalTopCv(db_table, canonicalTypeWithoutReference(db_table, db_from_import.type)).first;
									const TypeId db_to_class = stripCanonicalTopCv(db_table, canonicalTypeWithoutReference(db_table, db_to_import.type)).first;
									const CanonicalTypeKind db_from_kind = db_table.node(db_from_class).kind;
									const CanonicalTypeKind db_to_kind = db_table.node(db_to_class).kind;
									const bool both_classes = (db_from_kind == CanonicalTypeKind::Record || db_from_kind == CanonicalTypeKind::TemplateSpecialization) &&
										(db_to_kind == CanonicalTypeKind::Record || db_to_kind == CanonicalTypeKind::TemplateSpecialization);
									if (both_classes) {
										const auto db_conversion = classifyCanonicalDerivedBaseConversion(db_table, db_from_class, db_to_class);
										if (db_conversion == DerivedBaseConversionKind::UniquePublicNonVirtual ||
											db_conversion == DerivedBaseConversionKind::PublicVirtual) {
											db_transaction.commit();
											return {ConversionRank::Conversion, StandardConversionKind::DerivedToBase, true};
										}
										db_transaction.commit();
										// Canonical covers this class pair; do not fall back.
										return ConversionPlan::no_match();
									}
								}
							}
							if (hasUsablePublicDerivedBaseConversion(from_base_index, to_base_index)) {
								return {ConversionRank::Conversion, StandardConversionKind::DerivedToBase, true};
							}
						}
						const auto selected_conversion = trySelectUserDefinedConversionOperator(from, to, false);
						// A converting constructor of the referenced class produces a
						// prvalue temporary, which binds the target reference when that
						// reference accepts a temporary. Both routes are one user-defined
						// conversion sequence, so the plan cannot prefer either of them.
						const bool target_reference_binds_temporary = to_is_rvalue || to.is_const();
						const std::optional<ConversionPlan> constructor_plan = target_reference_binds_temporary
							? tryBuildImplicitConvertingConstructorConversionPlan(to, from, argument_node)
							: std::nullopt;
						if (selected_conversion.has_value()) {
							if (selected_conversion->ambiguous || constructor_plan.has_value()) {
								return ConversionPlan::no_match();
							}
							return makeUserDefinedConversionFunctionPlan(*selected_conversion);
						}
						if (constructor_plan.has_value()) {
							return *constructor_plan;
						}
						return ConversionPlan::no_match();
					}
					const uint8_t from_cv_bits = static_cast<uint8_t>(from.cv_qualifier());
					const uint8_t to_cv_bits = static_cast<uint8_t>(to.cv_qualifier());
					if ((from_cv_bits & ~to_cv_bits) != 0) {
						return ConversionPlan::no_match();
					}
					if (from_cv_bits != to_cv_bits) {
						return {ConversionRank::QualificationAdjustment,
							StandardConversionKind::QualificationAdjustment,
							true};
					}
					return ConversionPlan::exact_match();
				}

				// Reference binding may still be viable through temporary materialization.
				// C++20 [dcl.init.ref]: a const lvalue reference can bind to a temporary
				// materialized from an lvalue/xvalue after a standard conversion, and an
				// rvalue reference can bind to a temporary materialized from an xvalue when
				// a standard conversion is required.
				if (!to_is_rvalue && to.is_const()) {
					auto plan = buildConversionPlan(
						stripReferenceQualifier(from),
						stripReferenceQualifier(to),
						argument_node);
					if (plan.is_valid) {
						// C++20 [over.ics.rank]/3.2.3 prefers binding an rvalue to T&& over
						// binding it to const T& when the implied conversion sequences are
						// otherwise indistinguishable.  Keep the rank as ExactMatch here; the
						// tie-breaker is applied later in resolve_constructor_overload() and
						// resolve_overload() where the competing parameter types are visible.
						return plan;
					}
				}
				if (from_is_rvalue && to_is_rvalue) {
					auto plan = buildConversionPlan(
						stripReferenceQualifier(from),
						stripReferenceQualifier(to),
						argument_node);
					if (plan.is_valid) {
						return plan;
					}
				}

				// A named lvalue does not bind directly to an rvalue reference, but a
				// conversion operator or a converting constructor can produce a prvalue
				// that does. Direct binding of the original lvalue stays ill-formed.
				if (to_is_rvalue && !from_is_rvalue && from_base_index.isStruct() && from_base_index.is_valid()) {
					const auto selected_conversion = trySelectUserDefinedConversionOperator(from, to, false);
					const std::optional<ConversionPlan> constructor_plan = tryBuildImplicitConvertingConstructorConversionPlan(to, from, argument_node);
					if (selected_conversion.has_value()) {
						if (selected_conversion->ambiguous || constructor_plan.has_value()) {
							return ConversionPlan::no_match();
						}
						return makeUserDefinedConversionFunctionPlan(*selected_conversion);
					}
					if (constructor_plan.has_value()) {
						return *constructor_plan;
					}
				}
				// A conversion operator returning an lvalue reference can bind an
				// lvalue reference directly to the referenced object.
				if (!to_is_rvalue && from_base_index.isStruct() && from_base_index.is_valid()) {
					if (const auto selected_conversion = trySelectUserDefinedConversionOperator(from, stripReferenceQualifier(to), false);
						selected_conversion.has_value()) {
						if (selected_conversion->ambiguous) {
							return ConversionPlan::no_match();
						}
						if (conversionOperatorResultBindsLvalueReference(*selected_conversion, to)) {
							return makeUserDefinedConversionFunctionPlan(*selected_conversion);
						}
					}
				}
				return ConversionPlan::no_match();
			} else {
				// 'from' is not a reference, 'to' is a reference
				// Handle binding of non-references to reference parameters

				bool to_is_rvalue = to.is_rvalue_reference();
				bool to_is_const = to.is_const();

				// Check if base types are compatible (resolve aliases like char_type → wchar_t)
				const CanonicalTypeAlias from_canonical = canonicalize_type_alias(from.type_index());
				const CanonicalTypeAlias to_canonical = canonicalize_type_alias(to.type_index());
				TypeIndex from_base_index = from_canonical.resolvedTypeIndex();
				TypeIndex to_base_index = to_canonical.resolvedTypeIndex();
				const TypeCategory from_base_category = from_base_index.category();
				const TypeCategory to_base_category = to_base_index.category();
				bool types_match = (from_base_category == to_base_category);
				// For struct types, "same base type" requires the same type_index.
				if (types_match && from_base_index.isStruct() &&
					from_base_index.is_valid() && to_base_index.is_valid() &&
					from_base_index != to_base_index) {
					types_match = false;
				}
				if (!types_match) {
					// A conversion operator returning an lvalue reference can bind
					// an lvalue reference directly to the referenced object.
					if (from_base_index.isStruct() && from_base_index.is_valid()) {
						if (const auto selected_conversion = trySelectUserDefinedConversionOperator(from, stripReferenceQualifier(to), false);
							selected_conversion.has_value()) {
							if (selected_conversion->ambiguous) {
								return ConversionPlan::no_match();
							}
							if (!to_is_rvalue && conversionOperatorResultBindsLvalueReference(*selected_conversion, to)) {
								return makeUserDefinedConversionFunctionPlan(*selected_conversion);
							}
							// The selected result may be a reference that is reference-related
							// to the target referent. Do not strip its cv by projecting the
							// result to a value; that is the ill-formed CWG 1571 shape.
							if (conversionResultFailsDirectReferenceBinding(requireFrontendContext().canonicalTypes(), *selected_conversion, to)) {
								return ConversionPlan::no_match();
							}
						}
					}
					// Allow conversions for const lvalue refs and rvalue refs by
					// materializing a temporary of the referred-to type.
					auto plan = buildConversionPlan(
						stripReferenceQualifier(from),
						stripReferenceQualifier(to),
						argument_node);
					if ((!to_is_rvalue && to_is_const && plan.is_valid) ||
						(to_is_rvalue && plan.is_valid)) {
						// Const lvalue ref can bind to values that can be converted
						// and rvalue refs can bind to converted prvalues.
						return plan;
					}
					return ConversionPlan::no_match();
				}

				if (to_is_rvalue) {
					// Rvalue reference can bind to temporaries (prvalues)
					// Non-reference values are treated as rvalues when passed
					return ConversionPlan::exact_match();
				} else {
					// Lvalue reference
					if (to_is_const) {
						// Const lvalue ref can bind to both lvalues and rvalues
						return ConversionPlan::exact_match();
					} else {
						// Non-const lvalue ref can only bind to lvalues
						// In this context, 'from' is not marked as a reference, indicating
						// it represents the value category of a non-lvalue expression (rvalue)
						// Note: The caller must set is_lvalue_reference on 'from' for actual lvalue expressions
						return ConversionPlan::no_match();
					}
				}
			}
		} else {
			// 'from' is a reference, 'to' is not
			// References can be converted to their base type (automatic dereferencing)
			// When copying through a reference, const qualifiers don't matter
			// (e.g., const T& can be copied to T)

			// Resolve type aliases before comparing (e.g., char_type → wchar_t)
			const CanonicalTypeAlias from_canonical = canonicalize_type_alias(from.type_index());
			const CanonicalTypeAlias to_canonical = canonicalize_type_alias(to.type_index());
			TypeIndex from_resolved_index = from_canonical.resolvedTypeIndex();
			TypeIndex to_resolved_index = to_canonical.resolvedTypeIndex();
			const TypeCategory from_resolved_category = from_resolved_index.category();
			const TypeCategory to_resolved_category = to_resolved_index.category();

			if (from_resolved_category == to_resolved_category) {
				// For struct types, "same base type" requires the same type_index.
				// Two different struct types (e.g. Bar& → Foo) both resolve to
				// Type::Struct, so we must also compare type_index.
				if (from_resolved_index.isStruct() &&
					from_resolved_index.is_valid() && to_resolved_index.is_valid() &&
					from_resolved_index != to_resolved_index) {
					// Different struct types: a converting constructor (e.g. Target(const Source&))
					// may allow this conversion. Check gTypeInfo if available.
					if (const std::optional<ConversionPlan> constructor_plan = tryBuildConvertingConstructorConversionPlan(to, from); constructor_plan.has_value()) {
						return *constructor_plan;
					}
					// A conversion operator on the referenced source type reaches the
					// target through the same user-defined sequence as a by-value source.
					if (const auto selected_conversion = trySelectUserDefinedConversionOperator(from, to, false);
						selected_conversion.has_value()) {
						if (selected_conversion->ambiguous) {
							return ConversionPlan::no_match();
						}
						return makeUserDefinedConversionFunctionPlan(*selected_conversion);
					}
					// Struct info not yet finalized (parse-time): optimistically allow.
					if (to.type_index().index() >= getTypeInfoCount() ||
						!getTypeInfo(to.type_index()).getStructInfo()) {
						return {ConversionRank::UserDefined, StandardConversionKind::UserDefined, true};
					}
					return ConversionPlan::no_match();
				}
				return ConversionPlan::exact_match();
			}
			// If one type is still UserDefined after resolution attempt, accept as conversion
			// This handles unresolved template parameter type aliases
			if (from_resolved_index.category() == TypeCategory::UserDefined ||
				to_resolved_index.category() == TypeCategory::UserDefined) {
				return {ConversionRank::Conversion, StandardConversionKind::None, true};
			}
			// Try conversion of the referenced type to target type
			return buildConversionPlan(
				stripReferenceQualifier(from),
				stripReferenceQualifier(to),
				argument_node);
		}
	}

	// Check for user-defined conversion operators
	// For concrete struct/scalar conversions, require a real conversion path once
	// the relevant type metadata exists. Keep optimistic acceptance only for
	// genuinely incomplete parse-time types.
	std::optional<CanonicalTypeKind> canonical_to_kind;
	bool is_distinct_canonical_nominal_target = false;
	// Use canonical shape when the target imports; parser-time unresolved forms
	// still need the compatibility projection below.
	{
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		CanonicalTypeTransaction transaction(table);
		const CanonicalTypeImport imported_target = importCanonicalOverloadNominalType(table, to);
		if (imported_target.status == CanonicalTypeImportStatus::Supported) {
			const TypeId target_type = canonicalTypeWithoutReference(table, table.resolveAliasTemplateSpecializations(imported_target.type));
			canonical_to_kind = table.node(stripCanonicalTopCv(table, target_type).first).kind;
			if (source_is_struct && (*canonical_to_kind == CanonicalTypeKind::Record || *canonical_to_kind == CanonicalTypeKind::TemplateSpecialization)) {
				const CanonicalTypeImport imported_source = importCanonicalOverloadNominalType(table, from);
				if (imported_source.status == CanonicalTypeImportStatus::Supported) {
					const TypeId resolved_source_type = table.resolveAliasTemplateSpecializations(imported_source.type);
					const TypeId source_type = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, resolved_source_type)).first;
					const TypeId target_nominal_type = stripCanonicalTopCv(table, target_type).first;
					is_distinct_canonical_nominal_target = source_type != target_nominal_type;
				}
			}
		}
	}
	const bool target_is_nominal = canonical_to_kind == CanonicalTypeKind::Record || canonical_to_kind == CanonicalTypeKind::TemplateSpecialization;
	const bool target_is_struct = canonical_to_kind.has_value() ? target_is_nominal : isCompatibilityClassObject(to);
	const bool has_nominal_conversion_target = target_is_nominal && is_distinct_canonical_nominal_target;
	if (source_is_struct && (!target_is_struct || has_nominal_conversion_target)) {
		if (from.type_index().is_valid()) {
			const bool has_canonical_conversion_target = canonical_to_kind.has_value() ? (*canonical_to_kind == CanonicalTypeKind::Builtin ||
				*canonical_to_kind == CanonicalTypeKind::Enum || *canonical_to_kind == CanonicalTypeKind::Pointer ||
				*canonical_to_kind == CanonicalTypeKind::MemberObjectPointer || *canonical_to_kind == CanonicalTypeKind::MemberFunctionPointer ||
				*canonical_to_kind == CanonicalTypeKind::Record || *canonical_to_kind == CanonicalTypeKind::TemplateSpecialization)
				: (is_builtin_type(effectiveCategory(to)) || effectiveCategory(to) == TypeCategory::Enum || to.is_pointer() || to.is_function_pointer() ||
					to.is_member_object_pointer_type() || to.is_member_function_pointer());
			if (has_canonical_conversion_target) {
				if (const auto selected_conversion = trySelectUserDefinedConversionOperator(from, to, false); selected_conversion.has_value()) {
					if (selected_conversion->ambiguous) {
						return ConversionPlan::no_match();
					}
					return makeUserDefinedConversionFunctionPlan(*selected_conversion);
				}
			}
		}
		if (target_is_struct && to.type_index().is_valid()) {
			if (const std::optional<ConversionPlan> constructor_plan = tryBuildImplicitConvertingConstructorConversionPlan(to, from, argument_node);
				constructor_plan.has_value()) {
				return *constructor_plan;
			}
		}
		if (!hasCompleteStructInfo(from.type_index())) {
			return {ConversionRank::UserDefined, StandardConversionKind::UserDefined, true};
		}
		return ConversionPlan::no_match();
	}

	// Check for user-defined conversions in reverse: if 'to' is Struct and 'from' is not
	// This handles constructor conversions (not conversion operators, but similar concept).
	if (target_is_struct && !source_is_struct) {
		if (to.type_index().is_valid()) {
			if (const std::optional<ConversionPlan> constructor_plan = tryBuildImplicitConvertingConstructorConversionPlan(to, from, argument_node);
				constructor_plan.has_value()) {
				return *constructor_plan;
			}
		}
		if (!hasCompleteStructInfo(to.type_index())) {
			return {ConversionRank::UserDefined, StandardConversionKind::UserDefined, true};
		}
		return ConversionPlan::no_match();
	}

	// Handle UserDefined type aliases:
	// Type aliases like 'size_t' may be stored as Type::UserDefined with type_index=0
	// when they couldn't be fully resolved during parsing. Allow conversions between
	// UserDefined and integral types as they're likely type aliases for integral types.
	const CanonicalTypeAlias from_canonical = canonicalize_type_alias(from.type_index());
	const CanonicalTypeAlias to_canonical = canonicalize_type_alias(to.type_index());
	TypeIndex from_type_index = from_canonical.resolvedTypeIndex();
	TypeIndex to_type_index = to_canonical.resolvedTypeIndex();
	TypeCategory from_type_category = from_type_index.category();
	TypeCategory to_type_category = to_type_index.category();

	// Canonical aliases and parser placeholders can carry a stale category in the
	// TypeIndex while the TypeInfo table has the concrete category (notably enum
	// functional casts parsed through constructor-call syntax). Normalize category
	// from TypeInfo when available so overload resolution compares the real types.
	auto normalizeResolvedCategory = [](TypeIndex& type_index, TypeCategory& category) {
		if (!type_index.is_valid()) {
			return;
		}
		if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
			const TypeCategory concrete = type_info->typeEnum();
			if (concrete != TypeCategory::Invalid && concrete != category) {
				type_index = type_index.withCategory(concrete);
				category = concrete;
			}
		}
	};
	normalizeResolvedCategory(from_type_index, from_type_category);
	normalizeResolvedCategory(to_type_index, to_type_category);

	// If either type is still UserDefined with type_index=0, assume it's an unresolved type alias
	// Allow conversion if the other type is an integral type (common for size_t, ptrdiff_t, etc.)
	if (from_type_index.category() == TypeCategory::UserDefined && !from.type_index().is_valid()) {
		// 'from' is an unresolved type alias - allow if 'to' is integral
		if (isIntegralType(to_type_category)) {
			return {ConversionRank::Conversion, StandardConversionKind::None, true};
		}
	}
	if (to_type_index.category() == TypeCategory::UserDefined && !to.type_index().is_valid()) {
		// 'to' is an unresolved type alias - allow if 'from' is integral
		if (isIntegralType(from_type_category)) {
			return {ConversionRank::Conversion, StandardConversionKind::None, true};
		}
	}

	// Non-pointer, non-reference user-defined categories need resolved TypeIndex
	// checks before falling back to primitive-category conversion.  Structs and
	// enums both share a coarse TypeCategory across distinct concrete types, so
	// overload resolution must compare the resolved type indices to distinguish
	// exact matches from different types.
	if (from_type_index.isStruct() && to_type_index.isStruct() &&
		from_type_index.is_valid() && to_type_index.is_valid()) {
		if (from_type_index == to_type_index) {
			return ConversionPlan::exact_match();
		}
		// Different struct types: check for a converting constructor
		if (const std::optional<ConversionPlan> constructor_plan = tryBuildConvertingConstructorConversionPlan(to, from); constructor_plan.has_value()) {
			return *constructor_plan;
		}
		// Struct info not yet finalized (parse-time): optimistically allow.
		if (to.type_index().index() >= getTypeInfoCount() ||
			!getTypeInfo(to.type_index()).getStructInfo()) {
			return {ConversionRank::UserDefined, StandardConversionKind::UserDefined, true};
		}
		return ConversionPlan::no_match();
	}
	if (from_type_index.isEnum() && to_type_index.isEnum() &&
		from_type_index.is_valid() && to_type_index.is_valid()) {
		if (from_type_index == to_type_index) {
			return ConversionPlan::exact_match();
		}
		// C++20 [conv.prom]/4 and [conv.integral] allow enum-to-integral
		// conversions, not implicit conversions between distinct enum types.
		// Unlike structs, enums cannot provide converting constructors.
		return ConversionPlan::no_match();
	}
	if (from_type_index.isEnum() &&
		(isIntegralType(to_type_category) || isFloatingPointType(to_type_category))) {
		FrontendContext* const context = FrontendContext::active();
		if (context != nullptr) {
			CanonicalTypeTable& table = context->canonicalTypes();
			CanonicalTypeTransaction transaction(table);
			TypeSpecifierNode canonical_from = from;
			tryBindPublishedTypeEntity(canonical_from);
			const CanonicalTypeImport imported = importCanonicalType(table, canonical_from);
			if (imported.status == CanonicalTypeImportStatus::Supported) {
				const TypeId enum_type = stripCanonicalTopCv(table, imported.type).first;
				if (table.node(enum_type).kind == CanonicalTypeKind::Enum) {
					const EntityId enum_entity = table.enumEntity(enum_type);
					if (table.hasEnumLayout(enum_entity) &&
						!hasCanonicalEnumLayoutFlag(
							table.enumLayout(enum_entity).flags,
							CanonicalEnumLayoutFlags::Scoped)) {
						recordUnscopedEnumTypeIndexFallback();
					}
				}
			}
		}
	}
	return buildConversionPlan(from_type_category, to_type_category);
}

inline ConversionPlan buildConversionPlan(
	const TypeSpecifierNode& from,
	const TypeSpecifierNode& to) {
	return buildConversionPlan(from, to, nullptr);
}

// Check if one type can be implicitly converted to another (considering pointers and references).
// Delegates to buildConversionPlan(TypeSpecifierNode, TypeSpecifierNode) for the unified
// conversion logic, matching the pattern the primitive overload already uses.
inline TypeConversionResult can_convert_type(const TypeSpecifierNode& from, const TypeSpecifierNode& to) {
	return buildConversionPlan(from, to).toResult();
}

inline bool isIntegerLiteralZeroNullPointerConstant(const ASTNode& arg_node);
inline bool parameterSupportsNullPointerConstantOverloadConversion(const TypeSpecifierNode& parameter_type);
inline bool isNullptrTypeParameterForNullPointerConstantOverloadConversion(const TypeSpecifierNode& parameter_type);
inline bool isIntegerLiteralZeroNullptrTypeOverloadConversion(
	const ASTNode* argument_node,
	const TypeSpecifierNode& parameter_type);
inline TypeSpecifierNode normalizeArgumentTypeForNullPointerConstantConversion(
	const TypeSpecifierNode& argument_type,
	const TypeSpecifierNode& parameter_type,
	const ASTNode* argument_node = nullptr);
inline bool isNonZeroIntegerLiteralToPointerConversion(
	const ASTNode* argument_node,
	const TypeSpecifierNode& parameter_type);

// One place copies the semantic tail of a conversion plan into the argument
// info used by overload ranking, so every construction route carries the same
// identity, trailing rank and pointer target. A route that builds information
// by hand can silently drop a fact that the rank comparison depends on.
inline ArgumentConversionInfo makeArgumentConversionInfoFromPlan(const ConversionPlan& conversion, const TypeSpecifierNode& parameter_type) {
	ArgumentConversionInfo result{conversion.rank, &parameter_type, conversion.is_valid};
	result.trailing_standard_rank = conversion.trailing_standard_rank;
	result.user_defined_identity = conversion.user_defined_identity;
	result.derived_base_pointer_target = conversion.derived_base_pointer_target;
	return result;
}

inline ArgumentConversionInfo buildArgumentConversionInfo(
	const TypeSpecifierNode& argument_type,
	const TypeSpecifierNode& parameter_type,
	const ASTNode* argument_node = nullptr) {
	const TypeSpecifierNode effective_argument_type =
		normalizeArgumentTypeForNullPointerConstantConversion(
			argument_type,
			parameter_type,
			argument_node);
	// C++20 [conv.ptr]: a pointer parameter only accepts a null pointer
	// constant or another pointer-like value. An integer literal other than the
	// null pointer constant must not become viable merely because the flat
	// category fallback sees matching pointee/integer categories.
	if (isNonZeroIntegerLiteralToPointerConversion(argument_node, parameter_type)) {
		return {ConversionRank::NoMatch, &parameter_type, false};
	}
	if (isIntegerLiteralZeroNullptrTypeOverloadConversion(argument_node, parameter_type)) {
		const ConversionPlan conversion = buildConversionPlan(
			effective_argument_type,
			parameter_type,
			argument_node);
		return {conversion.is_valid ? ConversionRank::Conversion : ConversionRank::NoMatch,
				&parameter_type,
				conversion.is_valid};
	}

	const ConversionPlan conversion = buildConversionPlan(
		effective_argument_type,
		parameter_type,
		argument_node);
	return makeArgumentConversionInfoFromPlan(conversion, parameter_type);
}

inline bool callArgumentsHaveIncompatiblePointerToArrayPointee(
	const FunctionDeclarationNode& func_decl,
	std::span<const TypeSpecifierNode> argument_types) {
	const auto& parameters = func_decl.parameter_nodes();
	const size_t params_to_check = std::min(parameters.size(), argument_types.size());
	for (size_t i = 0; i < params_to_check; ++i) {
		if (!parameters[i].is<DeclarationNode>()) {
			continue;
		}
		const TypeSpecifierNode& param_type = parameters[i].as<DeclarationNode>().type_specifier_node();
		if (param_type.is_reference() || !param_type.is_pointer()) {
			continue;
		}
		TypeSpecifierNode argument_type = argument_types[i];
		applyArrayToPointerConversion(argument_type);
		if (!argument_type.is_pointer()) {
			continue;
		}
		const CanonicalTypeAlias to_canonical = canonicalize_type_alias(param_type.type_index());
		if (to_canonical.resolvedTypeIndex().category() == TypeCategory::Void) {
			continue;
		}
		if (!pointerPointeeArrayTypesMatch(argument_type, param_type)) {
			return true;
		}
	}
	return false;
}

// Result of overload resolution
struct OverloadResolutionResult {
	const ASTNode* selected_overload = nullptr;
	bool is_ambiguous = false;
	bool has_match = false;

	OverloadResolutionResult() = default;
	OverloadResolutionResult(const ASTNode* overload)
		: selected_overload(overload), is_ambiguous(false), has_match(true) {}

	static OverloadResolutionResult ambiguous() {
		OverloadResolutionResult result;
		result.is_ambiguous = true;
		return result;
	}

	static OverloadResolutionResult no_match() {
		return OverloadResolutionResult();
	}
};

struct ConstructorOverloadResolutionResult {
	const ConstructorDeclarationNode* selected_overload = nullptr;
	bool is_ambiguous = false;
	bool has_match = false;

	ConstructorOverloadResolutionResult() = default;
	explicit ConstructorOverloadResolutionResult(const ConstructorDeclarationNode* overload)
		: selected_overload(overload), is_ambiguous(false), has_match(overload != nullptr) {}

	static ConstructorOverloadResolutionResult ambiguous() {
		ConstructorOverloadResolutionResult result;
		result.is_ambiguous = true;
		return result;
	}

	static ConstructorOverloadResolutionResult no_match() {
		return ConstructorOverloadResolutionResult();
	}
};

inline bool is_lvalue_expression_for_overload_resolution(const ASTNode& arg_node) {
	if (!arg_node.is<ExpressionNode>()) {
		return false;
	}

	const ExpressionNode& arg_expr = arg_node.as<ExpressionNode>();
	return std::visit([](const auto& inner) -> bool {
		using T = std::decay_t<decltype(inner)>;
		if constexpr (std::is_same_v<T, IdentifierNode>) {
			return inner.binding() != IdentifierBinding::EnumConstant;
		} else if constexpr (std::is_same_v<T, ArraySubscriptNode>) {
			return true;
		} else if constexpr (std::is_same_v<T, MemberAccessNode>) {
			return true;
		} else if constexpr (std::is_same_v<T, UnaryOperatorNode>) {
			return inner.op() == "*" || inner.op() == "++" || inner.op() == "--";
		} else if constexpr (std::is_same_v<T, StringLiteralNode>) {
			return true;
		} else {
			return false;
		}
	},
					  arg_expr);
}

inline bool isIntegerLiteralZeroNullPointerConstant(const ASTNode& arg_node) {
	if (!arg_node.is<ExpressionNode>()) {
		return false;
	}

	const ExpressionNode& arg_expr = arg_node.as<ExpressionNode>();
	const auto* numeric_literal = std::get_if<NumericLiteralNode>(&arg_expr);
	if (numeric_literal == nullptr || !isIntegralType(numeric_literal->type())) {
		return false;
	}

	const NumericLiteralValue literal_value = numeric_literal->value();
	if (const auto* integer_value = std::get_if<unsigned long long>(&literal_value)) {
		return *integer_value == 0;
	}

	return false;
}

inline bool parameterSupportsNullPointerConstantOverloadConversion(const TypeSpecifierNode& parameter_type) {
	return parameter_type.is_pointer() ||
		   parameter_type.is_function_pointer() ||
		   parameter_type.is_member_function_pointer() ||
		   parameter_type.is_member_object_pointer() ||
		   isNullptrTypeParameterForNullPointerConstantOverloadConversion(parameter_type);
}

inline bool isNullptrTypeParameterForNullPointerConstantOverloadConversion(const TypeSpecifierNode& parameter_type) {
	return parameter_type.category() == TypeCategory::Nullptr ||
		   resolve_type_alias(parameter_type.type_index()) == TypeCategory::Nullptr;
}

inline bool isIntegerLiteralZeroNullptrTypeOverloadConversion(
	const ASTNode* argument_node,
	const TypeSpecifierNode& parameter_type) {
	return argument_node != nullptr &&
		   isIntegerLiteralZeroNullPointerConstant(*argument_node) &&
		   isNullptrTypeParameterForNullPointerConstantOverloadConversion(parameter_type);
}

inline TypeSpecifierNode normalizeArgumentTypeForNullPointerConstantConversion(
	const TypeSpecifierNode& argument_type,
	const TypeSpecifierNode& parameter_type,
	const ASTNode* argument_node) {
	TypeSpecifierNode effective_argument_type = argument_type;
	if (argument_node != nullptr &&
		parameterSupportsNullPointerConstantOverloadConversion(parameter_type) &&
		isIntegerLiteralZeroNullPointerConstant(*argument_node)) {
		effective_argument_type.set_type_index(nativeTypeIndex(TypeCategory::Nullptr));
		effective_argument_type.set_size_in_bits(get_type_size_bits(TypeCategory::Nullptr));
		effective_argument_type.set_reference_qualifier(ReferenceQualifier::None);
	}
	return effective_argument_type;
}

// True when an integer literal other than the literal null pointer constant
// initializes a pointer-like parameter. Such a conversion is only present in
// the flat category fallback because the pointee category coincides with the
// integer category; overload resolution must not treat it as viable.
inline bool isNonZeroIntegerLiteralToPointerConversion(
	const ASTNode* argument_node,
	const TypeSpecifierNode& parameter_type) {
	if (argument_node == nullptr ||
		!parameterSupportsNullPointerConstantOverloadConversion(parameter_type) ||
		!argument_node->is<ExpressionNode>()) {
		return false;
	}
	const auto* numeric_literal =
		std::get_if<NumericLiteralNode>(&argument_node->as<ExpressionNode>());
	if (numeric_literal == nullptr || !isIntegralType(numeric_literal->type())) {
		return false;
	}
	const NumericLiteralValue literal_value = numeric_literal->value();
	if (const auto* integer_value = std::get_if<unsigned long long>(&literal_value)) {
		return *integer_value != 0;
	}
	return false;
}

// Argument types are incomplete when the front end has not yet bound a
// concrete type index (for example a dependent pointer written before template
// substitution). Overload resolution cannot rank such arguments by type.
inline bool hasIncompleteConstructorArgumentTypes(
	std::span<const TypeSpecifierNode> argument_types) {
	for (const TypeSpecifierNode& argument_type : argument_types) {
		if (!argument_type.type_index().is_valid()) {
			return true;
		}
	}
	return false;
}

inline void adjust_argument_type_for_overload_resolution(const ASTNode& arg_node, TypeSpecifierNode& arg_type) {
	if (is_lvalue_expression_for_overload_resolution(arg_node)) {
		arg_type.set_reference_qualifier(ReferenceQualifier::LValueReference);
	}
}

inline size_t countMinRequiredArgs(const ConstructorDeclarationNode& ctor) {
	const auto& params = ctor.parameter_nodes();
	size_t min_required = params.size();
	size_t i = params.size();

	while (i > 0) {
		if (!params[i - 1].is<DeclarationNode>()) {
			break;
		}
		const auto& param_decl = params[i - 1].as<DeclarationNode>();
		if (!param_decl.has_default_value()) {
			break;
		}
		min_required--;
		--i;
	}

	return min_required;
}

// [temp.deduct.call]/2, [dcl.init.ref]/5.2 and [class.copy.ctor]: one canonical
// viability decision for deduced constructor-template parameters, shared by
// overload ranking and specialization materialization. A materialized
// specialization exposes the dependent parameter syntax through its source
// template, while an uninstantiated template is its own source.
inline bool isCanonicalCtorTemplateArgumentsViable(const ConstructorDeclarationNode& ctor, std::span<const TypeSpecifierNode> argument_types) {
	const ConstructorDeclarationNode* source_template = ctor.template_specialization_source();
	if (source_template == nullptr && ctor.has_template_parameters()) {
		source_template = &ctor;
	}
	if (source_template == nullptr) {
		return true;
	}
	const std::span<const ASTNode> source_parameters = source_template->parameter_nodes();
	for (size_t i = 0; i < argument_types.size() && i < source_parameters.size(); ++i) {
		if (!source_parameters[i].is<DeclarationNode>()) {
			continue;
		}
		const TypeSpecifierNode& source_param = source_parameters[i].as<DeclarationNode>().type_specifier_node();
		if (source_param.has_template_parameter_identity() &&
			tryCanonicalCtorTemplateArgumentViable(*source_template, source_param, argument_types[i]) == false) {
			return false;
		}
	}
	return true;
}

// Diagnostic classifier: did the canonical deduced-parameter authority
// actively reject a constructor-template candidate of matching arity? Used by
// sema to report NoMatchingConstructor where codegen would otherwise see an
// unresolved call, without disturbing unrelated overload-resolution deferrals.
inline bool hasCanonicalRejectedCtorTemplate(const StructTypeInfo& struct_info, std::span<const TypeSpecifierNode> argument_types) {
	for (const auto& member_func : struct_info.member_functions) {
		if (!member_func.is_constructor || !member_func.function_decl.is<ConstructorDeclarationNode>()) {
			continue;
		}
		const auto& ctor_decl = member_func.function_decl.as<ConstructorDeclarationNode>();
		if (ctor_decl.template_specialization_source() == nullptr && !ctor_decl.has_template_parameters()) {
			continue;
		}
		if (argument_types.size() < countMinRequiredArgs(ctor_decl) || argument_types.size() > ctor_decl.parameter_nodes().size()) {
			continue;
		}
		if (!isCanonicalCtorTemplateArgumentsViable(ctor_decl, argument_types)) {
			return true;
		}
	}
	return false;
}

inline bool matchesConstructorArgumentTypes(const ConstructorDeclarationNode& ctor, std::span<const TypeSpecifierNode> argument_types) {
	const auto& parameters = ctor.parameter_nodes();
	if (argument_types.size() < countMinRequiredArgs(ctor) || argument_types.size() > parameters.size()) {
		return false;
	}
	for (size_t i = 0; i < argument_types.size(); ++i) {
		if (!parameters[i].is<DeclarationNode>()) {
			return false;
		}
		const auto& parameter_type = parameters[i].as<DeclarationNode>().type_specifier_node();
		if (!can_convert_type(argument_types[i], parameter_type).is_valid) {
			return false;
		}
		// [dcl.init.ref]/5.2: a concrete constructor-template specialization with
		// a same-type reference parameter must still satisfy canonical direct
		// reference binding (e.g. `const volatile P&` cannot bind an rvalue).
		const std::optional<ConversionPlan> binding = tryBuildCanonicalSyntaxDirectReferenceBindingPlan(argument_types[i], parameter_type);
		if (binding.has_value() && !binding->is_valid) {
			return false;
		}
	}
	return isCanonicalCtorTemplateArgumentsViable(ctor, argument_types);
}

inline bool isSameTypeCopyOrMoveConstructorCandidate(
	const StructTypeInfo& struct_info,
	const ConstructorDeclarationNode& ctor_decl) {
	if (!struct_info.own_type_index_.has_value()) {
		return false;
	}

	const auto& parameters = ctor_decl.parameter_nodes();
	if (parameters.size() != 1 || !parameters[0].is<DeclarationNode>()) {
		return false;
	}

	const auto& param_type_node = parameters[0].as<DeclarationNode>().type_node();
	if (!param_type_node.is<TypeSpecifierNode>()) {
		return false;
	}

	const auto& param_type = param_type_node.as<TypeSpecifierNode>();
	// Implicit copy/move ctors always have exactly 1 param that is a reference
	// (lvalue for copy, rvalue for move) to the struct's own type.
	if (!(param_type.is_lvalue_reference() || param_type.is_rvalue_reference()) ||
		!is_struct_type(param_type.category())) {
		return false;
	}

	return param_type.type_index().is_valid() &&
		   param_type.type_index() == *struct_info.own_type_index_;
}

inline bool isImplicitCopyOrMoveConstructorCandidate(
	const StructTypeInfo& struct_info,
	const ConstructorDeclarationNode& ctor_decl) {
	return ctor_decl.is_implicit() &&
		isSameTypeCopyOrMoveConstructorCandidate(struct_info, ctor_decl);
}

inline int compareConstructorTemplatePreference(
	const ConstructorDeclarationNode& lhs,
	const ConstructorDeclarationNode& rhs) {
	const bool lhs_is_template = lhs.has_template_parameters();
	const bool rhs_is_template = rhs.has_template_parameters();
	if (lhs_is_template == rhs_is_template) {
		return 0;
	}
	return lhs_is_template ? 1 : -1;
}

template <typename ArgumentConversion>
inline bool tryBuildConstructorConversionInfos(
	const ConstructorDeclarationNode& ctor_decl,
	std::span<const TypeSpecifierNode> argument_types,
	std::span<const ASTNode* const> argument_nodes,
	ArgumentConversionInfoVector& conversion_infos,
	const ArgumentConversion& build_conversion) {
	if (!argument_nodes.empty() && argument_nodes.size() != argument_types.size()) {
		throw InternalError("Constructor argument expression/type count mismatch");
	}
	const auto& parameters = ctor_decl.parameter_nodes();
	size_t min_required = countMinRequiredArgs(ctor_decl);
	if (argument_types.size() < min_required || argument_types.size() > parameters.size()) {
		return false;
	}
	if (!isCanonicalCtorTemplateArgumentsViable(ctor_decl, argument_types)) {
		return false;
	}

	conversion_infos.clear();
	conversion_infos.reserve(argument_types.size());
	for (size_t i = 0; i < argument_types.size(); ++i) {
		if (!parameters[i].is<DeclarationNode>()) {
			return false;
		}

		const auto& param_type = parameters[i].as<DeclarationNode>().type_specifier_node();
		const ArgumentConversionInfo conversion = build_conversion(argument_types[i], param_type, argument_nodes.empty() ? nullptr : argument_nodes[i]);
		if (!conversion.is_valid) {
			return false;
		}
		conversion_infos.push_back(conversion);
	}
	return true;
}

template <typename CompareSourceTemplates, typename ArgumentConversion>
inline const ConstructorDeclarationNode* selectBestConstructorCandidate(
	std::span<const ConstructorDeclarationNode* const> candidates,
	std::span<const TypeSpecifierNode> argument_types,
	std::span<const ASTNode* const> argument_nodes,
	std::span<const ConstructorDeclarationNode* const> source_templates,
	CompareSourceTemplates&& compare_source_templates,
	const ArgumentConversion& build_conversion,
	bool& is_ambiguous) {
	if (!source_templates.empty() && source_templates.size() != candidates.size()) {
		throw InternalError("Constructor candidate/source-template metadata size mismatch");
	}

	auto compareTemplatePartialOrdering = [&](size_t lhs_index, size_t rhs_index) {
		if (source_templates.empty()) {
			return 0;
		}
		const ConstructorDeclarationNode* lhs_source = source_templates[lhs_index];
		const ConstructorDeclarationNode* rhs_source = source_templates[rhs_index];
		if (lhs_source == nullptr || rhs_source == nullptr || lhs_source == rhs_source) {
			return 0;
		}
		return compare_source_templates(*lhs_source, *rhs_source);
	};

	const ConstructorDeclarationNode* best_match = nullptr;
	size_t best_index = SIZE_MAX;
	ArgumentConversionInfoVector best_infos;
	int num_best_matches = 0;
	OverloadResolutionSizeIndexVector tied_candidate_indices;
	is_ambiguous = false;

	for (size_t candidate_index = 0; candidate_index < candidates.size(); ++candidate_index) {
		const ConstructorDeclarationNode* candidate = candidates[candidate_index];
		if (candidate == nullptr) {
			continue;
		}

		ArgumentConversionInfoVector conversion_infos;
		if (!tryBuildConstructorConversionInfos(*candidate, argument_types, argument_nodes, conversion_infos, build_conversion)) {
			continue;
		}

		if (!best_match) {
			best_match = candidate;
			best_index = candidate_index;
			best_infos = conversion_infos;
			num_best_matches = 1;
			tied_candidate_indices.clear();
			tied_candidate_indices.push_back(candidate_index);
			continue;
		}

		const ConversionInfoComparison this_vs_best =
			compareConversionInfoLists(argument_types, conversion_infos, best_infos);
		bool this_is_better = this_vs_best.lhs_is_better;
		bool this_is_worse = this_vs_best.lhs_is_worse;
		if (!this_is_better && !this_is_worse) {
			const int template_preference =
				compareConstructorTemplatePreference(*candidate, *best_match);
			if (template_preference < 0) {
				this_is_better = true;
			} else if (template_preference > 0) {
				this_is_worse = true;
			} else {
				const int partial_order = compareTemplatePartialOrdering(candidate_index, best_index);
				this_is_better = partial_order < 0;
				this_is_worse = partial_order > 0;
			}
		}

		if (this_is_better && !this_is_worse) {
			OverloadResolutionSizeIndexVector old_tied = std::move(tied_candidate_indices);
			best_match = candidate;
			best_index = candidate_index;
			best_infos = conversion_infos;
			num_best_matches = 1;
			tied_candidate_indices.clear();
			tied_candidate_indices.push_back(candidate_index);
			for (size_t previous_index : old_tied) {
				const ConstructorDeclarationNode* previous = candidates[previous_index];
				if (previous_index == candidate_index) {
					continue;
				}
				ArgumentConversionInfoVector previous_infos;
				if (!tryBuildConstructorConversionInfos(
						*previous,
						argument_types,
						argument_nodes,
						previous_infos, build_conversion)) {
					continue;
				}

				const ConversionInfoComparison previous_vs_best =
					compareConversionInfoLists(argument_types, previous_infos, best_infos);
				bool previous_better = previous_vs_best.lhs_is_better;
				bool previous_worse = previous_vs_best.lhs_is_worse;
				if (!previous_better && !previous_worse) {
					const int template_preference =
						compareConstructorTemplatePreference(*previous, *best_match);
					if (template_preference < 0) {
						previous_better = true;
					} else if (template_preference > 0) {
						previous_worse = true;
					} else {
						const int partial_order =
							compareTemplatePartialOrdering(previous_index, best_index);
						previous_better = partial_order < 0;
						previous_worse = partial_order > 0;
					}
				}
				if (!previous_better && previous_worse) {
					continue;
				}

				num_best_matches++;
				tied_candidate_indices.push_back(previous_index);
			}
		} else if (!this_is_better && this_is_worse) {
			continue;
		} else {
			num_best_matches++;
			tied_candidate_indices.push_back(candidate_index);
		}
	}

	if (num_best_matches > 1) {
		is_ambiguous = true;
		return nullptr;
	}
	return best_match;
}

template <typename CompareSourceTemplates>
inline const ConstructorDeclarationNode* selectBestConstructorCandidate(
	std::span<const ConstructorDeclarationNode* const> candidates,
	std::span<const TypeSpecifierNode> argument_types,
	std::span<const ConstructorDeclarationNode* const> source_templates,
	CompareSourceTemplates&& compare_source_templates,
	bool& is_ambiguous) {
	return selectBestConstructorCandidate(
		candidates,
		argument_types,
		std::span<const ASTNode* const>{},
		source_templates,
		std::forward<CompareSourceTemplates>(compare_source_templates),
		buildArgumentConversionInfo,
		is_ambiguous);
}

inline const ConstructorDeclarationNode* selectBestConstructorCandidate(
	std::span<const ConstructorDeclarationNode* const> candidates,
	std::span<const TypeSpecifierNode> argument_types,
	std::span<const ASTNode* const> argument_nodes,
	bool& is_ambiguous) {
	return selectBestConstructorCandidate(
		candidates,
		argument_types,
		argument_nodes,
		std::span<const ConstructorDeclarationNode* const>{},
		[](const ConstructorDeclarationNode&, const ConstructorDeclarationNode&) { return 0; },
		buildArgumentConversionInfo,
		is_ambiguous);
}

inline const ConstructorDeclarationNode* selectBestConstructorCandidate(
	std::span<const ConstructorDeclarationNode* const> candidates,
	std::span<const TypeSpecifierNode> argument_types,
	bool& is_ambiguous) {
	return selectBestConstructorCandidate(
		candidates,
		argument_types,
		std::span<const ASTNode* const>{},
		std::span<const ConstructorDeclarationNode* const>{},
		[](const ConstructorDeclarationNode&, const ConstructorDeclarationNode&) { return 0; },
		buildArgumentConversionInfo,
		is_ambiguous);
}

enum class ConstructorCandidates : uint8_t { IncludeImplicitCopyMove, ExcludeImplicitCopyMove };

template <typename ArgumentConversion>
inline ConstructorOverloadResolutionResult resolve_constructor_overload_using_conversion(
	const StructTypeInfo& struct_info,
	std::span<const TypeSpecifierNode> argument_types,
	ConstructorCandidates candidates,
	std::span<const ASTNode* const> argument_nodes,
	const ArgumentConversion& build_conversion) {
	if (!argument_nodes.empty() && argument_nodes.size() != argument_types.size()) {
		throw InternalError("Constructor argument expression/type count mismatch");
	}
	std::vector<const ConstructorDeclarationNode*> viable_candidates;
	viable_candidates.reserve(struct_info.member_functions.size());

	for (const auto& member_func : struct_info.member_functions) {
		if (!member_func.is_constructor || !member_func.function_decl.is<ConstructorDeclarationNode>()) {
			continue;
		}

		const auto& ctor_decl = member_func.function_decl.as<ConstructorDeclarationNode>();
		const bool is_implicit_copy_or_move =
			isImplicitCopyOrMoveConstructorCandidate(struct_info, ctor_decl);
		if (candidates == ConstructorCandidates::ExcludeImplicitCopyMove && is_implicit_copy_or_move) {
			continue;
		}

		const auto& parameters = ctor_decl.parameter_nodes();
		size_t min_required = countMinRequiredArgs(ctor_decl);
		if (argument_types.size() < min_required || argument_types.size() > parameters.size()) {
			continue;
		}

		if (is_implicit_copy_or_move && argument_types.size() == 1) {
			const TypeSpecifierNode& arg_type = argument_types[0];
			TypeCategory resolved_arg_type = resolve_type_alias(arg_type.type_index());
			const bool is_same_struct_type = is_struct_type(resolved_arg_type) &&
				struct_info.isOwnTypeIndex(arg_type.type_index()) &&
				arg_type.runtime_pointer_depth() == 0 && !arg_type.is_array();
			if (!is_same_struct_type) {
				continue;
			}
		}
		viable_candidates.push_back(&ctor_decl);
	}

	bool is_ambiguous = false;
	const ConstructorDeclarationNode* best_match =
		selectBestConstructorCandidate(
			viable_candidates,
			argument_types,
			argument_nodes,
			std::span<const ConstructorDeclarationNode* const>{},
			[](const ConstructorDeclarationNode&, const ConstructorDeclarationNode&) { return 0; },
			build_conversion,
			is_ambiguous);
	if (!best_match) {
		if (is_ambiguous) {
			return ConstructorOverloadResolutionResult::ambiguous();
		}
		return ConstructorOverloadResolutionResult::no_match();
	}
	return ConstructorOverloadResolutionResult(best_match);
}

inline ConstructorOverloadResolutionResult resolve_constructor_overload(
	const StructTypeInfo& struct_info, std::span<const TypeSpecifierNode> argument_types, bool skip_implicit,
	std::span<const ASTNode* const> argument_nodes) {
	const auto candidates = skip_implicit ? ConstructorCandidates::ExcludeImplicitCopyMove : ConstructorCandidates::IncludeImplicitCopyMove;
	return resolve_constructor_overload_using_conversion(struct_info, argument_types, candidates, argument_nodes, buildArgumentConversionInfo);
}

inline ConstructorOverloadResolutionResult resolve_constructor_overload(
	const StructTypeInfo& struct_info,
	std::span<const TypeSpecifierNode> argument_types,
	bool skip_implicit = false) {
	return resolve_constructor_overload(
		struct_info,
		argument_types,
		skip_implicit,
		std::span<const ASTNode* const>{});
}

template <typename ArgumentRange, typename ArgumentConversion>
inline ConstructorOverloadResolutionResult resolve_constructor_overload_using_conversion(
	const StructTypeInfo& struct_info,
	std::span<const TypeSpecifierNode> argument_types,
	ConstructorCandidates candidates,
	const ArgumentRange& argument_nodes,
	const ArgumentConversion& build_conversion) {
	std::vector<const ASTNode*> argument_node_pointers;
	argument_node_pointers.reserve(argument_nodes.size());
	for (const auto& argument_node : argument_nodes) {
		argument_node_pointers.push_back(&argument_node);
	}
	return resolve_constructor_overload_using_conversion(struct_info, argument_types, candidates,
		std::span<const ASTNode* const>(argument_node_pointers), build_conversion);
}

template <typename ArgumentRange>
inline ConstructorOverloadResolutionResult resolve_constructor_overload(
	const StructTypeInfo& struct_info, std::span<const TypeSpecifierNode> argument_types,
	bool skip_implicit, const ArgumentRange& argument_nodes) {
	const auto candidates = skip_implicit ? ConstructorCandidates::ExcludeImplicitCopyMove : ConstructorCandidates::IncludeImplicitCopyMove;
	return resolve_constructor_overload_using_conversion(struct_info, argument_types, candidates, argument_nodes, buildArgumentConversionInfo);
}

// Arity-only constructor overload resolution — used as fallback when argument type
// information is unavailable.  Selects the best constructor where
// min_required_args <= num_args <= params.size().
// When skip_implicit=true, implicit copy/move constructors are skipped.
// Tiebreaking: prefer value-param ctors over same-type-reference ctors (copy/move-like).
// Ambiguous only when multiple non-copy-like explicit ctors match.
inline ConstructorOverloadResolutionResult resolve_constructor_overload_arity(
	const StructTypeInfo& struct_info,
	size_t num_args,
	bool skip_implicit = false) {
	auto is_same_type_ref_ctor = [&](const ConstructorDeclarationNode& ctor) -> bool {
		const auto& params = ctor.parameter_nodes();
		if (params.empty() || !params[0].is<DeclarationNode>())
			return false;
		const auto& ptype_node = params[0].as<DeclarationNode>().type_node();
		if (!ptype_node.is<TypeSpecifierNode>())
			return false;
		const auto& ptype = ptype_node.as<TypeSpecifierNode>();
		if (!(ptype.is_reference() || ptype.is_rvalue_reference()))
			return false;
		if (ptype.category() != TypeCategory::Struct)
			return false;
		return struct_info.isOwnTypeIndex(ptype.type_index());
	};

	const ConstructorDeclarationNode* best_value_explicit = nullptr;
	int num_value_explicit_matches = 0;
	const ConstructorDeclarationNode* first_ref_explicit = nullptr;
	const ConstructorDeclarationNode* first_implicit = nullptr;

	for (const auto& member_func : struct_info.member_functions) {
		if (!member_func.is_constructor || !member_func.function_decl.is<ConstructorDeclarationNode>()) {
			continue;
		}
		const auto& ctor_decl = member_func.function_decl.as<ConstructorDeclarationNode>();
		const bool is_implicit_copy_or_move =
			isImplicitCopyOrMoveConstructorCandidate(struct_info, ctor_decl);
		if (skip_implicit && is_implicit_copy_or_move) {
			continue;
		}
		if (ctor_decl.has_template_parameters()) {
			// Constructor templates require deduction; arity-only fallback must not
			// treat them as competing non-template overloads (C++ [temp.deduct]).
			continue;
		}
		const auto& parameters = ctor_decl.parameter_nodes();
		size_t min_required = countMinRequiredArgs(ctor_decl);
		if (num_args < min_required || num_args > parameters.size()) {
			continue;
		}
		if (ctor_decl.is_implicit()) {
			if (!first_implicit)
				first_implicit = &ctor_decl;
		} else if (is_same_type_ref_ctor(ctor_decl)) {
			if (!first_ref_explicit)
				first_ref_explicit = &ctor_decl;
		} else {
			best_value_explicit = &ctor_decl;
			num_value_explicit_matches++;
		}
	}

	if (num_value_explicit_matches > 1) {
		return ConstructorOverloadResolutionResult::ambiguous();
	}
	if (best_value_explicit) {
		return ConstructorOverloadResolutionResult(best_value_explicit);
	}
	if (first_ref_explicit) {
		return ConstructorOverloadResolutionResult(first_ref_explicit);
	}
	if (first_implicit) {
		return ConstructorOverloadResolutionResult(first_implicit);
	}
	return ConstructorOverloadResolutionResult::no_match();
}

// countMinRequiredArgs is defined in SymbolTable.h (included above)

inline const ASTNode* getOverloadArgumentNodeOrNull(std::span<const ASTNode> argument_nodes, size_t index) {
	return index < argument_nodes.size() ? &argument_nodes[index] : nullptr;
}

template <typename ArgumentNodeContainer>
inline const ASTNode* getOverloadArgumentNodeOrNull(const ArgumentNodeContainer& argument_nodes, size_t index) {
	return index < argument_nodes.size() ? &argument_nodes[index] : nullptr;
}

// Perform overload resolution for a function call
// Returns the best matching overload, or nullptr if no match or ambiguous
template <typename ArgumentNodeContainer, typename ConversionBuilder>
inline OverloadResolutionResult resolve_overload_with_argument_nodes_using_conversion(
	std::span<const ASTNode> overloads,
	std::span<const TypeSpecifierNode> argument_types,
	const ArgumentNodeContainer& argument_nodes,
	ConversionBuilder&& build_argument_conversion) {
	if (overloads.empty()) {
		return OverloadResolutionResult::no_match();
	}

	// Track the best match found so far
	const ASTNode* best_match = nullptr;
	ArgumentConversionInfoVector best_infos;
	int num_best_matches = 0;
	OverloadResolutionAstNodePtrVector tied_candidates; // All candidates with best rank

	// Evaluate each overload
	for (const auto& overload : overloads) {
		// Extract the function declaration
		const FunctionDeclarationNode* func_decl = nullptr;
		if (overload.is<FunctionDeclarationNode>()) {
			func_decl = &overload.as<FunctionDeclarationNode>();
		} else {
			// Not a function declaration, skip it
			continue;
		}

		// Check parameter count
		const auto& parameters = func_decl->parameter_nodes();
		bool is_variadic = func_decl->is_variadic();

		// For variadic functions, we need at least as many arguments as named parameters
		// For non-variadic functions, argument count must be between min required and total params
		size_t min_required = countMinRequiredArgs(*func_decl);
		if (is_variadic) {
			if (argument_types.size() < min_required) {
				continue; // Too few arguments for variadic function
			}
		} else {
			if (argument_types.size() < min_required || argument_types.size() > parameters.size()) {
				continue; // Argument count mismatch (accounting for default arguments)
			}
		}

		// Check if all provided arguments can be converted to parameters
		// For variadic functions, only check the named parameters
		// The variadic arguments (...) accept any type
		ArgumentConversionInfoVector conversion_infos;
		bool all_convertible = true;

		size_t params_to_check = std::min(parameters.size(), argument_types.size());

		for (size_t i = 0; i < params_to_check; ++i) {
			const auto& param_type = parameters[i].as<DeclarationNode>().type_specifier_node();
			const auto& arg_type = argument_types[i];
			const ASTNode* arg_node = getOverloadArgumentNodeOrNull(argument_nodes, i);

			const ArgumentConversionInfo conversion =
				build_argument_conversion(arg_type, param_type, arg_node);
			if (!conversion.is_valid) {
				all_convertible = false;
				break;
			}
			conversion_infos.push_back(conversion);
		}

		// For variadic functions, arguments consumed by "..." use an ellipsis
		// conversion sequence [over.ics.ellipsis], which is always worse than
		// standard and user-defined conversion sequences [over.ics.rank].
		if (is_variadic) {
			for (size_t i = params_to_check; i < argument_types.size(); ++i) {
				if (argument_types[i].category() == TypeCategory::Invalid) {
					all_convertible = false;
					break;
				}
				conversion_infos.push_back(ArgumentConversionInfo::ellipsis_match_variadic());
			}
		}

		if (!all_convertible) {
			continue; // This overload doesn't match
		}

		// Compare with the best match so far
		if (best_match == nullptr) {
			// First valid match
			best_match = &overload;
			best_infos = conversion_infos;
			num_best_matches = 1;
			tied_candidates.clear();
			tied_candidates.push_back(&overload);
		} else {
			// Compare conversion ranks
			const ConversionInfoComparison this_vs_best =
				compareConversionInfoLists(argument_types, conversion_infos, best_infos);
			const bool this_is_better = this_vs_best.lhs_is_better;
			const bool this_is_worse = this_vs_best.lhs_is_worse;

			if (this_is_better && !this_is_worse) {
				// This overload is strictly better than the current best.
				// Re-evaluate all previously accumulated tied/incomparable
				// candidates against the new best ranks — any that are not
				// strictly worse must be kept so that ambiguity is detected.
				OverloadResolutionAstNodePtrVector old_tied = std::move(tied_candidates);
				best_match = &overload;
				best_infos = conversion_infos;
				num_best_matches = 1;
				tied_candidates.clear();
				tied_candidates.push_back(&overload);
				for (const auto* prev : old_tied) {
					if (prev == &overload)
						continue;
					// We need the conversion ranks for prev — recompute them.
					const FunctionDeclarationNode* prev_func = &prev->as<FunctionDeclarationNode>();
					const auto& prev_params = prev_func->parameter_nodes();
					size_t prev_params_to_check = std::min(prev_params.size(), argument_types.size());
					ArgumentConversionInfoVector prev_infos;
					bool prev_valid = true;
					for (size_t k = 0; k < prev_params_to_check; ++k) {
						const auto& pt = prev_params[k].as<DeclarationNode>().type_specifier_node();
						const ASTNode* arg_node = getOverloadArgumentNodeOrNull(argument_nodes, k);
						const ArgumentConversionInfo conv =
							build_argument_conversion(argument_types[k], pt, arg_node);
						if (!conv.is_valid) {
							prev_valid = false;
							break;
						}
						prev_infos.push_back(conv);
					}
					if (prev_func->is_variadic()) {
						for (size_t k = prev_params_to_check; k < argument_types.size(); ++k)
							prev_infos.push_back(ArgumentConversionInfo::ellipsis_match_variadic());
					}
					if (!prev_valid)
						continue;
					// Compare prev against the new best.
					const ConversionInfoComparison prev_vs_best =
						compareConversionInfoLists(argument_types, prev_infos, best_infos);
					const bool prev_better = prev_vs_best.lhs_is_better;
					const bool prev_worse = prev_vs_best.lhs_is_worse;
					if (!prev_better && prev_worse) {
						// Strictly worse than new best — discard.
					} else {
						// Tied or incomparable — keep for ambiguity detection.
						num_best_matches++;
						tied_candidates.push_back(prev);
					}
				}
			} else if (!this_is_better && this_is_worse) {
				// This overload is strictly worse — skip it
			} else {
				// This overload is equally good on every argument (exact tie) OR
				// better on some arguments and worse on others (incomparable).
				// In both cases neither this candidate nor the current best dominates
				// the other, so the call is potentially ambiguous.
				num_best_matches++;
				tied_candidates.push_back(&overload);
			}
		}
	}

	if (best_match == nullptr) {
		return OverloadResolutionResult::no_match();
	}

	if (num_best_matches > 1) {
		return OverloadResolutionResult::ambiguous();
	}

	return OverloadResolutionResult(best_match);
}

template <typename ArgumentNodeContainer>
inline OverloadResolutionResult resolve_overload_with_argument_nodes(
	std::span<const ASTNode> overloads,
	std::span<const TypeSpecifierNode> argument_types,
	const ArgumentNodeContainer& argument_nodes) {
	return resolve_overload_with_argument_nodes_using_conversion(
		overloads,
		argument_types,
		argument_nodes,
		[](const TypeSpecifierNode& argument_type,
		   const TypeSpecifierNode& parameter_type,
		   const ASTNode* argument_node) {
			return buildArgumentConversionInfo(
				argument_type,
				parameter_type,
				argument_node);
		});
}

// Receiver object const/volatile for member overload ranking. Pointer levels
// qualify the pointer itself; base cv qualifies the referred-to class object.
inline bool memberObjectTypeIsConst(const TypeSpecifierNode& type) {
	return type.is_const();
}

inline bool memberObjectTypeIsVolatile(const TypeSpecifierNode& type) {
	return type.is_volatile();
}

// Resolve non-static member candidates while ranking the implicit object
// conversion alongside the explicit arguments. C++20 [over.match.funcs] makes
// that conversion part of best-viable-function selection; filtering solely by
// explicit parameters loses const/volatile receiver preferences.
template <typename ArgumentNodeContainer, typename ArgumentConversion>
inline OverloadResolutionResult resolve_member_overload_with_argument_nodes_using_conversion(
	std::span<const ASTNode> overloads,
	const TypeSpecifierNode& object_type,
	std::span<const TypeSpecifierNode> argument_types,
	const ArgumentNodeContainer& argument_nodes,
	const ArgumentConversion& build_conversion) {
	struct ViableMemberCandidate {
		const ASTNode* overload = nullptr;
		ArgumentConversionInfoVector conversion_infos;
		ReferenceQualifier ref_qualifier = ReferenceQualifier::None;
		bool is_static = false;
	};

	OverloadResolutionTypeSpecifierVector comparison_argument_types;
	comparison_argument_types.push_back(object_type);
	for (const TypeSpecifierNode& argument_type : argument_types) {
		comparison_argument_types.push_back(argument_type);
	}

	std::vector<ViableMemberCandidate> viable_candidates;
	viable_candidates.reserve(overloads.size());

	const bool object_is_const = memberObjectTypeIsConst(object_type);
	const bool object_is_volatile = memberObjectTypeIsVolatile(object_type);
	const bool object_is_lvalue = object_type.runtime_pointer_depth() > 0 || object_type.is_lvalue_reference() ||
		orderedDeclaratorIsLvalueReference(object_type);

	for (const ASTNode& overload : overloads) {
		if (!overload.is<FunctionDeclarationNode>()) {
			continue;
		}
		const FunctionDeclarationNode& function = overload.as<FunctionDeclarationNode>();
		if (!function.is_static() && ((object_is_const && !function.is_const_member_function()) ||
			(object_is_volatile && !function.is_volatile_member_function()))) {
			continue;
		}
		const ReferenceQualifier ref_qualifier = function.function_reference_qualifier();
		if (ref_qualifier == ReferenceQualifier::RValueReference && object_is_lvalue) {
			continue;
		}
		if (ref_qualifier == ReferenceQualifier::LValueReference && !object_is_lvalue &&
			!(function.is_const_member_function() && !function.is_volatile_member_function())) {
			continue;
		}

		const auto& parameters = function.parameter_nodes();
		const size_t min_required = countMinRequiredArgs(function);
		if (argument_types.size() < min_required ||
			(!function.is_variadic() && argument_types.size() > parameters.size())) {
			continue;
		}

		ViableMemberCandidate candidate;
		candidate.overload = &overload;
		candidate.ref_qualifier = ref_qualifier;
		candidate.is_static = function.is_static();
		const bool adds_object_qualification =
			(!object_is_const && function.is_const_member_function()) ||
			(!object_is_volatile && function.is_volatile_member_function());
		candidate.conversion_infos.push_back({
			adds_object_qualification
				? ConversionRank::QualificationAdjustment
				: ConversionRank::ExactMatch,
			nullptr,
			true});

		const size_t params_to_check = std::min(parameters.size(), argument_types.size());
		bool all_convertible = true;
		for (size_t i = 0; i < params_to_check; ++i) {
			const TypeSpecifierNode& parameter_type =
				parameters[i].as<DeclarationNode>().type_specifier_node();
			const ASTNode* argument_node =
				getOverloadArgumentNodeOrNull(argument_nodes, i);
			const ArgumentConversionInfo conversion = build_conversion(argument_types[i], parameter_type, argument_node);
			if (!conversion.is_valid) {
				all_convertible = false;
				break;
			}
			candidate.conversion_infos.push_back(conversion);
		}
		if (!all_convertible) {
			continue;
		}
		if (function.is_variadic()) {
			for (size_t i = params_to_check; i < argument_types.size(); ++i) {
				candidate.conversion_infos.push_back(
					ArgumentConversionInfo::ellipsis_match_variadic());
			}
		}
		viable_candidates.push_back(std::move(candidate));
	}

	if (viable_candidates.empty()) {
		return OverloadResolutionResult::no_match();
	}

	const ViableMemberCandidate* best_candidate = nullptr;
	for (size_t i = 0; i < viable_candidates.size(); ++i) {
		bool is_dominated = false;
		for (size_t j = 0; j < viable_candidates.size(); ++j) {
			if (i == j) {
				continue;
			}
			// A static member has no implicit object conversion to compare.
			const size_t object_offset = viable_candidates[j].is_static || viable_candidates[i].is_static ? 1 : 0;
			const ConversionInfoComparison comparison = compareConversionInfoLists(
				std::span<const TypeSpecifierNode>(comparison_argument_types.data(), comparison_argument_types.size()).subspan(object_offset),
				std::span<const ArgumentConversionInfo>(viable_candidates[j].conversion_infos.data(),
					viable_candidates[j].conversion_infos.size()).subspan(object_offset),
				std::span<const ArgumentConversionInfo>(viable_candidates[i].conversion_infos.data(),
					viable_candidates[i].conversion_infos.size()).subspan(object_offset));
			const ReferenceQualifier lhs_ref_qualifier = viable_candidates[j].ref_qualifier;
			const ReferenceQualifier rhs_ref_qualifier = viable_candidates[i].ref_qualifier;
			const bool lhs_has_object_ref_preference = object_is_lvalue
				? lhs_ref_qualifier == ReferenceQualifier::LValueReference
				: lhs_ref_qualifier == ReferenceQualifier::RValueReference;
			const bool rhs_has_object_ref_preference = object_is_lvalue
				? rhs_ref_qualifier == ReferenceQualifier::LValueReference
				: rhs_ref_qualifier == ReferenceQualifier::RValueReference;
			if ((comparison.lhs_is_better && !comparison.lhs_is_worse) ||
				(object_offset == 0 && !comparison.lhs_is_better && !comparison.lhs_is_worse &&
					lhs_has_object_ref_preference && !rhs_has_object_ref_preference)) {
				is_dominated = true;
				break;
			}
		}
		if (is_dominated) {
			continue;
		}
		if (best_candidate != nullptr) {
			return OverloadResolutionResult::ambiguous();
		}
		best_candidate = &viable_candidates[i];
	}

	return best_candidate != nullptr
		? OverloadResolutionResult(best_candidate->overload)
		: OverloadResolutionResult::no_match();
}

template <typename ArgumentNodeContainer>
inline OverloadResolutionResult resolve_member_overload_with_argument_nodes(std::span<const ASTNode> overloads, const TypeSpecifierNode& object_type,
	std::span<const TypeSpecifierNode> argument_types, const ArgumentNodeContainer& argument_nodes) {
	return resolve_member_overload_with_argument_nodes_using_conversion(
		overloads, object_type, argument_types, argument_nodes, buildArgumentConversionInfo);
}

// Result of operator overload resolution
struct OperatorOverloadResult {
	const StructMemberFunction* member_overload = nullptr;
	const FunctionDeclarationNode* free_function_overload = nullptr; // For free-function operators
	TypeIndex compatibility_declaring_type_index{};
	TypeId declaring_type{};
	bool is_ambiguous = false;
	bool has_match = false;
	bool is_free_function = false; // True when free_function_overload is the active match

	OperatorOverloadResult() = default;
	explicit OperatorOverloadResult(const StructMemberFunction* overload, TypeId declaring_type, TypeIndex compatibility_declaring_type_index)
		: member_overload(overload), compatibility_declaring_type_index(compatibility_declaring_type_index),
		declaring_type(declaring_type), has_match(overload != nullptr) {}
	explicit OperatorOverloadResult(const StructMemberFunction* overload, TypeId declaring_type)
		: member_overload(overload), declaring_type(declaring_type), has_match(overload != nullptr) {}
	explicit OperatorOverloadResult(const FunctionDeclarationNode* free_func)
		: free_function_overload(free_func), has_match(free_func != nullptr), is_free_function(free_func != nullptr) {}

	static OperatorOverloadResult ambiguous() {
		OperatorOverloadResult result;
		result.is_ambiguous = true;
		return result;
	}

	static OperatorOverloadResult no_match() {
		return OperatorOverloadResult();
	}

	static OperatorOverloadResult no_overload() {
		return no_match();
	}
};

// Resolve a current-instantiation pattern TypeIndex to its concrete owner.
// Instantiated StructDeclarationNodes retain the exact source pattern declaration,
// so this does not depend on source spelling or template-name suffixes.
inline TypeIndex resolveSelfRefParamIndex(TypeIndex param_idx, TypeIndex left_type_index) {
	const size_t type_info_size = getTypeInfoCount();
	if (!param_idx.is_valid() || param_idx.index() >= type_info_size || left_type_index.index() >= type_info_size)
		return param_idx;
	if (param_idx == left_type_index)
		return left_type_index;
	const StructTypeInfo* param_struct_info = getTypeInfo(param_idx).getStructInfo();
	const StructTypeInfo* owner_struct_info = getTypeInfo(left_type_index).getStructInfo();
	if (param_struct_info == nullptr || owner_struct_info == nullptr ||
		param_struct_info->declaration_node == nullptr ||
		owner_struct_info->declaration_node == nullptr) {
		return param_idx;
	}
	const StructDeclarationNode* param_declaration =
		param_struct_info->declaration_node->injected_class_pattern_declaration() != nullptr
			? param_struct_info->declaration_node->injected_class_pattern_declaration()
			: param_struct_info->declaration_node;
	const StructDeclarationNode* owner_declaration =
		owner_struct_info->declaration_node->injected_class_pattern_declaration() != nullptr
			? owner_struct_info->declaration_node->injected_class_pattern_declaration()
			: owner_struct_info->declaration_node;
	if (param_declaration != owner_declaration) {
		return param_idx;
	}
	const bool param_is_concrete_instantiation =
		param_struct_info->declaration_node->injected_class_pattern_declaration() != nullptr;
	if (param_is_concrete_instantiation) {
		const auto& param_args = getTypeInfo(param_idx).templateArgs();
		const auto& owner_args = getTypeInfo(left_type_index).templateArgs();
		if (!FlashCpp::equalTemplateArgInfoListIdentity(
				std::span<const TypeInfo::TemplateArgInfo>(
					param_args.data(), param_args.size()),
				std::span<const TypeInfo::TemplateArgInfo>(
					owner_args.data(), owner_args.size()))) {
			return param_idx;
		}
	}
	return left_type_index;
}

// Some injected-class types are represented by a dependent TypeInfo that has no
// StructInfo.  In that case the TypeSpecifierNode's parser-bound declaration is
// the authoritative identity for the current instantiation.
inline TypeIndex resolveSelfRefParamIndex(
	TypeIndex param_idx,
	TypeIndex left_type_index,
	const StructDeclarationNode* injected_class_declaration) {
	TypeIndex resolved = resolveSelfRefParamIndex(param_idx, left_type_index);
	if (resolved != param_idx || injected_class_declaration == nullptr ||
		!left_type_index.is_valid() ||
		left_type_index.index() >= getTypeInfoCount()) {
		return resolved;
	}

	const StructTypeInfo* owner_struct_info =
		getTypeInfo(left_type_index).getStructInfo();
	if (owner_struct_info == nullptr ||
		owner_struct_info->declaration_node == nullptr) {
		return param_idx;
	}

	const StructDeclarationNode* param_declaration =
		injected_class_declaration->injected_class_pattern_declaration() != nullptr
			? injected_class_declaration->injected_class_pattern_declaration()
			: injected_class_declaration;
	const StructDeclarationNode* owner_declaration =
		owner_struct_info->declaration_node->injected_class_pattern_declaration() != nullptr
			? owner_struct_info->declaration_node->injected_class_pattern_declaration()
			: owner_struct_info->declaration_node;
	if (param_declaration != owner_declaration) {
		return param_idx;
	}

	const TypeInfo* param_type_info = tryGetTypeInfo(param_idx);
	const TypeInfo* owner_type_info = tryGetTypeInfo(left_type_index);
	const bool param_is_concrete_instantiation =
		param_type_info != nullptr &&
		param_type_info->isTemplateInstantiation() &&
		!param_type_info->templateArgs().empty();
	if (param_is_concrete_instantiation) {
		if (owner_type_info == nullptr ||
			!FlashCpp::equalTemplateArgInfoListIdentity(
				std::span<const TypeInfo::TemplateArgInfo>(
					param_type_info->templateArgs().data(),
					param_type_info->templateArgs().size()),
				std::span<const TypeInfo::TemplateArgInfo>(
					owner_type_info->templateArgs().data(),
					owner_type_info->templateArgs().size()))) {
			// A different explicit specialization is not an injected-class-name
			// reference to the current owner, even when both share the same pattern
			// declaration. Preserve its registered type identity.
			return param_idx;
		}
	}
	return left_type_index;
}

inline TypeIndex typeIndexForRegisteredStructName(StringHandle name) {
	if (!name.isValid()) {
		return TypeIndex{};
	}
	auto type_it = getTypesByNameMap().find(name);
	if (type_it == getTypesByNameMap().end() || type_it->second == nullptr) {
		return TypeIndex{};
	}
	TypeIndex index = type_it->second->registeredTypeIndex();
	if (!index.is_valid()) {
		index = type_it->second->type_index_;
	}
	return index.is_valid()
		? index.withCategory(TypeCategory::Struct)
		: TypeIndex{};
}

// Look up the TypeInfo for a class being defined/instantiated from its pattern
// StructDeclarationNode. Member class templates are often registered under the
// leaf name ("iterator") while pattern_struct.name() is qualified
// ("outer::iterator"), so try every identity the defining class may use.
inline TypeIndex resolveDefiningClassTypeIndex(const StructDeclarationNode& owner_decl) {
	if (TypeIndex by_name = typeIndexForRegisteredStructName(owner_decl.name());
		by_name.is_valid()) {
		return by_name;
	}
	if (TypeIndex by_semantic = typeIndexForRegisteredStructName(owner_decl.semantic_name());
		by_semantic.is_valid()) {
		return by_semantic;
	}

	std::string_view owner_name_view = StringTable::getStringView(owner_decl.name());
	std::string_view leaf_view = simpleBaseName(owner_name_view);
	if (!leaf_view.empty() && leaf_view != owner_name_view) {
		if (TypeIndex by_leaf = typeIndexForRegisteredStructName(
				StringTable::getOrInternStringHandle(leaf_view));
			by_leaf.is_valid()) {
			return by_leaf;
		}
	}
	return TypeIndex{};
}

inline TypeIndex instantiatedOwnerTypeIndex(std::string_view struct_name) {
	return typeIndexForRegisteredStructName(
		StringTable::getOrInternStringHandle(struct_name));
}

// Explicit self-type rewrite requires a matched from/to pair. When either side
// is unavailable, disable the pair (callers fall back to name-based rewrite).
inline void bindSelfTypeRewritePair(
	TypeIndex from_index,
	TypeIndex to_index,
	TypeIndex& self_rewrite_from,
	TypeIndex& self_rewrite_to) {
	if (from_index.is_valid() && to_index.is_valid()) {
		self_rewrite_from = from_index;
		self_rewrite_to = to_index;
		return;
	}
	self_rewrite_from = TypeIndex{};
	self_rewrite_to = TypeIndex{};
}

inline TypeId tryGetCanonicalOverloadClassTypeId(CanonicalTypeTable& table, const TypeSpecifierNode& syntax) {
	TypeSpecifierNode canonical_syntax = syntax;
	const TypeInfo* const source_type_info = tryGetTypeInfo(syntax.type_index());
	const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(syntax.type_index());
	const bool is_alias = source_type_info != nullptr && (source_type_info->isTypeAlias() ||
		(resolved_alias.terminal_type_info != nullptr && resolved_alias.terminal_type_info != source_type_info));
	if (is_alias) {
		const ResolvedAliasTypeInfo alias = resolved_alias;
		if (alias.pointer_depth != 0 || alias.reference_qualifier != ReferenceQualifier::None ||
			alias.has_ordered_declarator || alias.isArray() || alias.pointee_array_declarator ||
			alias.function_signature.has_value() || alias.has_member_class_owner()) {
			return {};
		}
		canonical_syntax.clear_type_entity();
		canonical_syntax.clear_template_specialization();
		canonical_syntax.set_type_index(alias.type_index);
		canonical_syntax.set_cv_qualifier(canonical_syntax.cv_qualifier() | alias.cv_qualifier);
	}
	canonical_syntax.set_reference_qualifier(ReferenceQualifier::None);
	tryBindPublishedTypeEntity(canonical_syntax);
	const CanonicalTypeImport imported = importCanonicalOverloadNominalType(table, canonical_syntax);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return {};
	}
	const TypeId class_type = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, imported.type)).first;
	const CanonicalTypeKind kind = table.node(class_type).kind;
	return kind == CanonicalTypeKind::Record || kind == CanonicalTypeKind::TemplateSpecialization ? class_type : TypeId{};
}

// Inherited operator lookup consumes completion-time class-base publication.
inline bool appendCanonicalOverloadBaseTypes(const CanonicalTypeTable& table, TypeId class_type, std::vector<TypeId>& pending_types) {
	if (!table.hasClassBaseSchema(class_type)) {
		return false;
	}
	const size_t base_count = table.classBaseCount(class_type);
	for (size_t index = 0; index < base_count; ++index) {
		pending_types.push_back(table.classBaseAt(class_type, index).type);
	}
	return true;
}

inline bool binaryOperatorUsesTypeIndexIdentity(TypeCategory cat) {
	return needs_type_index(cat);
}

inline TypeCategory effectiveBinaryOperatorTypeFromSpec(const TypeSpecifierNode& spec) {
	TypeCategory type = spec.category();
	if (spec.type_index().is_valid()) {
		if (const TypeInfo* ti = tryGetTypeInfo(spec.type_index())) {
			const TypeCategory actual_type = ti->category();
			const bool actual_type_is_usable =
				actual_type != TypeCategory::Invalid && actual_type != TypeCategory::Void;
			const bool should_replace_current_type =
				type == TypeCategory::Invalid || type == TypeCategory::Void ||
				(type == TypeCategory::Struct && actual_type == TypeCategory::Enum);
			if (actual_type_is_usable && should_replace_current_type) {
				type = actual_type;
			}
		}
	}
	if (type == TypeCategory::Invalid || type == TypeCategory::Void) {
		return TypeCategory::Struct;
	}
	return type;
}

inline bool isConcreteBinaryOperatorOperandType(const TypeSpecifierNode& spec) {
	TypeCategory type = effectiveBinaryOperatorTypeFromSpec(spec);
	if (type == TypeCategory::Invalid || type == TypeCategory::Void) {
		return false;
	}
	if (binaryOperatorUsesTypeIndexIdentity(type)) {
		return spec.type_index().is_valid();
	}
	return true;
}

inline bool isUserDefinedBinaryOperatorOperandType(const TypeSpecifierNode& spec) {
	if (spec.is_function_pointer() || spec.is_member_function_pointer() || spec.is_member_object_pointer()) {
		return false;
	}
	size_t total_pointer_depth = spec.pointer_depth();
	TypeCategory type = effectiveBinaryOperatorTypeFromSpec(spec);
	if (spec.type_index().is_valid()) {
		const ResolvedAliasTypeInfo alias_info = resolveAliasTypeInfo(spec.type_index());
		total_pointer_depth += alias_info.pointer_depth;
		if (alias_info.type_index.is_valid()) {
			type = alias_info.typeEnum();
		}
	}
	if (total_pointer_depth > 0) {
		return false;
	}
	return binaryOperatorUsesTypeIndexIdentity(type) && spec.type_index().is_valid();
}

inline TypeSpecifierNode makeBinaryOperatorTypeSpecifier(TypeIndex type_index) {
	TypeCategory effective_type = type_index.category();
	SizeInBits size_bits{};

	if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
		if (effective_type == TypeCategory::Invalid || effective_type == TypeCategory::Void || binaryOperatorUsesTypeIndexIdentity(effective_type)) {
			if (type_info->category() != TypeCategory::Invalid && !type_info->isVoid()) {
				effective_type = type_info->category();
			} else if (effective_type == TypeCategory::Invalid || effective_type == TypeCategory::Void) {
				effective_type = TypeCategory::Struct;
			}
		}

		if (const StructTypeInfo* struct_info = type_info->getStructInfo()) {
			size_bits = struct_info->sizeInBits();
		} else if (type_info->hasStoredSize()) {
			size_bits = type_info->sizeInBits();
		}
	}

	if (!size_bits.is_set() && effective_type != TypeCategory::Invalid && effective_type != TypeCategory::Void) {
		size_bits = SizeInBits{get_type_size_bits(effective_type)};
	}

	if (binaryOperatorUsesTypeIndexIdentity(effective_type) || type_index.is_valid()) {
		return TypeSpecifierNode(type_index.withCategory(effective_type), size_bits, Token{}, CVQualifier::None, ReferenceQualifier::None);
	}

	return TypeSpecifierNode(effective_type, TypeQualifier::None, size_bits, Token{}, CVQualifier::None);
}

inline TypeId canonicalSelfReferenceClassType(CanonicalTypeTable& table, TypeId type);

inline TypeSpecifierNode resolveTypeSpecifierForSelfReference(const TypeSpecifierNode& type_spec, TypeId enclosing_type_id) {
	if (!enclosing_type_id) {
		return type_spec;
	}
	FrontendContext* const context = FrontendContext::active();
	if (context == nullptr) {
		return type_spec;
	}
	CanonicalTypeTable& table = context->canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const TypeId owner_class_type = canonicalSelfReferenceClassType(table, enclosing_type_id);
	TypeSpecifierNode canonical_parameter = type_spec;
	tryBindPublishedTypeEntity(canonical_parameter);
	const CanonicalTypeImport parameter_import = importCanonicalOverloadNominalType(table, canonical_parameter);
	if (parameter_import.status != CanonicalTypeImportStatus::Supported) {
		return type_spec;
	}
	const TypeId parameter_class_type = canonicalSelfReferenceClassType(table, parameter_import.type);
	const CanonicalTypeNode owner_node = table.node(owner_class_type);
	const CanonicalTypeNode parameter_node = table.node(parameter_class_type);
	bool is_current_instantiation = parameter_class_type == owner_class_type;
	if (!is_current_instantiation && type_spec.has_injected_class_declaration()) {
		const StructDeclarationNode* injected_declaration = type_spec.injected_class_declaration();
		const StructDeclarationNode* pattern_declaration =
			injected_declaration->injected_class_pattern_declaration() != nullptr
				? injected_declaration->injected_class_pattern_declaration()
				: injected_declaration;
		if (owner_node.kind == CanonicalTypeKind::Record && parameter_node.kind == CanonicalTypeKind::Record && pattern_declaration->has_entity_id()) {
			const EntityId pattern_entity = pattern_declaration->entity_id();
			is_current_instantiation = table.recordEntity(parameter_class_type) == pattern_entity &&
				table.recordEntity(owner_class_type) == pattern_entity;
		} else if (owner_node.kind == CanonicalTypeKind::TemplateSpecialization && parameter_node.kind == CanonicalTypeKind::Record &&
			pattern_declaration->has_template_decl_id() && pattern_declaration->has_entity_id()) {
			is_current_instantiation = table.templateSpecializationDecl(owner_class_type) == pattern_declaration->template_decl_id() &&
				table.recordEntity(parameter_class_type) == pattern_declaration->entity_id();
		}
	}
	if (!is_current_instantiation) {
		return type_spec;
	}
	const TypeInfo* const owner_type_info = tryFindCanonicalOverloadClassTypeInfo(table, owner_class_type);
	if (owner_type_info == nullptr) {
		return type_spec;
	}
	const TypeIndex owner_type_index = owner_type_info->registeredTypeIndex();
	if (!owner_type_index.is_valid()) {
		return type_spec;
	}
	transaction.commit();
	TypeSpecifierNode resolved = type_spec;
	resolved.clear_type_entity();
	resolved.clear_injected_class_declaration();
	resolved.clear_template_specialization();
	resolved.set_type_index(owner_type_index.withCategory(TypeCategory::Struct));
	return resolved;
}

inline TypeSpecifierNode resolveTypeSpecifierForSelfReference(const TypeSpecifierNode& type_spec, TypeIndex enclosing_type_index) {
	FrontendContext& context = requireFrontendContext();
	CanonicalTypeTable& table = context.canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const TypeSpecifierNode enclosing_type_spec = makeBinaryOperatorTypeSpecifier(enclosing_type_index);
	const TypeId enclosing_type_id = tryGetCanonicalOverloadClassTypeId(table, enclosing_type_spec);
	if (enclosing_type_id) {
		TypeSpecifierNode resolved = resolveTypeSpecifierForSelfReference(type_spec, enclosing_type_id);
		transaction.commit();
		return resolved;
	}
	TypeSpecifierNode resolved = type_spec;
	TypeCategory resolved_type = resolved.category();
	if (resolved.type_index().is_valid()) {
		if (const TypeInfo* type_info = tryGetTypeInfo(resolved.type_index())) {
			const TypeCategory actual_type = type_info->category();
			if (actual_type != TypeCategory::Invalid && actual_type != TypeCategory::Void) {
				resolved_type = actual_type;
			}
		}
	}
	if (needs_type_index(resolved_type)) {
		resolved.set_type_index(resolveSelfRefParamIndex(resolved.type_index(), enclosing_type_index, resolved.injected_class_declaration()));
	}
	return resolved;
}

inline TypeSpecifierNode resolveBinaryOperatorTypeForSelfReference(const TypeSpecifierNode& type_spec, TypeId enclosing_type_id) {
	return resolveTypeSpecifierForSelfReference(type_spec, enclosing_type_id);
}

inline TypeSpecifierNode resolveBinaryOperatorTypeForSelfReference(const TypeSpecifierNode& type_spec, TypeIndex enclosing_type_index) {
	return resolveTypeSpecifierForSelfReference(type_spec, enclosing_type_index);
}

inline ConversionRank rankBinaryOperatorOperandMatch(const TypeSpecifierNode& arg_spec, const TypeSpecifierNode& param_spec,
	TypeId enclosing_type_id, const ASTNode* argument_node) {
	TypeSpecifierNode resolved_param_spec = resolveBinaryOperatorTypeForSelfReference(param_spec, enclosing_type_id);
	if (!arg_spec.is_pointer() &&
		!resolved_param_spec.is_pointer() &&
		arg_spec.category() != TypeCategory::Struct &&
		resolved_param_spec.category() == TypeCategory::Struct) {
		if (!resolved_param_spec.type_index().is_valid() ||
			resolved_param_spec.type_index().index() >= getTypeInfoCount() ||
			!getTypeInfo(resolved_param_spec.type_index()).getStructInfo()) {
			auto conversion = buildConversionPlan(arg_spec, resolved_param_spec, argument_node);
			return conversion.is_valid ? conversion.rank : ConversionRank::NoMatch;
		}
		if (!hasImplicitConvertingConstructorForArgument(resolved_param_spec, arg_spec, argument_node)) {
			return ConversionRank::NoMatch;
		}
		return ConversionRank::UserDefined;
	}
	auto conversion = buildConversionPlan(arg_spec, resolved_param_spec, argument_node);
	return conversion.is_valid ? conversion.rank : ConversionRank::NoMatch;
}

inline ConversionRank rankBinaryOperatorOperandMatch(
	const TypeSpecifierNode& arg_spec, const TypeSpecifierNode& param_spec, TypeId enclosing_type_id) {
	return rankBinaryOperatorOperandMatch(arg_spec, param_spec, enclosing_type_id, nullptr);
}

inline ConversionRank rankBinaryOperatorOperandMatch(const TypeSpecifierNode& arg_spec, const TypeSpecifierNode& param_spec,
	const TypeSpecifierNode& enclosing_type_spec, const ASTNode* argument_node) {
	FrontendContext* const context = FrontendContext::active();
	if (context == nullptr) {
		return rankBinaryOperatorOperandMatch(arg_spec, param_spec, TypeId{}, argument_node);
	}
	CanonicalTypeTable& table = context->canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const TypeId enclosing_type_id = tryGetCanonicalOverloadClassTypeId(table, enclosing_type_spec);
	return rankBinaryOperatorOperandMatch(arg_spec, param_spec, enclosing_type_id, argument_node);
}

inline TypeId canonicalSelfReferenceClassType(CanonicalTypeTable& table, TypeId type) {
	while (type) {
		type = table.withoutTopLevelQualifiers(type);
		const CanonicalTypeNode node = table.node(type);
		if (node.kind == CanonicalTypeKind::LValueReference ||
			node.kind == CanonicalTypeKind::RValueReference ||
			node.kind == CanonicalTypeKind::Pointer || node.kind == CanonicalTypeKind::Array) {
			type = node.child;
			continue;
		}
		return type;
	}
	return {};
}

inline bool isOperatorObjectReferenceViable(const TypeSpecifierNode& object_spec, const StructMemberFunction& member_func) {
	const bool is_lvalue = object_spec.is_lvalue_reference() || orderedDeclaratorIsLvalueReference(object_spec);
	return member_func.ref_qualifier == ReferenceQualifier::None ||
		(member_func.ref_qualifier == ReferenceQualifier::LValueReference ?
			(is_lvalue || (member_func.is_const() && !member_func.is_volatile())) : !is_lvalue);
}

inline ConversionRank rankImplicitObjectToOperator(const TypeSpecifierNode& object_spec, const StructMemberFunction& member_func,
	TypeId actual_object_type_id, TypeId member_owner_type_id) {
	if (!isOperatorObjectReferenceViable(object_spec, member_func)) {
		return ConversionRank::NoMatch;
	}
	if (object_spec.is_const() && !member_func.is_const()) {
		return ConversionRank::NoMatch;
	}
	if (object_spec.is_volatile() && !member_func.is_volatile()) {
		return ConversionRank::NoMatch;
	}

	const bool uses_base_member = actual_object_type_id && member_owner_type_id && actual_object_type_id != member_owner_type_id;

	if (uses_base_member) {
		return ConversionRank::Conversion;
	}
	if ((!object_spec.is_const() && member_func.is_const()) ||
		(!object_spec.is_volatile() && member_func.is_volatile())) {
		return ConversionRank::QualificationAdjustment;
	}

	return ConversionRank::ExactMatch;
}

inline ConversionRank rankBinaryOperatorOperandMatch(const TypeSpecifierNode& arg_spec, const TypeSpecifierNode& param_spec,
	TypeIndex enclosing_type_index, const ASTNode* argument_node) {
	const TypeSpecifierNode resolved_param_spec = resolveBinaryOperatorTypeForSelfReference(param_spec, enclosing_type_index);
	return rankBinaryOperatorOperandMatch(arg_spec, resolved_param_spec, TypeId{}, argument_node);
}

inline ConversionRank rankImplicitObjectToOperator(const TypeSpecifierNode& object_spec, const StructMemberFunction& member_func,
	TypeIndex actual_object_type_index, TypeIndex member_owner_type_index) {
	if (!isOperatorObjectReferenceViable(object_spec, member_func)) {
		return ConversionRank::NoMatch;
	}
	if (object_spec.is_const() && !member_func.is_const()) {
		return ConversionRank::NoMatch;
	}
	if (object_spec.is_volatile() && !member_func.is_volatile()) {
		return ConversionRank::NoMatch;
	}
	if (actual_object_type_index.is_valid() && member_owner_type_index.is_valid() && actual_object_type_index != member_owner_type_index) {
		return ConversionRank::Conversion;
	}
	if ((!object_spec.is_const() && member_func.is_const()) || (!object_spec.is_volatile() && member_func.is_volatile())) {
		return ConversionRank::QualificationAdjustment;
	}
	return ConversionRank::ExactMatch;
}

enum class BinaryOperatorCandidateComparison {
	Better,
	Worse,
	Equivalent,
	Incomparable,
};

inline std::vector<ASTNode> collectFreeOperatorCandidates(
	std::string_view operator_name,
	std::span<const TypeSpecifierNode> operand_types,
	const SymbolTable& symbol_table) {
	auto overloads = symbol_table.lookup_all(operator_name);
	std::vector<TypeSpecifierNode> adl_arg_types(operand_types.begin(), operand_types.end());
	auto adl_candidates = symbol_table.lookup_adl(operator_name, adl_arg_types);

	std::unordered_set<std::string_view> existing_mangled;
	std::unordered_set<const FunctionDeclarationNode*> existing_ptrs;
	existing_mangled.reserve(overloads.size());
	existing_ptrs.reserve(overloads.size());
	for (const ASTNode& node : overloads) {
		if (!node.is<FunctionDeclarationNode>()) {
			continue;
		}
		const auto& function = node.as<FunctionDeclarationNode>();
		if (function.has_mangled_name()) {
			existing_mangled.insert(function.mangled_name());
		} else {
			existing_ptrs.insert(&function);
		}
	}

	for (ASTNode& candidate : adl_candidates) {
		if (!candidate.is<FunctionDeclarationNode>()) {
			overloads.push_back(std::move(candidate));
			continue;
		}
		const auto& function = candidate.as<FunctionDeclarationNode>();
		const bool is_duplicate = function.has_mangled_name()
			? !existing_mangled.insert(function.mangled_name()).second
			: !existing_ptrs.insert(&function).second;
		if (!is_duplicate) {
			overloads.push_back(std::move(candidate));
		}
	}
	return overloads;
}

inline BinaryOperatorCandidateComparison compareBinaryOperatorCandidateRanks(
	ConversionRank lhs_lhs_rank,
	ConversionRank lhs_rhs_rank,
	ConversionRank rhs_lhs_rank,
	ConversionRank rhs_rhs_rank) {
	bool lhs_is_better = false;
	bool lhs_is_worse = false;

	if (lhs_lhs_rank < rhs_lhs_rank)
		lhs_is_better = true;
	else if (lhs_lhs_rank > rhs_lhs_rank)
		lhs_is_worse = true;

	if (lhs_rhs_rank < rhs_rhs_rank)
		lhs_is_better = true;
	else if (lhs_rhs_rank > rhs_rhs_rank)
		lhs_is_worse = true;

	if (lhs_is_better && !lhs_is_worse)
		return BinaryOperatorCandidateComparison::Better;
	if (!lhs_is_better && lhs_is_worse)
		return BinaryOperatorCandidateComparison::Worse;
	if (!lhs_is_better && !lhs_is_worse)
		return BinaryOperatorCandidateComparison::Equivalent;
	return BinaryOperatorCandidateComparison::Incomparable;
}

// Same rank comparison, then C++20 [over.ics.rank]/3.2.3 rvalue→T&& vs const T&
// preference on the right-hand operand (shared with free-function overload resolution).
inline BinaryOperatorCandidateComparison compareBinaryOperatorCandidatesWithRefTiebreak(
	ConversionRank lhs_lhs_rank,
	ConversionRank lhs_rhs_rank,
	const TypeSpecifierNode* lhs_rhs_param,
	ConversionRank rhs_lhs_rank,
	ConversionRank rhs_rhs_rank,
	const TypeSpecifierNode* rhs_rhs_param,
	const TypeSpecifierNode& right_arg_spec) {
	BinaryOperatorCandidateComparison rank_cmp = compareBinaryOperatorCandidateRanks(
		lhs_lhs_rank,
		lhs_rhs_rank,
		rhs_lhs_rank,
		rhs_rhs_rank);
	if (rank_cmp != BinaryOperatorCandidateComparison::Equivalent) {
		return rank_cmp;
	}
	if (lhs_rhs_param == nullptr || rhs_rhs_param == nullptr) {
		return BinaryOperatorCandidateComparison::Equivalent;
	}

	ArgumentConversionInfo lhs_info{lhs_rhs_rank, lhs_rhs_param, true};
	ArgumentConversionInfo rhs_info{rhs_rhs_rank, rhs_rhs_param, true};
	const int tie = compareArgumentConversionInfo(right_arg_spec, lhs_info, rhs_info);
	if (tie < 0) {
		return BinaryOperatorCandidateComparison::Better;
	}
	if (tie > 0) {
		return BinaryOperatorCandidateComparison::Worse;
	}
	return BinaryOperatorCandidateComparison::Equivalent;
}

inline bool classHasLocalOperatorName(const StructTypeInfo& struct_info, OverloadableOperator operator_kind);
inline bool classHasUsingDeclarationForOperator(const StructTypeInfo& struct_info, OverloadableOperator operator_kind);
inline void appendCompatibilityUnaryOperatorBaseTypes(
	const StructTypeInfo& struct_info, OverloadableOperator operator_kind, std::vector<TypeIndex>& pending_types);

inline OperatorOverloadResult findBinaryOperatorOverloadCompatibility(const TypeSpecifierNode& left_type_spec,
	const TypeSpecifierNode& right_type_spec, OverloadableOperator operator_kind, const ASTNode* right_argument) {
	const TypeIndex left_type_index = left_type_spec.type_index();
	if (!left_type_index.is_valid() || left_type_index.index() >= getTypeInfoCount()) {
		return OperatorOverloadResult::no_overload();
	}
	struct OperatorCandidate {
		ConversionRank lhs_rank;
		ConversionRank rhs_rank;
		const StructMemberFunction* member_func;
		const TypeSpecifierNode* rhs_param_type;
		TypeIndex owner_type_index;
	};
	std::vector<OperatorCandidate> candidates;
	std::vector<TypeIndex> pending_types{left_type_index};
	for (size_t pending_index = 0; pending_index < pending_types.size(); ++pending_index) {
		const TypeIndex owner_type_index = pending_types[pending_index];
		if (!owner_type_index.is_valid() || owner_type_index.index() >= getTypeInfoCount()) {
			continue;
		}
		const StructTypeInfo* const struct_info = getTypeInfo(owner_type_index).getStructInfo();
		if (struct_info == nullptr) {
			continue;
		}
		for (const StructMemberFunction& member_func : struct_info->member_functions) {
			if (operator_kind == OverloadableOperator::Assign) {
				if (!isAssignOperator(member_func.operator_kind)) {
					continue;
				}
			} else if (member_func.operator_kind != operator_kind) {
				continue;
			}
			if (!member_func.function_decl.is<FunctionDeclarationNode>()) {
				continue;
			}
			const FunctionDeclarationNode& function = member_func.function_decl.as<FunctionDeclarationNode>();
			const auto& params = function.parameter_nodes();
			if (params.empty() || !params[0].is<DeclarationNode>() || countMinRequiredArgs(function) > 1) {
				continue;
			}
			const auto& param_type_node = params[0].as<DeclarationNode>().type_node();
			if (!param_type_node.is<TypeSpecifierNode>()) {
				continue;
			}
			const ConversionRank lhs_rank = rankImplicitObjectToOperator(left_type_spec, member_func, left_type_index, owner_type_index);
			if (lhs_rank == ConversionRank::NoMatch) {
				continue;
			}
			const TypeSpecifierNode& rhs_param_spec = param_type_node.as<TypeSpecifierNode>();
			const ConversionRank rhs_rank = rankBinaryOperatorOperandMatch(right_type_spec, rhs_param_spec, owner_type_index, right_argument);
			if (rhs_rank != ConversionRank::NoMatch) {
				candidates.push_back({lhs_rank, rhs_rank, &member_func, &rhs_param_spec, owner_type_index});
			}
		}
		if (classHasUsingDeclarationForOperator(*struct_info, operator_kind)) {
			appendCompatibilityUnaryOperatorBaseTypes(*struct_info, operator_kind, pending_types);
		} else if (!classHasLocalOperatorName(*struct_info, operator_kind)) {
			for (const BaseClassSpecifier& base : struct_info->base_classes) {
				if (base.type_index.is_valid()) {
					pending_types.push_back(base.type_index);
				}
			}
		}
	}
	if (candidates.empty()) {
		return OperatorOverloadResult::no_overload();
	}
	const OperatorCandidate* best_candidate = nullptr;
	size_t best_candidate_count = 0;
	for (const OperatorCandidate& candidate : candidates) {
		bool is_dominated = false;
		for (const OperatorCandidate& other : candidates) {
			if (&candidate != &other && compareBinaryOperatorCandidatesWithRefTiebreak(other.lhs_rank, other.rhs_rank, other.rhs_param_type,
					candidate.lhs_rank, candidate.rhs_rank, candidate.rhs_param_type, right_type_spec) ==
				BinaryOperatorCandidateComparison::Better) {
				is_dominated = true;
				break;
			}
		}
		if (!is_dominated) {
			best_candidate = &candidate;
			++best_candidate_count;
		}
	}
	if (best_candidate_count != 1) {
		return best_candidate_count == 0
			? OperatorOverloadResult::no_match()
			: OperatorOverloadResult::ambiguous();
	}
	return OperatorOverloadResult(best_candidate->member_func, TypeId{}, best_candidate->owner_type_index);
}

inline bool classUsingDeclarationNamesOperator(const ClassUsingDeclaration& declaration, OverloadableOperator operator_kind) {
	const std::string_view name = StringTable::getStringView(declaration.member_name);
	const std::string_view suffix = overloadableOperatorToString(operator_kind);
	return name.size() == 8 + suffix.size() && name.substr(0, 8) == "operator" && name.substr(8) == suffix;
}

inline bool classHasLocalOperatorName(const StructTypeInfo& struct_info, OverloadableOperator operator_kind) {
	for (const StructMemberFunction& member_function : struct_info.member_functions) {
		if (member_function.operator_kind == operator_kind) {
			return true;
		}
	}
	return false;
}

inline bool classHasUsingDeclarationForOperator(const StructTypeInfo& struct_info, OverloadableOperator operator_kind) {
	const StructDeclarationNode* declaration = struct_info.declaration_node;
	if (declaration == nullptr) {
		return false;
	}
	for (const ClassUsingDeclaration& using_declaration : declaration->class_using_declarations()) {
		if (classUsingDeclarationNamesOperator(using_declaration, operator_kind)) {
			return true;
		}
	}
	return false;
}

inline void appendCompatibilityUnaryOperatorBaseTypes(
	const StructTypeInfo& struct_info, OverloadableOperator operator_kind, std::vector<TypeIndex>& pending_types) {
	const StructDeclarationNode* declaration = struct_info.declaration_node;
	if (declaration == nullptr) {
		return;
	}
	for (const ClassUsingDeclaration& using_declaration : declaration->class_using_declarations()) {
		if (!classUsingDeclarationNamesOperator(using_declaration, operator_kind)) {
			continue;
		}
		for (size_t base_index = 0; base_index < struct_info.base_classes.size(); ++base_index) {
			const BaseClassSpecifier& base = struct_info.base_classes[base_index];
			if (base.type_index.is_valid() && classUsingDeclarationTargetsBase(using_declaration, base, base_index)) {
				pending_types.push_back(base.type_index);
			}
		}
	}
}

inline void appendCanonicalUnaryOperatorBaseTypes(
	CanonicalTypeTable& table, const StructTypeInfo& struct_info, OverloadableOperator operator_kind, std::vector<TypeId>& pending_types) {
	const StructDeclarationNode* declaration = struct_info.declaration_node;
	if (declaration == nullptr) {
		return;
	}
	for (const ClassUsingDeclaration& using_declaration : declaration->class_using_declarations()) {
		if (!classUsingDeclarationNamesOperator(using_declaration, operator_kind)) {
			continue;
		}
		for (size_t base_index = 0; base_index < struct_info.base_classes.size(); ++base_index) {
			const BaseClassSpecifier& base = struct_info.base_classes[base_index];
			if (!base.type_index.is_valid() || !classUsingDeclarationTargetsBase(using_declaration, base, base_index)) {
				continue;
			}
			const TypeId base_type =
				tryGetCanonicalOverloadClassTypeId(table, makeBinaryOperatorTypeSpecifier(base.type_index));
			if (base_type && std::find(pending_types.begin(), pending_types.end(), base_type) == pending_types.end()) {
				pending_types.push_back(base_type);
			}
		}
	}
}

inline OperatorOverloadResult findUnaryOperatorOverloadCompatibility(const TypeSpecifierNode& operand_type_spec, OverloadableOperator operator_kind) {
	const TypeIndex root_type_index = operand_type_spec.type_index();
	std::vector<TypeIndex> pending_types;
	if (root_type_index.is_valid()) {
		pending_types.push_back(root_type_index);
	}
	for (size_t pending_index = 0; pending_index < pending_types.size(); ++pending_index) {
		const TypeIndex owner_type_index = pending_types[pending_index];
		if (!owner_type_index.is_valid() || owner_type_index.index() >= getTypeInfoCount()) {
			continue;
		}
		const StructTypeInfo* const struct_info = getTypeInfo(owner_type_index).getStructInfo();
		if (struct_info == nullptr) {
			continue;
		}
		for (const StructMemberFunction& member_func : struct_info->member_functions) {
			if (member_func.operator_kind == operator_kind) {
				return OperatorOverloadResult(&member_func, TypeId{}, owner_type_index.withCategory(TypeCategory::Struct));
			}
		}
		if (classHasUsingDeclarationForOperator(*struct_info, operator_kind)) {
			appendCompatibilityUnaryOperatorBaseTypes(*struct_info, operator_kind, pending_types);
		} else {
			for (const BaseClassSpecifier& base : struct_info->base_classes) {
				if (base.type_index.is_valid()) {
					pending_types.push_back(base.type_index);
				}
			}
		}
	}
	return OperatorOverloadResult::no_overload();
}

// Find an inherited unary member operator using canonical class identity.
inline OperatorOverloadResult findUnaryOperatorOverload(const TypeSpecifierNode& operand_type_spec, OverloadableOperator operator_kind) {
	FrontendContext* const context = FrontendContext::active();
	if (context == nullptr) {
		return findUnaryOperatorOverloadCompatibility(operand_type_spec, operator_kind);
	}
	CanonicalTypeTable& table = context->canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const TypeId root_type = tryGetCanonicalOverloadClassTypeId(table, operand_type_spec);
	if (!root_type) {
		return OperatorOverloadResult::no_overload();
	}
	std::vector<TypeId> pending_types{root_type};
	for (size_t pending_index = 0; pending_index < pending_types.size(); ++pending_index) {
		const TypeId current_type = pending_types[pending_index];
		if (!table.hasClassBaseSchema(current_type)) {
			return OperatorOverloadResult::no_overload();
		}
		const TypeInfo* const type_info = tryFindCanonicalOverloadClassTypeInfo(table, current_type);
		const StructTypeInfo* const struct_info = type_info != nullptr ? type_info->getStructInfo() : nullptr;
		if (struct_info != nullptr && classHasUsingDeclarationForOperator(*struct_info, operator_kind)) {
			appendCanonicalUnaryOperatorBaseTypes(table, *struct_info, operator_kind, pending_types);
		} else if (!appendCanonicalOverloadBaseTypes(table, current_type, pending_types)) {
			return OperatorOverloadResult::no_overload();
		}
		if (type_info == nullptr || struct_info == nullptr) {
			continue;
		}
		tryPublishCanonicalMemberFunctionSignatures(table, current_type, *struct_info);
		if (const std::optional<size_t> schema_index = table.tryFindMemberFunctionByOperator(current_type,
			static_cast<uint8_t>(operator_kind)); schema_index.has_value()) {
			const CanonicalMemberFunction function = table.memberFunctionAt(current_type, *schema_index);
			if (function.ordinal < struct_info->member_functions.size()) {
				return OperatorOverloadResult(&struct_info->member_functions[function.ordinal], current_type, type_info->registeredTypeIndex().
					withCategory(TypeCategory::Struct));
			}
		}
		for (const StructMemberFunction& member_func : struct_info->member_functions) {
			if (member_func.operator_kind == operator_kind) {
				return OperatorOverloadResult(&member_func, current_type, type_info->registeredTypeIndex().withCategory(TypeCategory::Struct));
			}
		}
	}
	return OperatorOverloadResult::no_overload();
}

inline OperatorOverloadResult findUnaryOperatorOverload(TypeIndex operand_type_index, OverloadableOperator operator_kind) {
	return findUnaryOperatorOverload(makeBinaryOperatorTypeSpecifier(operand_type_index), operator_kind);
}

// C++20 [over.match.oper]: member and non-member unary operator candidates form
// one overload set. The operand expression supplies the implicit-object
// conversion for members and the first-parameter conversion for non-members.
inline OperatorOverloadResult findUnaryOperatorOverloadWithFreeFunction(
	const TypeSpecifierNode& operand_type_spec,
	OverloadableOperator operator_kind,
	const SymbolTable& symbol_table) {
	if (operator_kind == OverloadableOperator::None) {
		return OperatorOverloadResult::no_overload();
	}

	struct UnaryOperatorCandidate {
		ConversionRank rank = ConversionRank::NoMatch;
		const StructMemberFunction* member_function = nullptr;
		const FunctionDeclarationNode* free_function = nullptr;
		TypeId owner_type_id{};
		TypeIndex compatibility_owner_type_index{};
	};
	std::vector<UnaryOperatorCandidate> candidates;

	const TypeIndex operand_type_index = operand_type_spec.type_index();
	TypeId operand_type_id{};
	auto gatherCompatibilityMembers = [&]() {
		std::vector<TypeIndex> pending_types;
		if (operand_type_index.is_valid()) {
			pending_types.push_back(operand_type_index);
		}
		for (size_t pending_index = 0; pending_index < pending_types.size(); ++pending_index) {
			const TypeIndex owner_type_index = pending_types[pending_index];
			if (!owner_type_index.is_valid() || owner_type_index.index() >= getTypeInfoCount()) {
				continue;
			}
			const StructTypeInfo* const struct_info = getTypeInfo(owner_type_index).getStructInfo();
			if (struct_info == nullptr) {
				continue;
			}
			for (const StructMemberFunction& member_function : struct_info->member_functions) {
				if (member_function.operator_kind != operator_kind || !member_function.function_decl.is<FunctionDeclarationNode>()) {
					continue;
				}
				const FunctionDeclarationNode& function = member_function.function_decl.as<FunctionDeclarationNode>();
				if (!function.parameter_nodes().empty()) {
					continue;
				}
				const ConversionRank rank = rankImplicitObjectToOperator(operand_type_spec, member_function, operand_type_index, owner_type_index);
				if (rank != ConversionRank::NoMatch) {
					candidates.push_back({rank, &member_function, nullptr, TypeId{}, owner_type_index.withCategory(TypeCategory::Struct)});
				}
			}
			if (classHasUsingDeclarationForOperator(*struct_info, operator_kind)) {
				appendCompatibilityUnaryOperatorBaseTypes(*struct_info, operator_kind, pending_types);
			} else if (!classHasLocalOperatorName(*struct_info, operator_kind)) {
				for (const BaseClassSpecifier& base : struct_info->base_classes) {
					if (base.type_index.is_valid()) {
						pending_types.push_back(base.type_index);
					}
				}
			}
		}
	};
	FrontendContext* const context = FrontendContext::active();
	std::optional<CanonicalTypeTransaction> canonical_transaction;
	if (context == nullptr) {
		gatherCompatibilityMembers();
	} else {
		CanonicalTypeTable& table = context->canonicalTypes();
		canonical_transaction.emplace(table);
		operand_type_id = tryGetCanonicalOverloadClassTypeId(table, operand_type_spec);
		if (operand_type_id) {
			std::vector<TypeId> pending_types{operand_type_id};
			for (size_t pending_index = 0; pending_index < pending_types.size(); ++pending_index) {
				const TypeId owner_type_id = pending_types[pending_index];
				if (!table.hasClassBaseSchema(owner_type_id)) {
					return OperatorOverloadResult::no_overload();
				}
				const TypeInfo* const type_info = tryFindCanonicalOverloadClassTypeInfo(table, owner_type_id);
				const StructTypeInfo* const struct_info = type_info != nullptr ? type_info->getStructInfo() : nullptr;
				const bool has_local_operator = struct_info != nullptr && (classHasLocalOperatorName(*struct_info, operator_kind) ||
					(table.hasMemberFunctionSchema(owner_type_id) &&
						canonicalClassHasLocalOperatorName(table, owner_type_id, operator_kind)));
				if (struct_info != nullptr && classHasUsingDeclarationForOperator(*struct_info, operator_kind)) {
					appendCanonicalUnaryOperatorBaseTypes(table, *struct_info, operator_kind, pending_types);
				} else if (struct_info == nullptr || !has_local_operator) {
					if (!appendCanonicalOverloadBaseTypes(table, owner_type_id, pending_types)) {
						return OperatorOverloadResult::no_overload();
					}
				}
				if (type_info == nullptr || struct_info == nullptr) {
					continue;
				}
				forEachCanonicalMemberFunction(table, owner_type_id, *struct_info,
					[operator_kind](const CanonicalMemberFunction* schema, const StructMemberFunction& member_function) {
						return canonicalMemberFunctionMatchesOperator(schema, member_function, operator_kind);
					},
					[&](const StructMemberFunction& member_function) {
						if (!member_function.function_decl.is<FunctionDeclarationNode>()) {
							return;
						}
						const auto& function = member_function.function_decl.as<FunctionDeclarationNode>();
						if (!function.parameter_nodes().empty()) {
							return;
						}
						const ConversionRank rank = rankImplicitObjectToOperator(operand_type_spec, member_function, operand_type_id, owner_type_id);
						if (rank != ConversionRank::NoMatch) {
							candidates.push_back({rank, &member_function, nullptr, owner_type_id,
								type_info->registeredTypeIndex().withCategory(TypeCategory::Struct)});
						}
					});
			}
		}
	}

	StringBuilder operator_name_builder;
	operator_name_builder.append("operator").append(overloadableOperatorToString(operator_kind));
	const std::array<TypeSpecifierNode, 1> operand_types{operand_type_spec};
	const std::vector<ASTNode> free_candidates = collectFreeOperatorCandidates(operator_name_builder.commit(), operand_types, symbol_table);
	for (const ASTNode& candidate : free_candidates) {
		if (!candidate.is<FunctionDeclarationNode>()) {
			continue;
		}
		const auto& function = candidate.as<FunctionDeclarationNode>();
		const auto& parameters = function.parameter_nodes();
		if (parameters.size() != 1 || !parameters[0].is<DeclarationNode>()) {
			continue;
		}
		const ASTNode& parameter_type_node = parameters[0].as<DeclarationNode>().type_node();
		if (!parameter_type_node.is<TypeSpecifierNode>()) {
			continue;
		}
		const ConversionRank rank = operand_type_id
			? rankBinaryOperatorOperandMatch(operand_type_spec, parameter_type_node.as<TypeSpecifierNode>(), operand_type_id)
			: rankBinaryOperatorOperandMatch(operand_type_spec, parameter_type_node.as<TypeSpecifierNode>(), operand_type_index, nullptr);
		if (rank != ConversionRank::NoMatch) {
			candidates.push_back({rank, nullptr, &function, TypeId{}, TypeIndex{}});
		}
	}

	if (candidates.empty()) {
		return OperatorOverloadResult::no_overload();
	}
	const ConversionRank best_rank = std::ranges::min(candidates, {}, &UnaryOperatorCandidate::rank).rank;
	const UnaryOperatorCandidate* best_candidate = nullptr;
	for (const UnaryOperatorCandidate& candidate : candidates) {
		if (candidate.rank != best_rank) {
			continue;
		}
		if (best_candidate != nullptr) {
			return OperatorOverloadResult::ambiguous();
		}
		best_candidate = &candidate;
	}
	if (best_candidate == nullptr) {
		return OperatorOverloadResult::no_overload();
	}
	return best_candidate->free_function != nullptr ? OperatorOverloadResult(best_candidate->free_function)
		: OperatorOverloadResult(best_candidate->member_function, best_candidate->owner_type_id, best_candidate->compatibility_owner_type_index);
}

// Find binary operator overload in a struct type (member function form)
// For binary operators like operator+, operator-, etc.
// Returns the member function that overloads the given operator, or nullptr if not found
// This handles the member function form: a.operator+(b)
inline OperatorOverloadResult findBinaryOperatorOverload(const TypeSpecifierNode& left_type_spec,
	const TypeSpecifierNode& right_type_spec, OverloadableOperator operator_kind, const ASTNode* right_argument) {
	FrontendContext* const context = FrontendContext::active();
	if (context == nullptr) {
		return findBinaryOperatorOverloadCompatibility(left_type_spec, right_type_spec, operator_kind, right_argument);
	}
	CanonicalTypeTable& table = context->canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	const TypeId left_type_id = tryGetCanonicalOverloadClassTypeId(table, left_type_spec);
	if (!left_type_id) {
		return OperatorOverloadResult::no_overload();
	}

	struct OperatorCandidate {
		ConversionRank lhs_rank;
		ConversionRank rhs_rank;
		const StructMemberFunction* member_func = nullptr;
		const TypeSpecifierNode* rhs_param_type = nullptr;
		TypeId owner_type_id{};
		TypeIndex compatibility_owner_type_index{};
	};
	std::vector<OperatorCandidate> candidates;
	std::vector<TypeId> pending_types{left_type_id};
	for (size_t pending_index = 0; pending_index < pending_types.size(); ++pending_index) {
		const TypeId owner_type_id = pending_types[pending_index];
		if (!table.hasClassBaseSchema(owner_type_id)) {
			return OperatorOverloadResult::no_overload();
		}
		const TypeInfo* const type_info = tryFindCanonicalOverloadClassTypeInfo(table, owner_type_id);
		const StructTypeInfo* const struct_info = type_info != nullptr ? type_info->getStructInfo() : nullptr;
		const bool has_local_operator = struct_info != nullptr && (classHasLocalOperatorName(*struct_info, operator_kind) ||
			(table.hasMemberFunctionSchema(owner_type_id) &&
				canonicalClassHasLocalOperatorName(table, owner_type_id, operator_kind)));
		if (struct_info != nullptr && classHasUsingDeclarationForOperator(*struct_info, operator_kind)) {
			appendCanonicalUnaryOperatorBaseTypes(table, *struct_info, operator_kind, pending_types);
		} else if (struct_info == nullptr || !has_local_operator) {
			if (!appendCanonicalOverloadBaseTypes(table, owner_type_id, pending_types)) {
				return OperatorOverloadResult::no_overload();
			}
		}
		if (type_info == nullptr || struct_info == nullptr) {
			continue;
		}
		forEachCanonicalMemberFunction(table, owner_type_id, *struct_info,
			[operator_kind](const CanonicalMemberFunction* schema, const StructMemberFunction& member_func) {
				return canonicalMemberFunctionMatchesOperator(schema, member_func, operator_kind);
			},
			[&](const StructMemberFunction& member_func) {
				if (!member_func.function_decl.is<FunctionDeclarationNode>()) {
					return;
				}

				const auto& params = member_func.function_decl.as<FunctionDeclarationNode>().parameter_nodes();
				if (params.empty() || !params[0].is<DeclarationNode>()) {
					return;
				}
				if (countMinRequiredArgs(member_func.function_decl.as<FunctionDeclarationNode>()) > 1) {
					return;
				}

				const auto& param_type_node = params[0].as<DeclarationNode>().type_node();
				if (!param_type_node.is<TypeSpecifierNode>()) {
					return;
				}

				ConversionRank lhs_rank = rankImplicitObjectToOperator(left_type_spec, member_func, left_type_id, owner_type_id);
				if (lhs_rank == ConversionRank::NoMatch) {
					return;
				}

				const TypeSpecifierNode& rhs_param_spec = param_type_node.as<TypeSpecifierNode>();
				ConversionRank rhs_rank = rankBinaryOperatorOperandMatch(right_type_spec, rhs_param_spec, owner_type_id, right_argument);
				if (rhs_rank == ConversionRank::NoMatch) {
					return;
				}

				candidates.push_back({lhs_rank, rhs_rank, &member_func, &rhs_param_spec, owner_type_id,
					type_info->registeredTypeIndex().withCategory(TypeCategory::Struct)});
			});
	}

	if (candidates.empty()) {
		return OperatorOverloadResult::no_overload();
	}

	const OperatorCandidate* best_candidate = nullptr;
	size_t best_candidate_count = 0;

	for (size_t i = 0; i < candidates.size(); ++i) {
		const auto& candidate = candidates[i];
		bool is_dominated = false;

		for (size_t j = 0; j < candidates.size(); ++j) {
			if (i == j)
				continue;
			if (compareBinaryOperatorCandidatesWithRefTiebreak(
					candidates[j].lhs_rank,
					candidates[j].rhs_rank,
					candidates[j].rhs_param_type,
					candidate.lhs_rank,
					candidate.rhs_rank,
					candidate.rhs_param_type,
					right_type_spec) == BinaryOperatorCandidateComparison::Better) {
				is_dominated = true;
				break;
			}
		}

		if (!is_dominated) {
			best_candidate = &candidate;
			++best_candidate_count;
		}
	}

	if (best_candidate_count == 0) {
		return OperatorOverloadResult::no_match();
	}

	if (best_candidate_count != 1) {
		return OperatorOverloadResult::ambiguous();
	}

	return OperatorOverloadResult(
		best_candidate->member_func,
		best_candidate->owner_type_id,
		best_candidate->compatibility_owner_type_index);
}

inline OperatorOverloadResult findBinaryOperatorOverload(
	const TypeSpecifierNode& left_type_spec,
	const TypeSpecifierNode& right_type_spec,
	OverloadableOperator operator_kind) {
	return findBinaryOperatorOverload(
		left_type_spec,
		right_type_spec,
		operator_kind,
		nullptr);
}

inline OperatorOverloadResult findBinaryOperatorOverload(
	TypeIndex left_type_index,
	TypeIndex right_type_index,
	OverloadableOperator operator_kind,
	TypeCategory right_type,
	const ASTNode* right_argument) {
	TypeCategory effective_right_type = right_type;
	if (right_type_index.is_valid()) {
		TypeCategory indexed_right_type = resolve_type_alias(right_type_index);
		if (binaryOperatorUsesTypeIndexIdentity(indexed_right_type)) {
			effective_right_type = TypeCategory::Invalid;
		}
	}
	return findBinaryOperatorOverload(
		makeBinaryOperatorTypeSpecifier(left_type_index.withCategory(TypeCategory::Invalid)),
		makeBinaryOperatorTypeSpecifier(right_type_index.withCategory(effective_right_type)),
		operator_kind,
		right_argument);
}

inline OperatorOverloadResult findBinaryOperatorOverload(
	TypeIndex left_type_index,
	TypeIndex right_type_index,
	OverloadableOperator operator_kind,
	TypeCategory right_type) {
	return findBinaryOperatorOverload(
		left_type_index,
		right_type_index,
		operator_kind,
		right_type,
		nullptr);
}

// Find binary operator overload, including free-function operators in the given symbol table.
// Per C++20 [over.match.oper]/2, both member and non-member candidates are collected into
// a single candidate set and ranked together per [over.best.ics] and [over.match.best].
// Member and non-member candidates remain indistinguishable when their conversion
// sequences are equivalent; neither candidate receives a category-based preference.
inline OperatorOverloadResult findBinaryOperatorOverloadWithFreeFunction(const TypeSpecifierNode& left_type_spec,
	const TypeSpecifierNode& right_type_spec, OverloadableOperator operator_kind, const SymbolTable& symbol_table,
	const ASTNode* left_argument, const ASTNode* right_argument) {
	if (operator_kind == OverloadableOperator::None) {
		return OperatorOverloadResult::no_overload();
	}
	FrontendContext* const context = FrontendContext::active();
	TypeId left_type_id{};
	TypeId right_type_id{};
	const TypeIndex left_type_index = left_type_spec.type_index();
	const TypeIndex right_type_index = right_type_spec.type_index();
	std::optional<CanonicalTypeTransaction> canonical_transaction;

	// --- Unified candidate set per C++20 [over.match.oper]/2 ---
	struct OperatorCandidate {
		ConversionRank lhs_rank;
		ConversionRank rhs_rank;
		const StructMemberFunction* member_func = nullptr;
		const FunctionDeclarationNode* free_func = nullptr;
		bool is_free_function = false;
		const TypeSpecifierNode* rhs_param_type = nullptr;
		TypeId owner_type_id{};
		TypeIndex compatibility_owner_type_index{};
	};
	std::vector<OperatorCandidate> candidates;
	auto gatherCompatibilityMembers = [&]() {
		std::vector<TypeIndex> pending_types;
		if (left_type_index.is_valid()) {
			pending_types.push_back(left_type_index);
		}
		for (size_t pending_index = 0; pending_index < pending_types.size(); ++pending_index) {
			const TypeIndex owner_type_index = pending_types[pending_index];
			if (!owner_type_index.is_valid() || owner_type_index.index() >= getTypeInfoCount()) {
				continue;
			}
			const StructTypeInfo* const struct_info = getTypeInfo(owner_type_index).getStructInfo();
			if (struct_info == nullptr) {
				continue;
			}
			for (const StructMemberFunction& member_func : struct_info->member_functions) {
				if (operator_kind == OverloadableOperator::Assign) {
					if (!isAssignOperator(member_func.operator_kind)) {
						continue;
					}
				} else if (member_func.operator_kind != operator_kind) {
					continue;
				}
				if (!member_func.function_decl.is<FunctionDeclarationNode>()) {
					continue;
				}
				const FunctionDeclarationNode& function = member_func.function_decl.as<FunctionDeclarationNode>();
				const auto& params = function.parameter_nodes();
				if (params.empty() || !params[0].is<DeclarationNode>() || countMinRequiredArgs(function) > 1) {
					continue;
				}
				const auto& param_type_node = params[0].as<DeclarationNode>().type_node();
				if (!param_type_node.is<TypeSpecifierNode>()) {
					continue;
				}
				const ConversionRank lhs_rank = rankImplicitObjectToOperator(left_type_spec, member_func, left_type_index, owner_type_index);
				if (lhs_rank == ConversionRank::NoMatch) {
					continue;
				}
				const TypeSpecifierNode& rhs_param_spec = param_type_node.as<TypeSpecifierNode>();
				const ConversionRank rhs_rank = rankBinaryOperatorOperandMatch(right_type_spec, rhs_param_spec, owner_type_index, right_argument);
				if (rhs_rank != ConversionRank::NoMatch) {
					candidates.push_back({lhs_rank, rhs_rank, &member_func, nullptr, false, &rhs_param_spec, TypeId{}, owner_type_index});
				}
			}
			if (classHasUsingDeclarationForOperator(*struct_info, operator_kind)) {
				appendCompatibilityUnaryOperatorBaseTypes(*struct_info, operator_kind, pending_types);
			} else if (!classHasLocalOperatorName(*struct_info, operator_kind)) {
				for (const BaseClassSpecifier& base : struct_info->base_classes) {
					if (base.type_index.is_valid()) {
						pending_types.push_back(base.type_index);
					}
				}
			}
		}
	};
	if (context == nullptr) {
		gatherCompatibilityMembers();
	} else {
		CanonicalTypeTable& table = context->canonicalTypes();
		canonical_transaction.emplace(table);
		left_type_id = tryGetCanonicalOverloadClassTypeId(table, left_type_spec);
		right_type_id = tryGetCanonicalOverloadClassTypeId(table, right_type_spec);
		if (left_type_id) {
			std::vector<TypeId> pending_types{left_type_id};
			for (size_t pending_index = 0; pending_index < pending_types.size(); ++pending_index) {
				const TypeId owner_type_id = pending_types[pending_index];
				if (!table.hasClassBaseSchema(owner_type_id)) {
					return OperatorOverloadResult::no_overload();
				}
				const TypeInfo* const type_info = tryFindCanonicalOverloadClassTypeInfo(table, owner_type_id);
				const StructTypeInfo* const struct_info = type_info != nullptr ? type_info->getStructInfo() : nullptr;
				const bool has_local_operator = struct_info != nullptr && (classHasLocalOperatorName(*struct_info, operator_kind) ||
					(table.hasMemberFunctionSchema(owner_type_id) &&
						canonicalClassHasLocalOperatorName(table, owner_type_id, operator_kind)));
				if (struct_info != nullptr && classHasUsingDeclarationForOperator(*struct_info, operator_kind)) {
					appendCanonicalUnaryOperatorBaseTypes(table, *struct_info, operator_kind, pending_types);
				} else if (struct_info == nullptr || !has_local_operator) {
					if (!appendCanonicalOverloadBaseTypes(table, owner_type_id, pending_types)) {
						return OperatorOverloadResult::no_overload();
					}
				}
				if (type_info == nullptr || struct_info == nullptr) {
					continue;
				}
				forEachCanonicalMemberFunction(table, owner_type_id, *struct_info,
					[operator_kind](const CanonicalMemberFunction* schema, const StructMemberFunction& member_func) {
						return canonicalMemberFunctionMatchesOperator(schema, member_func, operator_kind);
					},
					[&](const StructMemberFunction& member_func) {
						if (!member_func.function_decl.is<FunctionDeclarationNode>()) {
							return;
						}
						const FunctionDeclarationNode& function = member_func.function_decl.as<FunctionDeclarationNode>();
						const auto& params = function.parameter_nodes();
						if (params.empty() || !params[0].is<DeclarationNode>() || countMinRequiredArgs(function) > 1) {
							return;
						}
						const auto& param_type_node = params[0].as<DeclarationNode>().type_node();
						if (!param_type_node.is<TypeSpecifierNode>()) {
							return;
						}
						const ConversionRank lhs_rank = rankImplicitObjectToOperator(left_type_spec, member_func, left_type_id, owner_type_id);
						if (lhs_rank == ConversionRank::NoMatch) {
							return;
						}
						const TypeSpecifierNode& rhs_param_spec = param_type_node.as<TypeSpecifierNode>();
						const ConversionRank rhs_rank = rankBinaryOperatorOperandMatch(right_type_spec, rhs_param_spec, owner_type_id, right_argument);
						if (rhs_rank != ConversionRank::NoMatch) {
							candidates.push_back({lhs_rank, rhs_rank, &member_func, nullptr, false, &rhs_param_spec, owner_type_id,
								type_info->registeredTypeIndex().withCategory(TypeCategory::Struct)});
						}
					});
			}
		}
	}

	StringBuilder op_name_sb;
	op_name_sb.append("operator").append(overloadableOperatorToString(operator_kind));
	const std::array<TypeSpecifierNode, 2> operand_types{left_type_spec, right_type_spec};
	const std::vector<ASTNode> overloads = collectFreeOperatorCandidates(op_name_sb.commit(), operand_types, symbol_table);

	for (const auto& overload : overloads) {
		if (!overload.is<FunctionDeclarationNode>())
			continue;
		const auto& func_decl = overload.as<FunctionDeclarationNode>();
		const auto& params = func_decl.parameter_nodes();
		if (params.size() < 2)
			continue;

		if (!params[0].is<DeclarationNode>())
			continue;
		const auto& p0_type = params[0].as<DeclarationNode>().type_node();
		if (!p0_type.is<TypeSpecifierNode>())
			continue;
		const auto& p0_spec = p0_type.as<TypeSpecifierNode>();

		if (!params[1].is<DeclarationNode>())
			continue;
		const auto& p1_type = params[1].as<DeclarationNode>().type_node();
		if (!p1_type.is<TypeSpecifierNode>())
			continue;
		const auto& p1_spec = p1_type.as<TypeSpecifierNode>();

		const ConversionRank lhs_rank = left_type_id
			? rankBinaryOperatorOperandMatch(left_type_spec, p0_spec, left_type_id, left_argument)
			: rankBinaryOperatorOperandMatch(left_type_spec, p0_spec, left_type_index, left_argument);
		if (lhs_rank == ConversionRank::NoMatch)
			continue;

		const ConversionRank rhs_rank = right_type_id
			? rankBinaryOperatorOperandMatch(right_type_spec, p1_spec, right_type_id, right_argument)
			: rankBinaryOperatorOperandMatch(right_type_spec, p1_spec, right_type_index, right_argument);
		if (rhs_rank == ConversionRank::NoMatch)
			continue;

		candidates.push_back({lhs_rank, rhs_rank, nullptr, &func_decl, true, &p1_spec, TypeId{}, TypeIndex{}});
	}

	// --- 3. Rank all candidates per [over.match.best]/2 ---
	if (candidates.empty()) {
		return OperatorOverloadResult::no_overload();
	}

	const OperatorCandidate* best_candidate = nullptr;
	size_t best_candidate_count = 0;

	for (size_t i = 0; i < candidates.size(); ++i) {
		const auto& candidate = candidates[i];
		bool is_dominated = false;

		for (size_t j = 0; j < candidates.size(); ++j) {
			if (i == j)
				continue;
			if (compareBinaryOperatorCandidatesWithRefTiebreak(
					candidates[j].lhs_rank,
					candidates[j].rhs_rank,
					candidates[j].rhs_param_type,
					candidate.lhs_rank,
					candidate.rhs_rank,
					candidate.rhs_param_type,
					right_type_spec) == BinaryOperatorCandidateComparison::Better) {
				is_dominated = true;
				break;
			}
		}

		if (!is_dominated) {
			best_candidate = &candidate;
			++best_candidate_count;
		}
	}

	if (best_candidate_count == 0) {
		return OperatorOverloadResult::no_match();
	}

	if (best_candidate_count != 1) {
		return OperatorOverloadResult::ambiguous();
	}

	const OperatorCandidate* best = best_candidate;

	// Return the winner
	if (best->is_free_function) {
		return OperatorOverloadResult(best->free_func);
	} else {
		return OperatorOverloadResult(best->member_func, best->owner_type_id, best->compatibility_owner_type_index);
	}
}

inline OperatorOverloadResult findBinaryOperatorOverloadWithFreeFunction(
	const TypeSpecifierNode& left_type_spec,
	const TypeSpecifierNode& right_type_spec,
	OverloadableOperator operator_kind,
	const SymbolTable& symbol_table) {
	return findBinaryOperatorOverloadWithFreeFunction(
		left_type_spec,
		right_type_spec,
		operator_kind,
		symbol_table,
		nullptr,
		nullptr);
}

inline OperatorOverloadResult findBinaryOperatorOverloadWithFreeFunction(
	TypeIndex left_type_index,
	TypeIndex right_type_index,
	OverloadableOperator operator_kind,
	const SymbolTable& symbol_table,
	TypeCategory right_type,
	const ASTNode* left_argument,
	const ASTNode* right_argument) {
	TypeCategory effective_right_type = right_type;
	if (right_type_index.is_valid()) {
		TypeCategory indexed_right_type = resolve_type_alias(right_type_index);
		if (binaryOperatorUsesTypeIndexIdentity(indexed_right_type)) {
			effective_right_type = TypeCategory::Invalid;
		}
	}
	return findBinaryOperatorOverloadWithFreeFunction(
		makeBinaryOperatorTypeSpecifier(left_type_index.withCategory(TypeCategory::Invalid)),
		makeBinaryOperatorTypeSpecifier(right_type_index.withCategory(effective_right_type)),
		operator_kind,
		symbol_table,
		left_argument,
		right_argument);
}

inline OperatorOverloadResult findBinaryOperatorOverloadWithFreeFunction(
	TypeIndex left_type_index,
	TypeIndex right_type_index,
	OverloadableOperator operator_kind,
	const SymbolTable& symbol_table,
	TypeCategory right_type) {
	return findBinaryOperatorOverloadWithFreeFunction(
		left_type_index,
		right_type_index,
		operator_kind,
		symbol_table,
		right_type,
		nullptr,
		nullptr);
}

// ============================================================================
// TypeIndex-based Function Signature Utilities (Phase 3)
// ============================================================================

/**
 * Create a TypeIndexArg from a TypeSpecifierNode
 * 
 * Extracts type information into a compact TypeIndexArg for fast comparison
 * and hashing in function signature caching.
 */
inline FlashCpp::TypeIndexArg makeTypeIndexArgFromSpec(const TypeSpecifierNode& spec) {
	FlashCpp::TypeIndexArg arg;
	arg.type_index = FlashCpp::canonicalizeTemplateIdentityTypeIndex(spec.type_index());
	arg.cv_qualifier = spec.cv_qualifier();
	arg.ref_qualifier = spec.reference_qualifier();
	arg.pointer_depth = static_cast<uint8_t>(std::min(spec.runtime_pointer_depth(), size_t(255)));
	// Include array info - critical for differentiating T[] from T[N] from T
	arg.is_array = spec.is_array();
	arg.pointee_array_declarator = spec.has_pointee_array_declarator();
	arg.has_unsized_outer_array_dimension = spec.has_unsized_outer_array_dimension();
	arg.array_sizes.assign(spec.array_dimensions().begin(), spec.array_dimensions().end());
	if (spec.has_ordered_declarator() && !spec.ordered_declarator_has_legacy_projection()) {
		const std::span<const DeclaratorComponent> components = spec.declarator_components();
		arg.ordered_declarator.assign(components.begin(), components.end());
	}
	return arg;
}

/**
 * Create a FunctionSignatureKey from function name and argument types
 * 
 * This creates a TypeIndex-based key for function lookup caching.
 * The key can be used as a hash map key for O(1) function resolution cache lookups.
 */
inline FlashCpp::FunctionSignatureKey makeFunctionSignatureKey(
	StringHandle function_name,
	std::span<const TypeSpecifierNode> argument_types) {

	FlashCpp::FunctionSignatureKey key(function_name);
	key.param_types.reserve(argument_types.size());

	for (const auto& arg_type : argument_types) {
		key.param_types.push_back(makeTypeIndexArgFromSpec(arg_type));
	}

	return key;
}

/**
 * Global function resolution cache
 * 
 * Caches resolved function overloads keyed by function name + argument signature.
 * This avoids repeated overload resolution for the same function call patterns.
 * 
 * Key: FunctionSignatureKey (function name + TypeIndex-based parameter types)
 * Value: Pointer to the selected function declaration ASTNode (or nullptr if no match)
 */
inline std::unordered_map<FlashCpp::FunctionSignatureKey, OverloadResolutionResult,
						  FlashCpp::FunctionSignatureKeyHash>&
getFunctionResolutionCache() {
	static std::unordered_map<FlashCpp::FunctionSignatureKey, OverloadResolutionResult,
							  FlashCpp::FunctionSignatureKeyHash>
		cache;
	return cache;
}

/**
 * Clear the function resolution cache
 * 
 * Should be called when starting a new compilation unit or when
 * the symbol table changes (e.g., after parsing new declarations).
 */
inline void clearFunctionResolutionCache() {
	getFunctionResolutionCache().clear();
}

/**
 * Resolve overload with caching
 * 
 * First checks the cache for a previous resolution. If not found,
 * performs full overload resolution and caches the result.
 * 
 * @param function_name The function name handle
 * @param overloads Vector of candidate function overloads
 * @param argument_types Vector of argument TypeSpecifierNodes
 * @return OverloadResolutionResult with selected overload or no_match/ambiguous
 */
inline OverloadResolutionResult resolve_overload_cached(
	StringHandle function_name,
	std::span<const ASTNode> overloads,
	std::span<const TypeSpecifierNode> argument_types) {
	// Build signature key for cache lookup
	auto key = makeFunctionSignatureKey(function_name, argument_types);

	// Check cache first
	auto& cache = getFunctionResolutionCache();
	auto it = cache.find(key);
	if (it != cache.end()) {
		// Cache hit - return the cached result directly (preserves ambiguous/no_match/match states)
		return it->second;
	}

	// Cache miss - perform full overload resolution
	auto result = resolve_overload_with_argument_nodes(
		overloads,
		argument_types,
		std::span<const ASTNode>{});

	// Cache the result
	cache[key] = result;

	return result;
}

// Compute a "specificity score" for a function template used in partial ordering.
// Higher score means the template is more constrained / more specialized.
// Rules (additive):
//   +pointer_depth  per parameter  (U* > U)
//   +1 lvalue-ref, +1 rvalue-ref, +1 const  per parameter
//   +2 for concrete (non-bare-template-param) struct/user-defined parameter type
//   +2+N for a template specialisation with N args
// A bare template parameter (e.g. plain 'T') contributes 0 for the type category but
// still adds to the pointer / qualifier score when wrapped (e.g. 'T*' → +1 ptr).
struct CanonicalTemplateTypeBinding {
	uint32_t parameter_index;
	TypeId argument;
	std::optional<size_t> pack_element_index;
};

enum class CanonicalTemplateNonTypeArgumentKind : uint8_t {
	Literal,
	TemplateParameter,
	Unsupported,
};

// ExprId retains a literal's canonical expression identity. A direct function
// template NTTP additionally carries declaration/index identity and its
// canonical integral type; other dependent expression shapes fail closed.
struct CanonicalTemplateNonTypeArgumentPattern {
	ExprId expression;
	CanonicalTemplateNonTypeArgumentKind kind;
	TemplateDeclId parameter_decl;
	uint32_t parameter_index;
	TypeId parameter_type;
};

struct CanonicalTemplateNonTypeArgumentIdentity {
	union { ExprId expression{}; TypeId typed_value; };
	TemplateDeclId parameter_decl;
	uint32_t parameter_index;
	bool is_template_parameter;
	bool is_typed_value = false;
	static CanonicalTemplateNonTypeArgumentIdentity makeValue(TypeId value) {
		CanonicalTemplateNonTypeArgumentIdentity identity{};
		identity.typed_value = value;
		identity.is_typed_value = true;
		return identity;
	}
	friend bool operator==(const CanonicalTemplateNonTypeArgumentIdentity& left, const CanonicalTemplateNonTypeArgumentIdentity& right) {
		return left.is_template_parameter == right.is_template_parameter && left.is_typed_value == right.is_typed_value &&
			left.parameter_decl == right.parameter_decl && left.parameter_index == right.parameter_index &&
			(left.is_typed_value ? left.typed_value == right.typed_value : left.expression == right.expression);
	}
};
static_assert(sizeof(CanonicalTemplateNonTypeArgumentIdentity) == 16);

struct CanonicalTemplateNonTypeBinding {
	uint32_t parameter_index;
	CanonicalTemplateNonTypeArgumentIdentity argument;
};

struct CanonicalFunctionTemplateTypePattern {
	TypeId function_type;
	// The canonical function stores a pack's element type; these indices retain
	// where that element expands and which template parameter it binds.
	std::optional<size_t> function_parameter_pack_position;
	std::optional<uint32_t> template_parameter_pack_index;
	std::vector<CanonicalTemplateNonTypeArgumentPattern> non_type_arguments;
};

enum class CanonicalTemplateDeductionStatus : uint8_t {
	Match,
	Mismatch,
	Unsupported,
};

struct CanonicalTemplateTypeDeduction {
	CanonicalTemplateDeductionStatus status =
		CanonicalTemplateDeductionStatus::Unsupported;
	std::vector<CanonicalTemplateTypeBinding> bindings;
	std::vector<CanonicalTemplateNonTypeBinding> non_type_bindings;
};

// Deduce the function-template parameters in pattern_function from
// argument_function. TemplateParameter TypeIds from every other declaration
// remain rigid identities, which gives each declaration the unique types
// required by [temp.deduct.partial] without manufacturing semantic identities.
inline CanonicalTemplateTypeDeduction deduceCanonicalFunctionTemplateType(
	CanonicalTypeTable& table,
	const CanonicalFunctionTemplateTypePattern& pattern_function,
	const CanonicalFunctionTemplateTypePattern& argument_function,
	TemplateDeclId pattern_template) {
	CanonicalTemplateTypeDeduction result;
	if (!pattern_template || !pattern_function.function_type ||
		!argument_function.function_type ||
		(pattern_function.function_parameter_pack_position.has_value() !=
			pattern_function.template_parameter_pack_index.has_value()) ||
		(argument_function.function_parameter_pack_position.has_value() !=
			argument_function.template_parameter_pack_index.has_value())) {
		return result;
	}
	const CanonicalTypeNode pattern_function_node =
		table.node(pattern_function.function_type);
	const CanonicalTypeNode argument_function_node =
		table.node(argument_function.function_type);
	if (pattern_function_node.kind != CanonicalTypeKind::Function ||
		argument_function_node.kind != CanonicalTypeKind::Function) {
		return result;
	}

	struct TypePair {
		TypeId pattern;
		TypeId argument;
		std::optional<size_t> pack_element_index;
	};
	std::vector<TypePair> pending;
	std::vector<CanonicalTemplateTypeBinding> bindings;
	std::vector<CanonicalTemplateNonTypeBinding> non_type_bindings;
	const auto bind_non_type = [&](uint32_t index, const CanonicalTemplateNonTypeArgumentIdentity& identity) {
		const auto existing = std::ranges::find_if(non_type_bindings,
			[index](const CanonicalTemplateNonTypeBinding& binding) { return binding.parameter_index == index; });
		if (existing == non_type_bindings.end()) {
			non_type_bindings.push_back(CanonicalTemplateNonTypeBinding{index, identity});
			return true;
		}
		return existing->argument == identity;
	};

	auto find_non_type_argument_pattern = [](
		const CanonicalFunctionTemplateTypePattern& function,
		ExprId expression) -> const CanonicalTemplateNonTypeArgumentPattern* {
		const auto found = std::ranges::find_if(
			function.non_type_arguments,
			[expression](const CanonicalTemplateNonTypeArgumentPattern& argument) {
				return argument.expression == expression;
			});
		return found == function.non_type_arguments.end() ? nullptr : &*found;
	};
	auto strip_top_level_parameter_qualifiers = [&](TypeId type) {
		const CanonicalTypeNode node = table.node(type);
		if (node.kind == CanonicalTypeKind::LValueReference ||
			node.kind == CanonicalTypeKind::RValueReference) {
			type = node.child;
		}
		return table.withoutTopLevelQualifiers(type);
	};
	auto collect_function_parameters = [&](TypeId function) {
		std::vector<TypeId> parameters;
		TypeId parameter = table.functionParameters(function);
		while (parameter) {
			parameters.push_back(table.functionParameterType(parameter));
			parameter = table.functionParameterNext(parameter);
		}
		return parameters;
	};
	auto append_function_pairs = [
		&table,
		&pending,
		&collect_function_parameters,
		&strip_top_level_parameter_qualifiers](
			TypeId pattern,
			TypeId argument,
			std::optional<size_t> pattern_pack_position,
			std::optional<size_t> argument_pack_position,
			std::optional<size_t> enclosing_pack_element_index) {
		const CanonicalTypeNode pattern_node = table.node(pattern);
		const CanonicalTypeNode argument_node = table.node(argument);
		if (pattern_node.kind != CanonicalTypeKind::Function ||
			argument_node.kind != CanonicalTypeKind::Function ||
			pattern_node.builtin != argument_node.builtin ||
			pattern_node.qualifiers != argument_node.qualifiers ||
			pattern_node.flags != argument_node.flags ||
			(pattern_node.array_extent >> 32) != (argument_node.array_extent >> 32)) {
			return false;
		}
		pending.push_back(TypePair{
			pattern_node.child, argument_node.child,
			enclosing_pack_element_index});
		const std::vector<TypeId> pattern_parameters =
			collect_function_parameters(pattern);
		const std::vector<TypeId> argument_parameters =
			collect_function_parameters(argument);
		if ((pattern_pack_position.has_value() &&
				(*pattern_pack_position >= pattern_parameters.size() ||
				 *pattern_pack_position + 1 != pattern_parameters.size())) ||
			(argument_pack_position.has_value() &&
				(*argument_pack_position >= argument_parameters.size() ||
				 *argument_pack_position + 1 != argument_parameters.size()))) {
			return false;
		}
		auto append_parameter_pair = [&](size_t pattern_index,
									 size_t argument_index,
									 std::optional<size_t> pack_element_index) {
			pending.push_back(TypePair{
				strip_top_level_parameter_qualifiers(
					pattern_parameters[pattern_index]),
				strip_top_level_parameter_qualifiers(
					argument_parameters[argument_index]),
				pack_element_index});
		};
		if (pattern_pack_position.has_value()) {
			const size_t pattern_pack = *pattern_pack_position;
			if (argument_pack_position.has_value() &&
				*argument_pack_position < pattern_pack) {
				return false;
			}
			if (argument_parameters.size() < pattern_pack) {
				return false;
			}
			for (size_t index = 0; index < pattern_pack; ++index) {
				if (argument_pack_position.has_value() &&
					index >= *argument_pack_position) {
					return false;
				}
				append_parameter_pair(
					index, index, enclosing_pack_element_index);
			}
			for (size_t index = pattern_pack;
				 index < argument_parameters.size();
				 ++index) {
				if (argument_pack_position.has_value() &&
					index > *argument_pack_position) {
					return false;
				}
				append_parameter_pair(
					pattern_pack,
					index,
					index - pattern_pack);
			}
			return true;
		}
		if (argument_pack_position.has_value() ||
			pattern_parameters.size() != argument_parameters.size()) {
			return false;
		}
		for (size_t index = 0; index < pattern_parameters.size(); ++index) {
			append_parameter_pair(
				index, index, enclosing_pack_element_index);
		}
		return true;
	};
	if (!append_function_pairs(
			pattern_function.function_type,
			argument_function.function_type,
			pattern_function.function_parameter_pack_position,
			argument_function.function_parameter_pack_position,
			std::nullopt)) {
		result.status = CanonicalTemplateDeductionStatus::Mismatch;
		return result;
	}

	while (!pending.empty()) {
		const TypePair pair = pending.back();
		pending.pop_back();
		const CanonicalTypeNode pattern = table.node(pair.pattern);
		const CanonicalTypeNode argument = table.node(pair.argument);
		if (pattern.kind == CanonicalTypeKind::TemplateParameter &&
			table.templateParameterDecl(pair.pattern) == pattern_template) {
			const uint32_t parameter_index =
				table.templateParameterIndex(pair.pattern);
			const bool is_template_parameter_pack =
				pattern_function.template_parameter_pack_index.has_value() &&
				parameter_index ==
					*pattern_function.template_parameter_pack_index;
			if (is_template_parameter_pack &&
				!pair.pack_element_index.has_value()) {
				result.status = CanonicalTemplateDeductionStatus::Unsupported;
				return result;
			}
			const std::optional<size_t> binding_pack_element_index =
				is_template_parameter_pack
					? pair.pack_element_index
					: std::nullopt;
			auto existing = std::find_if(
				bindings.begin(), bindings.end(),
				[&](const CanonicalTemplateTypeBinding& binding) {
					return binding.parameter_index == parameter_index &&
						binding.pack_element_index == binding_pack_element_index;
				});
			if (existing == bindings.end()) {
				bindings.push_back(CanonicalTemplateTypeBinding{
					parameter_index, pair.argument,
					binding_pack_element_index});
			} else if (existing->argument != pair.argument) {
				result.status = CanonicalTemplateDeductionStatus::Mismatch;
				return result;
			}
			continue;
		}
		// A pattern whose array bound is not concrete can deduce that bound
		// from a known-bound argument. The bound is carried by a non-type
		// template parameter of the pattern declaration, so the deduced extent
		// is published as a typed non-type binding rather than compared as a
		// literal extent. Other flag differences stay a mismatch.
		const bool deducible_array_bound = pattern.kind == CanonicalTypeKind::Array &&
			!hasCanonicalTypeNodeFlag(pattern.flags, CanonicalTypeNodeFlags::KnownArrayBound) &&
			argument.kind == CanonicalTypeKind::Array &&
			hasCanonicalTypeNodeFlag(argument.flags, CanonicalTypeNodeFlags::KnownArrayBound);
		if (pattern.kind != argument.kind ||
			pattern.builtin != argument.builtin ||
			pattern.qualifiers != argument.qualifiers ||
			(!deducible_array_bound && pattern.flags != argument.flags)) {
			result.status = CanonicalTemplateDeductionStatus::Mismatch;
			return result;
		}
		switch (pattern.kind) {
		case CanonicalTypeKind::Builtin:
			break;
		case CanonicalTypeKind::Qualified:
		case CanonicalTypeKind::Pointer:
		case CanonicalTypeKind::LValueReference:
		case CanonicalTypeKind::RValueReference:
			pending.push_back(TypePair{
				pattern.child, argument.child, pair.pack_element_index});
			break;
		case CanonicalTypeKind::Array:
			if (deducible_array_bound) {
				const auto unbound_pattern = [&non_type_bindings](const CanonicalTemplateNonTypeArgumentPattern& candidate) {
					return candidate.kind == CanonicalTemplateNonTypeArgumentKind::TemplateParameter &&
						std::ranges::find_if(non_type_bindings,
							[&candidate](const CanonicalTemplateNonTypeBinding& binding) {
								return binding.parameter_index == candidate.parameter_index;
							}) == non_type_bindings.end();
				};
				const auto bound_pattern = std::ranges::find_if(pattern_function.non_type_arguments, unbound_pattern);
				if (bound_pattern == pattern_function.non_type_arguments.end() ||
					!bound_pattern->parameter_type ||
					std::ranges::count_if(pattern_function.non_type_arguments, unbound_pattern) != 1) {
					result.status = CanonicalTemplateDeductionStatus::Unsupported;
					return result;
				}
				const TypeId bound_value = table.integralValue(bound_pattern->parameter_type, argument.array_extent);
				if (!bind_non_type(bound_pattern->parameter_index, CanonicalTemplateNonTypeArgumentIdentity::makeValue(bound_value))) {
					result.status = CanonicalTemplateDeductionStatus::Mismatch;
					return result;
				}
			} else if (pattern.array_extent != argument.array_extent) {
				result.status = CanonicalTemplateDeductionStatus::Mismatch;
				return result;
			}
			pending.push_back(TypePair{
				pattern.child, argument.child, pair.pack_element_index});
			break;
		case CanonicalTypeKind::Function:
			if (!append_function_pairs(
					pair.pattern,
					pair.argument,
					std::nullopt,
					std::nullopt,
					pair.pack_element_index)) {
				result.status = CanonicalTemplateDeductionStatus::Mismatch;
				return result;
			}
			break;
		case CanonicalTypeKind::Record:
		case CanonicalTypeKind::Enum:
			if (pattern.array_extent != argument.array_extent) {
				result.status = CanonicalTemplateDeductionStatus::Mismatch;
				return result;
			}
			break;
		case CanonicalTypeKind::MemberObjectPointer:
		case CanonicalTypeKind::MemberFunctionPointer:
			pending.push_back(TypePair{
				table.memberPointerOwner(pair.pattern),
				table.memberPointerOwner(pair.argument),
				pair.pack_element_index});
			pending.push_back(TypePair{
				pattern.child, argument.child, pair.pack_element_index});
			break;
		case CanonicalTypeKind::TemplateParameter:
			if (pattern.array_extent != argument.array_extent) {
				result.status = CanonicalTemplateDeductionStatus::Mismatch;
				return result;
			}
			break;
		case CanonicalTypeKind::TemplateSpecialization:
		case CanonicalTypeKind::AliasTemplateSpecialization: {
			if (pattern.array_extent != argument.array_extent) {
				result.status = CanonicalTemplateDeductionStatus::Mismatch;
				return result;
			}
			TypeId pattern_arg = table.templateSpecializationArguments(pair.pattern);
			TypeId argument_arg = table.templateSpecializationArguments(pair.argument);
			while (pattern_arg || argument_arg) {
				if (!pattern_arg || !argument_arg) {
					result.status = CanonicalTemplateDeductionStatus::Mismatch;
					return result;
				}
				const CanonicalTemplateArgKind pattern_kind =
					table.templateArgumentKind(pattern_arg);
				const CanonicalTemplateArgKind argument_kind =
					table.templateArgumentKind(argument_arg);
				if (pattern_kind == CanonicalTemplateArgKind::Value || argument_kind == CanonicalTemplateArgKind::Value) {
					bool matches = false;
					if (pattern_kind == CanonicalTemplateArgKind::Value && argument_kind == CanonicalTemplateArgKind::Value) {
						matches = table.templateArgumentValue(pattern_arg) == table.templateArgumentValue(argument_arg);
					} else if (pattern_kind == CanonicalTemplateArgKind::NonType && argument_kind == CanonicalTemplateArgKind::Value) {
						const auto* pattern_value = find_non_type_argument_pattern(pattern_function, table.templateArgumentExpr(pattern_arg));
						if (pattern_value == nullptr || pattern_value->kind != CanonicalTemplateNonTypeArgumentKind::TemplateParameter) {
							result.status = CanonicalTemplateDeductionStatus::Unsupported;
							return result;
						}
						const TypeId value = table.templateArgumentValue(argument_arg);
						matches = pattern_value->parameter_type == table.node(value).child &&
							bind_non_type(pattern_value->parameter_index, CanonicalTemplateNonTypeArgumentIdentity::makeValue(value));
					} else if (pattern_kind == CanonicalTemplateArgKind::Value && argument_kind == CanonicalTemplateArgKind::NonType) {
						const auto* argument_value = find_non_type_argument_pattern(argument_function, table.templateArgumentExpr(argument_arg));
						if (argument_value == nullptr || argument_value->kind != CanonicalTemplateNonTypeArgumentKind::TemplateParameter) {
							result.status = CanonicalTemplateDeductionStatus::Unsupported;
							return result;
						}
					}
					if (!matches) {
						result.status = CanonicalTemplateDeductionStatus::Mismatch;
						return result;
					}
					pattern_arg = table.templateArgumentNext(pattern_arg);
					argument_arg = table.templateArgumentNext(argument_arg);
					continue;
				}
				if (pattern_kind != argument_kind) {
					result.status = CanonicalTemplateDeductionStatus::Mismatch;
					return result;
				}
				if (pattern_kind == CanonicalTemplateArgKind::Type) {
					pending.push_back(TypePair{
						table.templateArgumentType(pattern_arg),
						table.templateArgumentType(argument_arg),
						pair.pack_element_index});
				} else if (pattern_kind == CanonicalTemplateArgKind::NonType) {
					const ExprId pattern_expression =
						table.templateArgumentExpr(pattern_arg);
					const ExprId argument_expression =
						table.templateArgumentExpr(argument_arg);
					const CanonicalTemplateNonTypeArgumentPattern* pattern_argument =
						find_non_type_argument_pattern(
							pattern_function,
							pattern_expression);
					const CanonicalTemplateNonTypeArgumentPattern* argument_pattern =
						find_non_type_argument_pattern(
							argument_function,
							argument_expression);
					if (pattern_argument == nullptr || argument_pattern == nullptr) {
						result.status = CanonicalTemplateDeductionStatus::Unsupported;
						return result;
					}
					if (pattern_argument->kind ==
						CanonicalTemplateNonTypeArgumentKind::TemplateParameter) {
						CanonicalTemplateNonTypeArgumentIdentity identity{};
						if (argument_pattern->kind ==
							CanonicalTemplateNonTypeArgumentKind::TemplateParameter) {
							if (pattern_argument->parameter_type !=
								argument_pattern->parameter_type) {
								result.status = CanonicalTemplateDeductionStatus::Unsupported;
								return result;
							}
							identity = CanonicalTemplateNonTypeArgumentIdentity{{ExprId{}}, argument_pattern->parameter_decl,
								argument_pattern->parameter_index, true};
						} else if (argument_pattern->kind ==
							CanonicalTemplateNonTypeArgumentKind::Literal) {
							identity = CanonicalTemplateNonTypeArgumentIdentity{{argument_expression}, TemplateDeclId{}, 0, false};
						} else {
							result.status = CanonicalTemplateDeductionStatus::Unsupported;
							return result;
						}
						if (!bind_non_type(pattern_argument->parameter_index, identity)) {
							result.status = CanonicalTemplateDeductionStatus::Mismatch;
							return result;
						}
					} else if (pattern_argument->kind ==
						CanonicalTemplateNonTypeArgumentKind::Literal) {
						if (argument_pattern->kind ==
							CanonicalTemplateNonTypeArgumentKind::Literal) {
							if (pattern_expression != argument_expression) {
								// ExprId preserves expression identity, not converted
								// NTTP value equality across different literal spellings.
								result.status = CanonicalTemplateDeductionStatus::Unsupported;
								return result;
							}
						} else if (argument_pattern->kind ==
							CanonicalTemplateNonTypeArgumentKind::TemplateParameter) {
							result.status = CanonicalTemplateDeductionStatus::Mismatch;
							return result;
						} else {
							result.status = CanonicalTemplateDeductionStatus::Unsupported;
							return result;
						}
					} else {
						result.status = CanonicalTemplateDeductionStatus::Unsupported;
						return result;
					}
				} else if (pattern_kind == CanonicalTemplateArgKind::Template) {
					if (table.templateArgumentTemplate(pattern_arg) !=
						table.templateArgumentTemplate(argument_arg)) {
						result.status = CanonicalTemplateDeductionStatus::Unsupported;
						return result;
					}
				} else if (
					table.templateArgumentDependentTemplateDecl(pattern_arg) !=
						table.templateArgumentDependentTemplateDecl(argument_arg) ||
					table.templateArgumentDependentTemplateIndex(pattern_arg) !=
						table.templateArgumentDependentTemplateIndex(argument_arg)) {
					result.status = CanonicalTemplateDeductionStatus::Unsupported;
					return result;
				}
				pattern_arg = table.templateArgumentNext(pattern_arg);
				argument_arg = table.templateArgumentNext(argument_arg);
			}
			break;
		}
		case CanonicalTypeKind::NestedRecord:
		case CanonicalTypeKind::DependentName:
		case CanonicalTypeKind::DependentTemplateMember:
		case CanonicalTypeKind::DependentMemberAlias:
		case CanonicalTypeKind::TemplateArg:
		case CanonicalTypeKind::StructuralValue:
		case CanonicalTypeKind::StructuralUnionValue:
		case CanonicalTypeKind::StructuralArrayValue:
		case CanonicalTypeKind::IntegralValue:
		case CanonicalTypeKind::FloatingValue:
		case CanonicalTypeKind::NullPointerValue:
		case CanonicalTypeKind::MemberObjectPointerValue:
		case CanonicalTypeKind::MemberFunctionPointerValue:
		case CanonicalTypeKind::NullptrValue:
		case CanonicalTypeKind::FunctionPointerValue:
		case CanonicalTypeKind::ObjectPointerValue:
		case CanonicalTypeKind::ValueTemplateArg:
		case CanonicalTypeKind::NonTypeTemplateArg:
		case CanonicalTypeKind::TemplateTemplateArg:
		case CanonicalTypeKind::DependentTemplateTemplateArg:
		case CanonicalTypeKind::NameBytes:
			if (pair.pattern != pair.argument) {
				result.status = CanonicalTemplateDeductionStatus::Unsupported;
				return result;
			}
			break;
		case CanonicalTypeKind::FunctionParam:
			result.status = CanonicalTemplateDeductionStatus::Unsupported;
			return result;
		}
	}
	result.status = CanonicalTemplateDeductionStatus::Match;
	result.bindings = std::move(bindings);
	result.non_type_bindings = std::move(non_type_bindings);
	return result;
}

inline CanonicalTemplateTypeDeduction deduceCanonicalFunctionTemplateType(
	CanonicalTypeTable& table,
	TypeId pattern_function,
	TypeId argument_function,
	TemplateDeclId pattern_template) {
	return deduceCanonicalFunctionTemplateType(
		table,
		CanonicalFunctionTemplateTypePattern{
			pattern_function, std::nullopt, std::nullopt, {}},
		CanonicalFunctionTemplateTypePattern{
			argument_function, std::nullopt, std::nullopt, {}},
		pattern_template);
}

enum class CanonicalTemplatePartialOrdering : uint8_t {
	Neither,
	Equivalent,
	FirstMoreSpecialized,
	SecondMoreSpecialized,
	Unsupported,
};

inline CanonicalTemplatePartialOrdering compareCanonicalFunctionTemplateTypes(
	CanonicalTypeTable& table,
	const CanonicalFunctionTemplateTypePattern& first_function,
	TemplateDeclId first_template,
	const CanonicalFunctionTemplateTypePattern& second_function,
	TemplateDeclId second_template) {
	const CanonicalTemplateTypeDeduction second_from_first =
		deduceCanonicalFunctionTemplateType(
			table, second_function, first_function, second_template);
	const CanonicalTemplateTypeDeduction first_from_second =
		deduceCanonicalFunctionTemplateType(
			table, first_function, second_function, first_template);
	if (second_from_first.status == CanonicalTemplateDeductionStatus::Unsupported ||
		first_from_second.status == CanonicalTemplateDeductionStatus::Unsupported) {
		return CanonicalTemplatePartialOrdering::Unsupported;
	}
	const bool first_is_deducible_from_second =
		second_from_first.status == CanonicalTemplateDeductionStatus::Match;
	const bool second_is_deducible_from_first =
		first_from_second.status == CanonicalTemplateDeductionStatus::Match;
	if (first_is_deducible_from_second && !second_is_deducible_from_first) {
		return CanonicalTemplatePartialOrdering::FirstMoreSpecialized;
	}
	if (second_is_deducible_from_first && !first_is_deducible_from_second) {
		return CanonicalTemplatePartialOrdering::SecondMoreSpecialized;
	}
	if (first_is_deducible_from_second && second_is_deducible_from_first) {
		return CanonicalTemplatePartialOrdering::Equivalent;
	}
	return CanonicalTemplatePartialOrdering::Neither;
}

inline CanonicalTemplatePartialOrdering compareCanonicalFunctionTemplateTypes(
	CanonicalTypeTable& table,
	TypeId first_function,
	TemplateDeclId first_template,
	TypeId second_function,
	TemplateDeclId second_template) {
	return compareCanonicalFunctionTemplateTypes(
		table,
		CanonicalFunctionTemplateTypePattern{
			first_function, std::nullopt, std::nullopt, {}},
		first_template,
		CanonicalFunctionTemplateTypePattern{
			second_function, std::nullopt, std::nullopt, {}},
		second_template);
}

// Defined by the canonical import layer in SemanticAnalysis.cpp. The member
// ranking path needs the same import with the template pack index supplied,
// because a function-parameter pack has no canonical element without it.
std::optional<CanonicalFunctionTemplateTypePattern> importCanonicalFunctionTemplateTypePattern(const FunctionDeclarationNode& function_decl,
	const TemplateFunctionDeclarationNode& function_template, TemplateDeclId function_template_decl, std::optional<uint32_t> template_parameter_pack_index);

inline CanonicalTemplatePartialOrdering compareMemberFunctionTemplatePartialOrdering(const TemplateFunctionDeclarationNode& first,
	const TemplateFunctionDeclarationNode& second) {
	if (!first.template_decl_id() || !second.template_decl_id()) {
		return CanonicalTemplatePartialOrdering::Unsupported;
	}
	const FunctionTemplatePackInfo first_pack = functionTemplatePackInfo(first);
	const FunctionTemplatePackInfo second_pack = functionTemplatePackInfo(second);
	if (first_pack.shape == FunctionTemplatePackShape::Unsupported || second_pack.shape == FunctionTemplatePackShape::Unsupported) {
		return CanonicalTemplatePartialOrdering::Unsupported;
	}
	std::optional<uint32_t> first_pack_index;
	std::optional<uint32_t> second_pack_index;
	if (first_pack.shape == FunctionTemplatePackShape::SingleTypePack) {
		first_pack_index = first_pack.type_pack_index;
	}
	if (second_pack.shape == FunctionTemplatePackShape::SingleTypePack) {
		second_pack_index = second_pack.type_pack_index;
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const std::optional<CanonicalFunctionTemplateTypePattern> first_pattern =
		importCanonicalFunctionTemplateTypePattern(first.function_decl_node(), first, first.template_decl_id(), first_pack_index);
	const std::optional<CanonicalFunctionTemplateTypePattern> second_pattern =
		importCanonicalFunctionTemplateTypePattern(second.function_decl_node(), second, second.template_decl_id(), second_pack_index);
	if (!first_pattern.has_value() || !second_pattern.has_value()) {
		return CanonicalTemplatePartialOrdering::Unsupported;
	}
	return compareCanonicalFunctionTemplateTypes(table, *first_pattern, first.template_decl_id(), *second_pattern, second.template_decl_id());
}

inline int templateArgumentSpecificityScore(const TypeInfo::TemplateArgInfo& argument) {
	if (!argument.is_value) {
		return 0;
	}
	// A concrete non-type argument is more specific than a dependent pattern;
	// this orders Cell<1u> ahead of Cell<N> in ordinary overload selection.
	const bool dependent = argument.dependent_name.isValid() || argument.dependent_expr().has_value();
	return dependent ? 0 : 2;
}

inline int computeFunctionTemplateSpecificity(const TemplateFunctionDeclarationNode& template_func) {
	std::unordered_set<StringHandle, StringHash> param_name_handles;
	for (const auto& tp : template_func.template_parameters()) {
		param_name_handles.insert(tp.nameHandle());
	}

	int score = 0;
	for (const auto& p : template_func.function_decl_node().parameter_nodes()) {
		if (!p.is<DeclarationNode>()) {
			continue;
		}
		const TypeSpecifierNode& ts = p.as<DeclarationNode>().type_specifier_node();
		StringHandle tok_handle = ts.token().handle();
		bool is_bare_template_param = tok_handle.isValid() && param_name_handles.count(tok_handle) > 0;

		if (is_struct_type(ts.category()) || ts.category() == TypeCategory::UserDefined) {
			if (!is_bare_template_param) {
				if (const TypeInfo* ti = tryGetTypeInfo(ts.type_index())) {
					if (ti->isTemplateInstantiation()) {
						score += 2 + static_cast<int>(ti->templateArgs().size());
						for (const TypeInfo::TemplateArgInfo& argument : ti->templateArgs()) {
							score += templateArgumentSpecificityScore(argument);
						}
					} else {
						score += 2;
					}
				} else {
					score += 2;
				}
			}
		} else if (ts.category() != TypeCategory::Invalid) {
			score += 1;
		}

		score += static_cast<int>(ts.runtime_pointer_depth());
		if (ts.is_lvalue_reference()) score += 1;
		if (ts.is_rvalue_reference()) score += 1;
		if (ts.is_const()) score += 1;
	}
	return score;
}
