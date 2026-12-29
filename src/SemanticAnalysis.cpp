#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

#include "AggregateInitialization.h"
#include "AstNodeTypes.h"
#include "SemanticAnalysis.h"
#include "MigrationStats.h"
#include "Parser.h"
#include "CompileContext.h"
#include "CompileError.h"
#include "FrontendContext.h"
#include "SymbolTable.h"
#include "AstNodeTypes.h"
#include "AstNodeTypes_Expr.h"
#include "CallNodeHelpers.h"
#include "CanonicalShapeQueries.h"
#include "CanonicalTypeAdapter.h"
#include "CanonicalTypeIdentityShape.h"
#include "OverloadResolution.h"
#include "Log.h"
#include "IrGenerator.h"
#include "ConstExprEvaluator.h"
#include "ReachableStructWalker.h"
#include "StringLiteralTokenUtils.h"
#include "Parser_FunctionTypeHelpers.h"
#include "ParserInternal.h"
#include "ParserTemplateClassShared.h"
#include "NameMangling.h"
#include "MemberFunctionLookupShared.h"
#include "TemplateTypes.h"
#include "TemplateConstraintSubsumption.h"
#include "AstTraversal.h"
#include "CanonicalShapeTelemetry.h"
#include "StructHierarchyWalk.h"
#include "StructInfoSet.h"
#include "TypeVisitSets.h"
#include "TypeSizeQuery.h"

namespace {
SemanticConstructorSelectionDetails detailsFromFact(const SemanticConstructorSelectionFact& fact);

// Point initializer diagnostics at the offending clause, inheriting the first
// nested token for a braced clause. Iterative so deeply nested braces do not
// grow the native frame on the normalization path.
std::optional<Token> newInitializerClauseToken(const ASTNode& clause) {
	const ASTNode* current = &clause;
	for (;;) {
		if (std::optional<Token> token = FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(*current)) {
			return token;
		}
		if (!current->is<InitializerListNode>()) {
			return std::nullopt;
		}
		const std::span<const ASTNode> nested = current->as<InitializerListNode>().initializers();
		if (nested.empty()) {
			return std::nullopt;
		}
		current = &nested.front();
	}
}
} // namespace

std::optional<size_t> tryGetCanonicalObjectSizeBytes(
	const CanonicalTypeTable& canonical_types,
	TypeId type_id) {
	size_t array_count = 1;
	while (type_id) {
		const CanonicalTypeNode node = canonical_types.node(type_id);
		switch (node.kind) {
		case CanonicalTypeKind::Qualified:
		case CanonicalTypeKind::LValueReference:
		case CanonicalTypeKind::RValueReference:
			type_id = node.child;
			break;
		case CanonicalTypeKind::Pointer: {
			const size_t pointer_size = static_cast<size_t>(get_type_size_bits(TypeCategory::FunctionPointer)) / 8;
			if (pointer_size == 0 || array_count > std::numeric_limits<size_t>::max() / pointer_size) {
				return std::nullopt;
			}
			return array_count * pointer_size;
		}
		case CanonicalTypeKind::Array: {
			if (!hasCanonicalTypeNodeFlag(node.flags, CanonicalTypeNodeFlags::KnownArrayBound) ||
				node.array_extent == 0 ||
				node.array_extent > std::numeric_limits<size_t>::max() / array_count) {
				return std::nullopt;
			}
			array_count *= static_cast<size_t>(node.array_extent);
			type_id = node.child;
			break;
		}
		case CanonicalTypeKind::Builtin: {
			const std::optional<TypeCategory> category = canonicalBuiltinToTypeCategory(node.builtin);
			if (!category.has_value()) {
				return std::nullopt;
			}
			const int size_bits = get_type_size_bits(*category);
			if (size_bits <= 0) {
				return std::nullopt;
			}
			const size_t element_size = static_cast<size_t>(size_bits) / 8;
			if (element_size == 0 || array_count > std::numeric_limits<size_t>::max() / element_size) {
				return std::nullopt;
			}
			return array_count * element_size;
		}
		case CanonicalTypeKind::Record: {
			const EntityId entity = canonical_types.recordEntity(type_id);
			if (!canonical_types.hasRecordLayout(entity)) {
				return std::nullopt;
			}
			const size_t element_size = canonical_types.recordLayout(entity).size_bytes;
			if (element_size == 0 || array_count > std::numeric_limits<size_t>::max() / element_size) {
				return std::nullopt;
			}
			return array_count * element_size;
		}
		case CanonicalTypeKind::Enum: {
			const EntityId entity = canonical_types.enumEntity(type_id);
			if (!canonical_types.hasEnumLayout(entity)) {
				return std::nullopt;
			}
			const size_t element_size = canonical_types.enumLayout(entity).size_bytes;
			if (element_size == 0 || array_count > std::numeric_limits<size_t>::max() / element_size) {
				return std::nullopt;
			}
			return array_count * element_size;
		}
		default:
			return std::nullopt;
		}
	}
	return std::nullopt;
}

namespace {

void requireParserSemanticServicesAttachment(const SemanticAnalysis& sema, const char* operation) {
	if (!sema.isParserAttached()) {
		throw InternalError(std::string("ParserSemanticServices::") + operation + " requires an attached parser");
	}
}

// [except.throw]/3: the exception object's type is the operand's static type
// after removing references and top-level cv-qualifiers. An enumerator can lower
// as its underlying integer, so a nominal enum on the syntax type index is the
// authority when canonical import is still unmigrated.
TypeId tryGetPublishedThrowOperandType(const TypeSpecifierNode& operand_type) {
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeImport imported = importCanonicalType(table, operand_type);
	if (imported.status == CanonicalTypeImportStatus::UnmigratedNominal && operand_type.category() == TypeCategory::Enum) {
		const EntityId entity = publishedNominalEntity(operand_type);
		if (entity) {
			imported = {table.enumeration(entity), CanonicalTypeImportStatus::Supported};
		}
	}
	if (imported.status != CanonicalTypeImportStatus::Supported || !imported.type || imported.type.value > table.size()) {
		return {};
	}
	TypeId operand_shape = imported.type;
	const CanonicalTypeKind imported_kind = table.node(operand_shape).kind;
	if (imported_kind == CanonicalTypeKind::LValueReference || imported_kind == CanonicalTypeKind::RValueReference) {
		operand_shape = table.node(operand_shape).child;
	}
	operand_shape = table.withoutTopLevelQualifiers(operand_shape);
	return operand_shape && operand_shape.value <= table.size() ? operand_shape : TypeId{};
}

const FunctionDeclarationNode* getCallTargetFunctionCandidate(const ASTNode& overload);

bool isTemplateDerivedFreeFunctionTarget(const FunctionDeclarationNode* func_decl) {
	return func_decl != nullptr && (func_decl->has_template_body_position() || func_decl->has_template_declaration_position());
}

// [conv.qual]/1 decomposes a type into cv components separated by "pointer
// to", "pointer to member of class C of type", "array of N", and "array of
// unknown bound of" components. [conv.qual]/3 then allows a qualification
// conversion only between similar types (same components, same U), where cv may
// only be added, and an addition below an outermost component requires const on
// every level outside it. The same test decides reference binding because
// [dcl.init.ref]/4 defines reference-compatibility as a pointer-to-referent
// conversion, i.e. this classification with one more pointer level outside.
// This is the qualification-combined-type rule, not the [expr.const.cast]/3
// similarity rule that the constexpr evaluator uses to decide value reuse.
constexpr uint8_t kCastQualificationLevelCapacity = kCanonicalPointerShapeCapacity;

enum class CastQualificationVerdict : uint8_t {
	NotApplicable,
	Valid,
	Invalid,
};

enum class CastQualificationKind : uint8_t {
	// [expr.static.cast]/5 value conversion: the outermost component's own cv
	// is not part of the converted value, so it is not compared.
	Value,
	// [dcl.init.ref]/4 reference binding: "pointer to the referent" adds one
	// outer pointer level, so the referent's own top-level cv is compared.
	Reference,
};

// One [conv.qual]/1 component. A pointer-to-member component keeps its class
// owner and an array component keeps its bound, because [conv.qual]/2 requires
// corresponding components to be the same for the types to be similar.
enum class CastQualificationLevelKind : uint8_t {
	Pointer,
	Array,
	MemberObjectPointer,
	MemberFunctionPointer,
};

struct CastQualificationShape {
	std::array<CVQualifier, kCastQualificationLevelCapacity> levels{};
	std::array<CastQualificationLevelKind, kCastQualificationLevelCapacity> level_kinds{};
	// Array bound (zero for an unknown bound) or the member pointer's owner.
	std::array<uint64_t, kCastQualificationLevelCapacity> level_payloads{};
	uint8_t depth = 0;
	CVQualifier terminal_cv = CVQualifier::None;
	TypeId terminal_type{};
	// An ownerless member pointer keeps its class name as its owner identity;
	// the canonical shape never has one and leaves this invalid.
	StringHandle member_class_name{};
	bool terminal_is_void = false;
};

struct IdentityCastQualificationShape {
	std::array<CVQualifier, kCastQualificationLevelCapacity> levels{};
	std::array<CastQualificationLevelKind, kCastQualificationLevelCapacity> level_kinds{};
	std::array<uint64_t, kCastQualificationLevelCapacity> level_payloads{};
	uint8_t depth = 0;
	CVQualifier terminal_cv = CVQualifier::None;
	// An ownerless member pointer keeps its class name as its owner identity.
	StringHandle member_class_name{};
	FlashCpp::CanonicalTypeIdentityShape identity;
	bool terminal_is_void = false;
};

bool cvQualifierContains(CVQualifier superset, CVQualifier subset) {
	const uint8_t superset_bits = static_cast<uint8_t>(superset);
	const uint8_t subset_bits = static_cast<uint8_t>(subset);
	return (subset_bits & static_cast<uint8_t>(~superset_bits)) == 0;
}

// [conv.qual]/1: "If P_i designates an array, the cv-qualifiers c_{i+1} on the
// element type are also taken as the cv-qualifiers c_i of the array." The
// canonical graph keeps an array's qualifiers on its element, so peel the array
// and qualified wrappers down to the first non-array node.
CVQualifier canonicalArrayElementCv(const CanonicalTypeTable& table, TypeId array_type) {
	CVQualifier cv = CVQualifier::None;
	TypeId type = array_type;
	while (true) {
		const CanonicalTypeNode node = table.node(type);
		if (node.kind == CanonicalTypeKind::Qualified) {
			cv = cv | node.qualifiers;
			type = node.child;
			continue;
		}
		if (node.kind == CanonicalTypeKind::Array) {
			type = node.child;
			continue;
		}
		return cv;
	}
}

std::optional<CastQualificationShape> tryDecomposeCanonicalPointerChain(const CanonicalTypeTable& table, TypeId type) {
	CastQualificationShape shape;
	type = shapeWithoutReference(table, type);
	const auto append_level = [&shape](CastQualificationLevelKind kind, CVQualifier cv, uint64_t payload) {
		if (shape.depth == kCastQualificationLevelCapacity) {
			return false;
		}
		shape.levels[shape.depth] = cv;
		shape.level_kinds[shape.depth] = kind;
		shape.level_payloads[shape.depth] = payload;
		++shape.depth;
		return true;
	};
	while (true) {
		CVQualifier cv = CVQualifier::None;
		CanonicalTypeNode node = table.node(type);
		while (node.kind == CanonicalTypeKind::Qualified) {
			cv = cv | node.qualifiers;
			type = node.child;
			node = table.node(type);
		}
		if (node.kind == CanonicalTypeKind::Pointer || node.kind == CanonicalTypeKind::MemberObjectPointer || node.kind == CanonicalTypeKind::MemberFunctionPointer) {
			const CastQualificationLevelKind kind = node.kind == CanonicalTypeKind::Pointer
				? CastQualificationLevelKind::Pointer
				: node.kind == CanonicalTypeKind::MemberObjectPointer ? CastQualificationLevelKind::MemberObjectPointer
																	 : CastQualificationLevelKind::MemberFunctionPointer;
			// For a member pointer, array_extent carries the class owner identity.
			if (!append_level(kind, cv, node.kind == CanonicalTypeKind::Pointer ? 0 : node.array_extent)) {
				return std::nullopt;
			}
			type = node.child;
			continue;
		}
		if (node.kind == CanonicalTypeKind::Array) {
			const CVQualifier element_cv = cv | canonicalArrayElementCv(table, type);
			while (table.node(type).kind == CanonicalTypeKind::Array) {
				const CanonicalTypeNode array_node = table.node(type);
				if (!append_level(CastQualificationLevelKind::Array, element_cv, array_node.array_extent)) {
					return std::nullopt;
				}
				type = array_node.child;
			}
			// Let the loop read the element's own qualifiers again: the same cv
			// is the qualifier of the component after the array.
			continue;
		}
		if (node.kind != CanonicalTypeKind::Builtin && node.kind != CanonicalTypeKind::Record &&
			node.kind != CanonicalTypeKind::Enum && node.kind != CanonicalTypeKind::TemplateSpecialization &&
			node.kind != CanonicalTypeKind::Function) {
			return std::nullopt;
		}
		// [conv.qual]/5: function types are never cv-qualified, and a callable
		// terminal is compared through its canonical function identity.
		shape.terminal_cv = node.kind == CanonicalTypeKind::Function ? CVQualifier::None : cv;
		shape.terminal_type = type;
		shape.terminal_is_void = node.kind == CanonicalTypeKind::Builtin && node.builtin == CanonicalBuiltinKind::Void;
		return shape;
	}
}

uint64_t memberPointerOwnerKey(const DeclaratorComponent& component) {
	if (const EntityId entity = component.memberOwnerEntity()) {
		return (uint64_t{1} << 63) | static_cast<uint64_t>(entity.value);
	}
	if (const TypeId owner_type = component.memberOwnerType()) {
		return (uint64_t{1} << 62) | static_cast<uint64_t>(owner_type.value);
	}
	return 0;
}

std::optional<IdentityCastQualificationShape> tryDecomposeIdentityPointerChain(const TypeSpecifierNode& type) {
	FlashCpp::CanonicalTypeIdentityShape identity = FlashCpp::buildCanonicalTypeIdentityShape(type);
	size_t first_component = 0;
	while (first_component < identity.components.size() &&
		(identity.components[first_component].kind == DeclaratorComponentKind::LValueReference ||
			identity.components[first_component].kind == DeclaratorComponentKind::RValueReference)) {
		++first_component;
	}
	if (first_component != 0) {
		identity.components.erase(identity.components.begin(), identity.components.begin() + static_cast<std::ptrdiff_t>(first_component));
	}
	if (identity.components.size() > kCastQualificationLevelCapacity || identity.is_pack_expansion || identity.has_concept_constraint) {
		return std::nullopt;
	}
	if (identity.terminal_kind != FlashCpp::CanonicalTypeIdentityTerminalKind::Builtin &&
		identity.terminal_kind != FlashCpp::CanonicalTypeIdentityTerminalKind::Record &&
		identity.terminal_kind != FlashCpp::CanonicalTypeIdentityTerminalKind::Enum &&
		identity.terminal_kind != FlashCpp::CanonicalTypeIdentityTerminalKind::TemplateSpecialization &&
		identity.terminal_kind != FlashCpp::CanonicalTypeIdentityTerminalKind::Callable) {
		return std::nullopt;
	}
	IdentityCastQualificationShape shape;
	shape.terminal_cv = identity.base_cv;
	shape.terminal_is_void = identity.terminal_kind == FlashCpp::CanonicalTypeIdentityTerminalKind::Builtin && identity.terminal_category == TypeCategory::Void;
	shape.member_class_name = identity.has_member_class_name ? identity.member_class_name : StringHandle{};
	// [conv.qual]/1 array qualifiers are the element's, which the identity shape
	// stores on the first non-array component or in base_cv.
	const auto array_element_cv = [&identity](size_t component_index) {
		for (size_t next = component_index + 1; next < identity.components.size(); ++next) {
			const DeclaratorComponentKind kind = identity.components[next].kind;
			if (kind != DeclaratorComponentKind::Array && kind != DeclaratorComponentKind::UnknownBoundArray) {
				return identity.components[next].cv_qualifier;
			}
		}
		return identity.base_cv;
	};
	for (size_t index = 0; index < identity.components.size(); ++index) {
		const DeclaratorComponent& component = identity.components[index];
		CastQualificationLevelKind kind = CastQualificationLevelKind::Pointer;
		CVQualifier cv = component.cv_qualifier;
		uint64_t payload = 0;
		if (component.kind == DeclaratorComponentKind::Function) {
			// The callable identity is the terminal; it has no level of its own.
			if (index + 1 != identity.components.size()) {
				return std::nullopt;
			}
			break;
		}
		switch (component.kind) {
		case DeclaratorComponentKind::Pointer:
			break;
		case DeclaratorComponentKind::Array:
		case DeclaratorComponentKind::UnknownBoundArray:
			kind = CastQualificationLevelKind::Array;
			cv = array_element_cv(index);
			payload = component.kind == DeclaratorComponentKind::Array ? component.payload : 0;
			break;
		case DeclaratorComponentKind::MemberObjectPointer:
		case DeclaratorComponentKind::MemberFunctionPointer:
			kind = component.kind == DeclaratorComponentKind::MemberObjectPointer
				? CastQualificationLevelKind::MemberObjectPointer
				: CastQualificationLevelKind::MemberFunctionPointer;
			payload = memberPointerOwnerKey(component);
			break;
		default:
			return std::nullopt;
		}
		if (shape.depth == kCastQualificationLevelCapacity) {
			return std::nullopt;
		}
		shape.levels[shape.depth] = cv;
		shape.level_kinds[shape.depth] = kind;
		shape.level_payloads[shape.depth] = payload;
		++shape.depth;
	}
	shape.identity = std::move(identity);
	return shape;
}

template <typename Shape> bool castQualificationShapesAreSimilar(const Shape& source, const Shape& target) {
	if (source.member_class_name.isValid() != target.member_class_name.isValid()) {
		return false;
	}
	if (source.member_class_name.isValid() && source.member_class_name != target.member_class_name) {
		return false;
	}
	for (uint8_t level = 0; level < source.depth; ++level) {
		if (source.level_kinds[level] != target.level_kinds[level]) {
			return false;
		}
		if (source.level_kinds[level] == CastQualificationLevelKind::Array) {
			// [conv.qual]/2: "array of N" and "array of unknown bound of" are
			// similar, two different known bounds are not.
			const uint64_t source_bound = source.level_payloads[level];
			const uint64_t target_bound = target.level_payloads[level];
			if (source_bound != target_bound && source_bound != 0 && target_bound != 0) {
				return false;
			}
			continue;
		}
		if (source.level_kinds[level] != CastQualificationLevelKind::Pointer && source.level_payloads[level] != target.level_payloads[level]) {
			return false;
		}
	}
	return true;
}

template <typename Shape> CastQualificationVerdict classifyCastQualificationConversion(const Shape& source, const Shape& target, CastQualificationKind kind) {
	const uint8_t first_compared_level = kind == CastQualificationKind::Reference ? 0 : 1;
	if (kind == CastQualificationKind::Value && (source.depth == 0 || target.depth == 0)) {
		return CastQualificationVerdict::NotApplicable;
	}
	if (source.depth != target.depth) {
		if (kind == CastQualificationKind::Reference) {
			return CastQualificationVerdict::NotApplicable;
		}
		// A qualification conversion keeps the same components. A pointer-to-void
		// target is the separate [conv.ptr] conversion and accepts a source
		// pointer at any depth.
		return target.depth == 1 && target.terminal_is_void ? CastQualificationVerdict::NotApplicable : CastQualificationVerdict::Invalid;
	}
	if (!castQualificationShapesAreSimilar(source, target)) {
		return CastQualificationVerdict::NotApplicable;
	}
	std::array<CVQualifier, kCastQualificationLevelCapacity> combined = target.levels;
	for (uint8_t level = first_compared_level; level < target.depth; ++level) {
		// [conv.qual]/3.2: the combined type keeps an unknown bound whenever
		// either side has one, so an unknown-bound source can never combine into
		// a known-bound target.
		if (source.level_kinds[level] == CastQualificationLevelKind::Array && source.level_payloads[level] == 0 && target.level_payloads[level] != 0) {
			return CastQualificationVerdict::Invalid;
		}
		if (!cvQualifierContains(target.levels[level], source.levels[level])) {
			return CastQualificationVerdict::Invalid;
		}
		if (target.levels[level] != source.levels[level]) {
			// The combined type gains const on every level between the added cv
			// and the outermost compared component, so the target must spell that
			// const too.
			for (uint8_t outer = first_compared_level; outer < level; ++outer) {
				combined[outer] = combined[outer] | CVQualifier::Const;
			}
		}
	}
	if (!cvQualifierContains(target.terminal_cv, source.terminal_cv)) {
		return CastQualificationVerdict::Invalid;
	}
	if (target.terminal_cv != source.terminal_cv) {
		for (uint8_t outer = first_compared_level; outer < target.depth; ++outer) {
			combined[outer] = combined[outer] | CVQualifier::Const;
		}
	}
	for (uint8_t level = first_compared_level; level < target.depth; ++level) {
		if (combined[level] != target.levels[level]) {
			return CastQualificationVerdict::Invalid;
		}
	}
	return CastQualificationVerdict::Valid;
}

bool canonicalIdentityTerminalsEqual(FlashCpp::CanonicalTypeIdentityShape left, FlashCpp::CanonicalTypeIdentityShape right) {
	left.components.clear();
	right.components.clear();
	left.base_cv = CVQualifier::None;
	right.base_cv = CVQualifier::None;
	return FlashCpp::canonicalTypeIdentityShapesEqual(left, right);
}

bool isCanonicalArrayOrPointer(
	const CanonicalTypeTable& canonical_types,
	TypeId type_id) {
	while (type_id) {
		const CanonicalTypeNode node = canonical_types.node(type_id);
		if (node.kind == CanonicalTypeKind::Qualified ||
			node.kind == CanonicalTypeKind::LValueReference ||
			node.kind == CanonicalTypeKind::RValueReference) {
			type_id = node.child;
			continue;
		}
		return node.kind == CanonicalTypeKind::Array ||
			node.kind == CanonicalTypeKind::Pointer;
	}
	return false;
}

bool isCanonicalSubscriptIndex(
	const CanonicalTypeTable& canonical_types,
	const CanonicalTypeDesc& desc) {
	return !isCanonicalArrayOrPointer(canonical_types, desc.structural_type_id) &&
		desc.pointer_levels.empty() &&
		desc.array_dimensions.empty() &&
		(isIntegralType(desc.category()) || desc.category() == TypeCategory::Enum);
}

bool isFunctionCandidateViableForArgCount(const FunctionDeclarationNode& candidate, size_t argument_count) {
	const size_t min_required = countMinRequiredArgs(candidate);
	const size_t max_accepted = candidate.is_variadic()
		? std::numeric_limits<size_t>::max()
		: candidate.parameter_nodes().size();
	return argument_count >= min_required && argument_count <= max_accepted;
}

bool isCanonicalObjectConstQualified(const CanonicalTypeDesc& type) {
	if (type.structural_type_id) {
		return hasCVQualifier(canonicalTopObjectCv(requireFrontendContext().canonicalTypes(), type.structural_type_id), CVQualifier::Const);
	}
	if (!type.pointer_levels.empty()) {
		return hasCVQualifier(
			type.pointer_levels.back().cv_qualifier,
			CVQualifier::Const);
	}
	return hasCVQualifier(type.base_cv, CVQualifier::Const);
}

template <typename OverloadContainer>
void appendUniqueOverload(OverloadContainer& target, const ASTNode& candidate) {
	if (std::ranges::none_of(target, [&](const ASTNode& existing) {
		return existing.raw_pointer() == candidate.raw_pointer();
	})) {
		target.push_back(candidate);
	}
}

template <typename OverloadContainer>
void appendUniqueOverloads(OverloadContainer& target, std::span<const ASTNode> source) {
	for (const ASTNode& candidate : source) {
		appendUniqueOverload(target, candidate);
	}
}

bool sameOverloadSet(std::span<const ASTNode> lhs, std::span<const ASTNode> rhs) {
	auto rawPointer = [](const ASTNode& node) { return node.raw_pointer(); };
	return std::ranges::equal(
		lhs,
		rhs,
		{},
		rawPointer,
		rawPointer);
}

template <typename OverloadContainer>
void partitionMemberOverloadsByReceiverConstness(
	std::span<const ASTNode> member_overloads,
	bool receiver_is_const,
	OverloadContainer& preferred_member_overloads,
	OverloadContainer& compatible_member_overloads) {
	preferred_member_overloads.clear();
	compatible_member_overloads.clear();
	preferred_member_overloads.reserve(member_overloads.size());
	compatible_member_overloads.reserve(member_overloads.size());

	for (const ASTNode& candidate_node : member_overloads) {
		const FunctionDeclarationNode* candidate =
			getCallTargetFunctionCandidate(candidate_node);
		if (candidate == nullptr) {
			continue;
		}
		if (candidate->is_static()) {
			appendUniqueOverload(preferred_member_overloads, candidate_node);
			appendUniqueOverload(compatible_member_overloads, candidate_node);
			continue;
		}
		if (receiver_is_const) {
			if (!candidate->is_const_member_function()) {
				continue;
			}
			appendUniqueOverload(preferred_member_overloads, candidate_node);
			appendUniqueOverload(compatible_member_overloads, candidate_node);
			continue;
		}
		appendUniqueOverload(compatible_member_overloads, candidate_node);
		if (!candidate->is_const_member_function()) {
			appendUniqueOverload(preferred_member_overloads, candidate_node);
		}
	}
}

const FunctionDeclarationNode* tryResolveUniqueOverloadByArgTypes(
	std::span<const ASTNode> overload_set,
	std::span<const TypeSpecifierNode> arg_types,
	bool* is_ambiguous_out = nullptr) {
	if (is_ambiguous_out != nullptr) {
		*is_ambiguous_out = false;
	}
	if (overload_set.empty()) {
		return nullptr;
	}

	const OverloadResolutionResult result =
		resolve_overload_with_argument_nodes(overload_set, arg_types, std::span<const ASTNode>{});
	if (result.is_ambiguous) {
		if (is_ambiguous_out != nullptr) {
			*is_ambiguous_out = true;
		}
		return nullptr;
	}
	if (!result.has_match || result.selected_overload == nullptr) {
		return nullptr;
	}
	return getCallTargetFunctionCandidate(*result.selected_overload);
}

struct MemberOverloadResolutionByArgTypesResult {
	const FunctionDeclarationNode* function = nullptr;
	bool ambiguous = false;
};

inline MemberOverloadResolutionByArgTypesResult resolveConstAwareMemberOverloadByArgTypes(SemanticAnalysis& sema,
	std::span<const ASTNode> preferred_overloads, std::span<const ASTNode> compatible_overloads, const TypeSpecifierNode& receiver_type,
	std::span<const TypeSpecifierNode> arg_types, const ChunkedVector<ASTNode>& arguments) {
	MemberOverloadResolutionByArgTypesResult result;
	const auto conversion = [&sema](const TypeSpecifierNode& arg, const TypeSpecifierNode& param, const ASTNode* node) {
		return sema.buildCallArgumentConversion(arg, param, node);
	};
	const auto preferred_result = resolve_member_overload_with_argument_nodes_using_conversion(preferred_overloads, receiver_type,
		arg_types, arguments, conversion);
	if (preferred_result.has_match && preferred_result.selected_overload != nullptr) {
		result.function = getCallTargetFunctionCandidate(*preferred_result.selected_overload);
		return result;
	}
	if (preferred_result.is_ambiguous) {
		result.ambiguous = true;
		return result;
	}
	if (!sameOverloadSet(preferred_overloads, compatible_overloads)) {
		const auto compatible_result = resolve_member_overload_with_argument_nodes_using_conversion(compatible_overloads, receiver_type,
			arg_types, arguments, conversion);
		if (compatible_result.has_match && compatible_result.selected_overload != nullptr) {
			result.function = getCallTargetFunctionCandidate(*compatible_result.selected_overload);
		}
		result.ambiguous = compatible_result.is_ambiguous;
	}
	return result;
}

const DeclarationNode& requireCallDeclaration(const CallInfo& call_info, const char* operation) {
	if (call_info.declaration == nullptr) {
		throw InternalError(std::string(operation) + " received null callee declaration");
	}
	return *call_info.declaration;
}

} // namespace

namespace {

void applyDeclarationArrayBoundsToTypeSpecWithContext(const DeclarationNode& decl, TypeSpecifierNode& type_spec, ConstExpr::EvaluationContext& eval_ctx) {
	if (!decl.is_array()) {
		return;
	}
	// C++20 [dcl.ptr]/1: pointer-to-array declarators carry their bounds on
	// the pointee. Store them without turning the declared entity into an
	// array object.
	if (type_spec.has_pointee_array_declarator()) {
		if (!type_spec.array_dimensions().empty()) {
			return;
		}
		std::vector<size_t> pointee_dimensions;
		pointee_dimensions.reserve(decl.array_dimension_count());
		for (const auto& dim_expr : decl.array_dimensions()) {
			auto eval_result = ConstExpr::Evaluator::evaluate(dim_expr, eval_ctx);
			if (!eval_result.success() || eval_result.as_int() <= 0) {
				return;
			}
			pointee_dimensions.push_back(static_cast<size_t>(eval_result.as_int()));
		}
		if (!pointee_dimensions.empty()) {
			type_spec.set_pointee_array_dimensions(pointee_dimensions);
		}
		return;
	}
	if (type_spec.is_array()) {
		return;
	}

	std::vector<size_t> resolved_dimensions;
	resolved_dimensions.reserve(decl.array_dimension_count());
	for (const auto& dim_expr : decl.array_dimensions()) {
		auto eval_result = ConstExpr::Evaluator::evaluate(dim_expr, eval_ctx);
		if (!eval_result.success() || eval_result.as_int() <= 0) {
			return;
		}
		resolved_dimensions.push_back(static_cast<size_t>(eval_result.as_int()));
	}

	if (decl.is_unsized_array()) {
		// [dcl.array]/1: keep the omitted outer bound on the declared type so
		// sizeof and requirement checks see Array(unknown, known...). An array
		// whose bound was already supplied (an explicit or inferred outer
		// extent on the type specifier) returned above.
		type_spec.set_array_dimensions(resolved_dimensions);
		if (resolved_dimensions.empty()) {
			type_spec.set_array(true);
		}
		type_spec.set_unsized_outer_array_dimension(true);
		return;
	}

	if (!resolved_dimensions.empty()) {
		type_spec.set_array_dimensions(resolved_dimensions);
	}
}

} // namespace

void applyDeclarationArrayBoundsToTypeSpec(const DeclarationNode& decl, TypeSpecifierNode& type_spec, ConstExpr::EvaluationContext& eval_ctx) {
	applyDeclarationArrayBoundsToTypeSpecWithContext(decl, type_spec, eval_ctx);
}

void applyDeclarationArrayBoundsToTypeSpec(const DeclarationNode& decl, TypeSpecifierNode& type_spec, SemanticAnalysis& sema) {
	if (decl.is_array() && type_spec.has_pointee_array_declarator()) {
		if (FrontendContext* active = FrontendContext::active()) {
			noteCanonicalShapeImport(active->canonicalTypes(), type_spec, CanonicalShapeSite::SemanticAnalysis_ArrayExtent);
		}
	}
	ConstExpr::EvaluationContext eval_ctx(gSymbolTable, sema);
	applyDeclarationArrayBoundsToTypeSpecWithContext(decl, type_spec, eval_ctx);
}

void applyDeclarationArrayBoundsToTypeSpec(const DeclarationNode& decl, TypeSpecifierNode& type_spec, Parser& parser) {
	ConstExpr::EvaluationContext eval_ctx(gSymbolTable, parser);
	applyDeclarationArrayBoundsToTypeSpecWithContext(decl, type_spec, eval_ctx);
}

namespace {
constexpr std::string_view kTemplatePatternStructMarker = "$pattern";
constexpr std::string_view kAnonymousNamespaceContext = "<anonymous namespace>";

CanonicalTypeNode nodeUnderQualifiersAndReferences(CanonicalTypeTable& table, TypeId type_id);

// Placeholder return-type finalization requires every return statement in the
// body to deduce to the same full type identity, including cv/reference and
// pointer qualifiers. This prevents plain `auto` and `decltype(auto)` from
// accidentally merging distinct return categories during semantic rewriting.
bool placeholderReturnTypesMatch(const TypeSpecifierNode& lhs, const TypeSpecifierNode& rhs) {
	if (lhs.type() != rhs.type() ||
		lhs.type_index() != rhs.type_index() ||
		lhs.cv_qualifier() != rhs.cv_qualifier() ||
		lhs.reference_qualifier() != rhs.reference_qualifier() ||
		!lhs.has_same_pointer_shape(rhs) ||
		!lhs.has_same_ordered_declarator(rhs) ||
		!std::ranges::equal(lhs.array_dimensions(), rhs.array_dimensions())) {
		return false;
	}

	return true;
}

ConstExpr::EvaluationContext makePlaceholderReturnEvalContext(SemanticAnalysis& sema, SymbolTable& symbols,
	std::unordered_map<std::string_view, ConstExpr::EvalResult>* constexpr_locals) {
	ConstExpr::EvaluationContext eval_ctx(symbols, sema);
	eval_ctx.local_bindings = constexpr_locals;
	return eval_ctx;
}

// C++17 [stmt.if]/4: the discarded if constexpr branch is not instantiated.
// Auto return deduction therefore considers only the taken branch once the
// condition is a converted constant expression of type bool.
std::optional<bool> tryEvaluateIfConstexprCondition(
	const IfStatementNode& stmt,
	ConstExpr::EvaluationContext& eval_ctx) {
	if (!stmt.is_constexpr()) {
		return std::nullopt;
	}
	ConstExpr::EvalResult cond_result = ConstExpr::Evaluator::evaluate(stmt.get_condition(), eval_ctx);
	if (!cond_result.success()) {
		FLASH_LOG(General, Debug, "SemanticAnalysis: if constexpr condition eval failed: ",
				  cond_result.error_message);
		return std::nullopt;
	}
	return cond_result.as_bool();
}

// Mark the lazily-registered member that matches the preferred constness, falling back to the
// opposite const variant when the resolver returned pattern-owned qualifiers. Returns whether a
// concrete lazy entry was found and marked ODR-used.
bool markLazyMemberOdrUsedForMatchingConstness(
	LazyMemberInstantiationRegistry& lazy_registry,
	StringHandle owner_name,
	const FunctionDeclarationNode& resolved_decl) {
	LazyMemberKey member_key = LazyMemberKey::exact(owner_name, resolved_decl);
	if (lazy_registry.needsInstantiation(member_key)) {
		lazy_registry.markOdrUsed(member_key);
		return true;
	}

	LazyMemberKey opposite_const_key = LazyMemberKey::exact(
		owner_name,
		resolved_decl.decl_node().identifier_token().handle(),
		!resolved_decl.is_const_member_function());
	if (lazy_registry.needsInstantiation(opposite_const_key)) {
		lazy_registry.markOdrUsed(opposite_const_key);
		return true;
	}

	return false;
}

// Walk the receiver type and its bases looking for the instantiated owner that
// should hold a lazily-registered member body selected by sema. If sema resolved
// a pattern/base declaration, `resolved_parent_name` lets us match the concrete
// instantiation that owns that member before marking it ODR-used.
bool markLazyReceiverMemberOdrUsed(
	const TypeInfo* receiver_type_info,
	std::string_view resolved_parent_name,
	const FunctionDeclarationNode& resolved_decl) {
	if (!receiver_type_info || !receiver_type_info->isStruct()) {
		return false;
	}

	auto& lazy_registry = LazyMemberInstantiationRegistry::getInstance();
	StringHandle resolved_parent_handle = resolved_parent_name.empty()
		? StringHandle()
		: StringTable::getOrInternStringHandle(resolved_parent_name);
	auto owner_matches_resolved_parent = [&](StringHandle candidate_name) -> bool {
		// Some sema paths resolve the member without preserving a concrete parent
		// name. In that case we intentionally accept any instantiated owner in the
		// receiver hierarchy and let the lazy registry decide whether that owner
		// actually has a matching member entry to mark ODR-used.
		if (!resolved_parent_handle.isValid()) {
			return true;
		}
		if (candidate_name == resolved_parent_handle) {
			return true;
		}
		auto pattern_opt = gTemplateRegistry.get_instantiation_pattern(candidate_name);
		return pattern_opt.has_value() && pattern_opt.value() == resolved_parent_handle;
	};

	auto try_mark = [&](const TypeInfo* type_info) -> bool {
		if (!type_info || !type_info->isStruct()) {
			return false;
		}
		StringHandle candidate_name = type_info->name();
		if (!candidate_name.isValid()) {
			return false;
		}
		if (resolved_parent_handle.isValid()) {
			if (!owner_matches_resolved_parent(candidate_name)) {
				return false;
			}
		} else if (!type_info->isTemplateInstantiation()) {
			return false;
		}
		return markLazyMemberOdrUsedForMatchingConstness(
			lazy_registry,
			candidate_name,
			resolved_decl);
	};

	if (try_mark(receiver_type_info)) {
		return true;
	}

	std::unordered_set<const StructTypeInfo*> visited;
	auto search_bases = [&](const TypeInfo* type_info, const auto& self) -> bool {
		const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr;
		if (!struct_info || !visited.insert(struct_info).second) {
			return false;
		}
		for (const auto& base_spec : struct_info->base_classes) {
			const TypeInfo* base_type_info = tryGetTypeInfo(base_spec.type_index);
			if (try_mark(base_type_info) || self(base_type_info, self)) {
				return true;
			}
		}
		return false;
	};
	return search_bases(receiver_type_info, search_bases);
}

ASTNode resolveRangedForLoopDeclNode(const VariableDeclarationNode& original_var_decl, const TypeSpecifierNode& deduced_type) {
	const DeclarationNode& original_decl = original_var_decl.declaration();
	const TypeSpecifierNode& placeholder_type = original_decl.type_specifier_node();
	if (!isPlaceholderAutoType(placeholder_type.type())) {
		return original_var_decl.declaration_node();
	}

	TypeSpecifierNode resolved_type = applyPlaceholderDeclaratorDeduction(
		placeholder_type.type(),
		placeholder_type,
		deduced_type,
		PlaceholderArrayDeduction::PreserveArray);

	DeclarationNode& resolved_decl = gChunkedAnyStorage.emplace_back<DeclarationNode>(original_decl);
	resolved_decl.set_type_node(resolved_type);
	return ASTNode::emplace_node<DeclarationNode>(resolved_decl);
}

const FunctionDeclarationNode* getRangeIteratorDereferenceFunctionForSema(const TypeSpecifierNode& iterator_type, bool prefer_const) {
	const TypeInfo* iterator_type_info = tryGetTypeInfo(iterator_type.type_index());
	if (!iterator_type_info) {
		return nullptr;
	}

	const StructTypeInfo* struct_info = iterator_type_info->getStructInfo();
	if (!struct_info) {
		return nullptr;
	}

	const FunctionDeclarationNode* result = nullptr;
	// Bases resolve through tryGetStructTypeInfo (alias-resolving), so the walker
	// takes manual edges; pushing them in reverse preserves declaration pre-order.
	const StructWalkOptions options{StructWalkFlags::ManualChildEdges, StructWalkOrder::DeclarationPreOrder};
	walkStructSubobjects(struct_info, options, [&](const StructTypeInfo& current_struct, StructWalkQueue& queue) {
		const FunctionDeclarationNode* fallback = nullptr;
		bool has_local_dereference = false;
		for (const auto& member_func : current_struct.member_functions) {
			if (member_func.operator_kind != OverloadableOperator::Multiply ||
				!member_func.function_decl.is<FunctionDeclarationNode>()) {
				continue;
			}

			const auto& func = member_func.function_decl.as<FunctionDeclarationNode>();
			if (!func.parameter_nodes().empty()) {
				continue;
			}

			has_local_dereference = true;
			if (prefer_const && member_func.is_const()) {
				result = &func;
				return StructWalkAction::Stop;
			}
			if (!prefer_const && !member_func.is_const()) {
				result = &func;
				return StructWalkAction::Stop;
			}
			if (!fallback) {
				fallback = &func;
			}
		}

		if (has_local_dereference) {
			result = fallback;
			return StructWalkAction::Stop;
		}

		for (auto base_it = current_struct.base_classes.rbegin(); base_it != current_struct.base_classes.rend(); ++base_it) {
			if (const StructTypeInfo* base_struct_info = tryGetStructTypeInfo(base_it->type_index)) {
				queue.enqueue(base_struct_info, StructWalkEdge::Base);
			}
		}

		return StructWalkAction::Continue;
	});

	return result;
}

const ConstructorDeclarationNode* resolveUniqueArityConstructor(const StructTypeInfo& struct_info, size_t argument_count) {
	auto arity_resolution = resolve_constructor_overload_arity(struct_info, argument_count, true);
	if (!arity_resolution.is_ambiguous) {
		return arity_resolution.selected_overload;
	}
	return nullptr;
}

void setMaterializedTypeSpecifierSize(TypeSpecifierNode& type_node) {
	int size_bits = 0;
	if (type_node.reference_qualifier() != ReferenceQualifier::None ||
		type_node.runtime_pointer_depth() > 0) {
		size_bits = 64;
	} else if (type_node.category() == TypeCategory::Invalid) {
		size_bits = 0;
	} else {
		size_bits = getTypeSpecSizeBits(type_node);
	}
	type_node.set_size_in_bits(size_bits);
}

TypeSpecifierNode materializeTypeSpecifier(const CanonicalTypeDesc& desc) {
	TypeSpecifierNode type_node(desc.type_index.withCategory(desc.category()), 0, Token{}, CVQualifier::None, ReferenceQualifier::None);
	type_node.set_cv_qualifier(desc.base_cv);
	// Published shape is authoritative at this compatibility boundary, including
	// projectable pointer/array descriptors whose flat fields are retained for
	// semantic writers that have not migrated yet.
	if (desc.structural_type_id) {
		const CanonicalDeclaratorExport exported = exportCanonicalDeclarator(
				requireFrontendContext().canonicalTypes(),
			desc.structural_type_id);
		if (exported.status != CanonicalTypeImportStatus::Supported) {
			if (exported.status == CanonicalTypeImportStatus::UnmigratedCallable) {
				// Nested callable returns may outgrow the single-signature flat export.
				// Keep the alias syntax as the base and export only wrappers outside it;
				// the round-trip check prevents substituting an approximate legacy shape.
				CanonicalTypeTable& canonical_types =
					requireFrontendContext().canonicalTypes();
				const TypeInfo* base_type_info = tryGetTypeInfo(desc.type_index);
				const TypeSpecifierNode* base_alias_spec =
					base_type_info != nullptr && base_type_info->isTypeAlias()
						? base_type_info->aliasTypeSpecifier()
						: nullptr;
				if (base_alias_spec != nullptr) {
					const CanonicalTypeImport imported_alias =
						importCanonicalType(canonical_types, *base_alias_spec);
					if (imported_alias.status == CanonicalTypeImportStatus::Supported) {
						const CanonicalDeclaratorExport outer_declarator =
							exportCanonicalDeclaratorUntil(
								canonical_types,
								desc.structural_type_id,
								imported_alias.type);
						if (outer_declarator.status ==
							CanonicalTypeImportStatus::Supported) {
							TypeSpecifierNode alias_type = *base_alias_spec;
							alias_type.add_cv_qualifier(desc.base_cv);
							if (!alias_type.has_function_signature() &&
								desc.function_signature.has_value()) {
								alias_type.set_function_signature(
									*desc.function_signature);
							}
							TypeSpecifierNode outer_type(
								desc.type_index,
								0,
								Token{},
								CVQualifier::None,
								ReferenceQualifier::None);
							outer_type.set_ordered_declarator(
								outer_declarator.components);
							applyOuterDeclaratorShapeForSubstitution(
								alias_type,
								outer_type);
							const CanonicalTypeImport verified_alias_type =
								importCanonicalType(canonical_types, alias_type);
							if (verified_alias_type.status ==
									CanonicalTypeImportStatus::Supported &&
								verified_alias_type.type == desc.structural_type_id) {
								setMaterializedTypeSpecifierSize(alias_type);
								return alias_type;
							}
						}
					}
				}
			}
			throw InternalError(
				"semantic materialization rejected ordered declarator");
		}
		// A flat callable descriptor's category denotes the pointer object, not
		// the return base expected below the exported Function component. Member
		// pointer descriptors likewise need the pointee base rather than their
		// pointer-object category.
		const bool has_function_component = std::ranges::any_of(exported.components, [](const DeclaratorComponent& component) {
			return component.kind == DeclaratorComponentKind::Function;
		});
		const bool has_member_pointer_component = std::ranges::any_of(exported.components, [](const DeclaratorComponent& component) {
			return component.kind == DeclaratorComponentKind::MemberObjectPointer ||
				component.kind == DeclaratorComponentKind::MemberFunctionPointer;
		});
		if (hasFlag(desc.flags, CanonicalTypeFlags::PublishedPointerArray) || has_function_component || has_member_pointer_component) {
			applyCanonicalDeclaratorBase(type_node, requireFrontendContext().canonicalTypes(), exported.base);
		}
		type_node.set_ordered_declarator(exported.components);
		if ((desc.category() == TypeCategory::MemberObjectPointer || desc.category() == TypeCategory::MemberFunctionPointer) && desc.structural_type_id) {
			CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
			const TypeId member_pointer = table.withoutTopLevelQualifiers(desc.structural_type_id);
			const CanonicalTypeKind kind = table.node(member_pointer).kind;
			if (kind == CanonicalTypeKind::MemberObjectPointer || kind == CanonicalTypeKind::MemberFunctionPointer) {
				const TypeId owner = table.memberPointerOwner(member_pointer);
				const CanonicalTypeKind owner_kind = owner ? table.node(owner).kind : CanonicalTypeKind::Builtin;
				if (owner_kind == CanonicalTypeKind::Record || owner_kind == CanonicalTypeKind::TemplateSpecialization) {
					type_node.set_member_class_type_id(owner);
				}
			}
		}
		// The cold signature is declaration identity for the single Function
		// component. Export reconstructs that component; the parameter list
		// stays on the descriptor that canonicalization copied from syntax.
		if (desc.function_signature.has_value()) {
			type_node.set_function_signature(*desc.function_signature);
		}
		setMaterializedTypeSpecifierSize(type_node);
		return type_node;
	}
	type_node.set_reference_qualifier(desc.ref_qualifier);
	for (const auto& pointer_level : desc.pointer_levels) {
		type_node.add_pointer_level(pointer_level.cv_qualifier);
	}
	if (desc.pointee_array_declarator) {
		// C++20 [dcl.ptr]/1: the bounds belong to the pointee; the entity
		// itself is not an array object.
		type_node.set_pointee_array_declarator(true);
		if (!desc.array_dimensions.empty()) {
			type_node.set_pointee_array_dimensions(desc.array_dimensions);
		}
	} else if (!desc.array_dimensions.empty()) {
		type_node.set_array(true);
		type_node.set_array_dimensions(desc.array_dimensions);
	}
	// The flat projection must carry an unknown outer bound (T[][N] and
	// T(*)[][N]); dropping it made the re-imported structural id lose a bound.
	if (desc.has_unsized_outer_array_dimension) {
		type_node.set_unsized_outer_array_dimension(true);
	}
	if (desc.function_signature.has_value()) {
		type_node.set_function_signature(*desc.function_signature);
	}
	setMaterializedTypeSpecifierSize(type_node);
	return type_node;
}

TypeSpecifierNode materializeTypeSpecifierWithMaxPointerDepth(
	const CanonicalTypeDesc& desc,
	size_t max_pointer_depth) {
	TypeSpecifierNode type_node = materializeTypeSpecifier(desc);
	type_node.limit_pointer_depth(max_pointer_depth);
	setMaterializedTypeSpecifierSize(type_node);
	return type_node;
}

// Diagnostic spelling for a conversion diagnostic that keeps the member-pointer
// owner. The flat readable renderer has no owner spelling for this shape.
static std::string readableConversionType(const TypeSpecifierNode& syntax, const CanonicalTypeDesc& desc) {
	if (!desc.structural_type_id) {
		if (desc.category() == TypeCategory::Struct && desc.type_index.is_valid()) {
			if (const TypeInfo* type_info = tryGetTypeInfo(desc.type_index)) {
				return std::string(StringTable::getStringView(type_info->name()));
			}
		}
		return syntax.getReadableString();
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const TypeId member_pointer = table.withoutTopLevelQualifiers(desc.structural_type_id);
	const CanonicalTypeKind kind = table.node(member_pointer).kind;
	if (kind != CanonicalTypeKind::MemberObjectPointer && kind != CanonicalTypeKind::MemberFunctionPointer) {
		return syntax.getReadableString();
	}
	const TypeId owner = table.memberPointerOwner(member_pointer);
	const TypeInfo* owner_info = owner ? tryFindCanonicalOverloadClassTypeInfo(table, owner) : nullptr;
	const std::string owner_name = owner_info != nullptr ? std::string(StringTable::getStringView(owner_info->name())) : std::string("class");
	if (kind == CanonicalTypeKind::MemberFunctionPointer) {
		TypeSpecifierNode member_function_syntax = syntax;
		member_function_syntax.set_member_class_name(StringTable::getOrInternStringHandle(owner_name));
		return member_function_syntax.getReadableString();
	}
	const TypeId pointee = table.memberPointerPointee(member_pointer);
	const CanonicalDeclaratorExport exported = exportCanonicalDeclarator(table, pointee);
	if (exported.status != CanonicalTypeImportStatus::Supported) {
		return owner_name + "::*";
	}
	TypeSpecifierNode pointee_syntax;
	applyCanonicalDeclaratorBase(pointee_syntax, table, exported.base);
	pointee_syntax.set_ordered_declarator(exported.components);
	return pointee_syntax.getReadableString() + " " + owner_name + "::*";
}

[[noreturn]] static void throwAmbiguousConversionDiagnostic(DiagnosticEngine& diagnostics, const Token& token, const TypeSpecifierNode& source_syntax,
	const CanonicalTypeDesc& source_desc, const TypeSpecifierNode& target_syntax, const CanonicalTypeDesc& target_desc, bool reference_initialization) {
	const std::string message = reference_initialization
		? "reference initialization of type '" + readableConversionType(target_syntax, target_desc) + "' from '" +
			readableConversionType(source_syntax, source_desc) + "' is ambiguous"
		: "conversion from '" + readableConversionType(source_syntax, source_desc) + "' to '" +
			readableConversionType(target_syntax, target_desc) + "' is ambiguous";
	throw makeStructuredCompileError(diagnostics, DiagnosticId::AmbiguousConversion, DiagnosticSeverity::Error, SourceLocation::fromToken(token), message, {});
}

CanonicalTypeImport tryImportCanonicalTypeDesc(const CanonicalTypeDesc& desc) {
	if (desc.structural_type_id) {
		return {desc.structural_type_id, CanonicalTypeImportStatus::Supported};
	}
	TypeSpecifierNode syntax = materializeTypeSpecifier(desc);
	tryBindPublishedTypeEntity(syntax);
	// The signature still holds the owner; bind that spelling here and leave the interned descriptor unchanged.
	if (desc.category() == TypeCategory::MemberFunctionPointer && desc.function_signature.has_value() && desc.function_signature->class_name.isValid()
		&& !syntax.has_member_class()) {
		syntax.set_member_class_name(desc.function_signature->class_name);
		tryBindPublishedMemberClassEntity(syntax);
	}
	return importCanonicalType(requireFrontendContext().canonicalTypes(), syntax);
}

TypeId importConditionalCallableType(const CanonicalTypeDesc& desc) {
	if (!desc.structural_type_id && !desc.function_signature.has_value()) {
		return {};
	}
	const CanonicalTypeImport imported = tryImportCanonicalTypeDesc(desc);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return {};
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const TypeId type = canonicalTypeWithoutReference(table, imported.type);
	const CanonicalTypeNode node = nodeUnderQualifiersAndReferences(table, type);
	if (node.kind == CanonicalTypeKind::Function) {
		return type;
	}
	if (node.kind == CanonicalTypeKind::Pointer && node.child &&
		nodeUnderQualifiersAndReferences(table, node.child).kind == CanonicalTypeKind::Function) {
		return type;
	}
	return {};
}

TypeId tryGetConditionalCallableGlvalueType(const CanonicalTypeDesc& lhs, const CanonicalTypeDesc& rhs, ValueCategory lhs_category,
	ValueCategory rhs_category) {
	if (lhs_category != rhs_category || lhs_category == ValueCategory::PRValue) {
		return {};
	}
	const TypeId lhs_type = importConditionalCallableType(lhs);
	const TypeId rhs_type = importConditionalCallableType(rhs);
	if (!lhs_type || !rhs_type) {
		return {};
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	if (stripCanonicalTopCv(table, lhs_type).first != stripCanonicalTopCv(table, rhs_type).first) {
		return {};
	}
	const auto qualifier = lhs_category == ValueCategory::LValue ? ReferenceQualifier::LValueReference : ReferenceQualifier::RValueReference;
	const TypeId lhs_reference = table.reference(lhs_type, qualifier);
	const TypeId rhs_reference = table.reference(rhs_type, qualifier);
	const auto lhs_to_rhs = tryBuildCanonicalDirectReferenceBindingPlan(table, lhs_reference, rhs_reference);
	const auto rhs_to_lhs = tryBuildCanonicalDirectReferenceBindingPlan(table, rhs_reference, lhs_reference);
	if (rhs_to_lhs.has_value() && rhs_to_lhs->is_valid) {
		return lhs_type;
	}
	if (lhs_to_rhs.has_value() && lhs_to_rhs->is_valid) {
		return rhs_type;
	}
	return {};
}

ValueCategory conditionalCallableOperandCategory(const SemanticAnalysis& sema, const ASTNode& operand, ValueCategory inferred) {
	const std::optional<ImplicitCastInfo> cast_info = sema.getPublishedCastInfo(operand);
	if (!cast_info.has_value()) {
		return inferred;
	}
	if (!cast_info->source_type_id) {
		return inferred;
	}
	const CanonicalTypeDesc source = sema.typeContext().get(cast_info->source_type_id);
	if (!importConditionalCallableType(source)) {
		return inferred;
	}
	return sema.getPublishedResultValueCategory(operand).value_or(inferred);
}

// Re-export a structural result so TypeContext::intern's flat refresh can
// republish pointer/array identities. Scalar results keep their adopted id.
// The compatibility fields must describe the result, not the operand.
CanonicalTypeDesc adoptPublishedStructuralType(CanonicalTypeDesc desc, TypeId structural_id) {
	desc.structural_type_id = structural_id;
	desc.ref_qualifier = ReferenceQualifier::None;
	desc.flags = desc.flags | CanonicalTypeFlags::PublishedPointerArray;
	const TypeSpecifierNode projected = materializeTypeSpecifier(desc);
	desc.type_index = projected.type_index();
	desc.base_cv = projected.cv_qualifier();
	// An interleaved pointer/array has no flat projection. Keep the structural
	// id and clear the refresh flag so intern cannot replace it with empty
	// pointer and array fields.
	if (projected.has_ordered_declarator() && !projected.ordered_declarator_has_legacy_projection()) {
		desc.flags = clearFlag(desc.flags, CanonicalTypeFlags::PublishedPointerArray);
		desc.pointer_levels.clear();
		desc.array_dimensions.clear();
		desc.pointee_array_declarator = false;
		desc.has_unsized_outer_array_dimension = false;
		return desc;
	}
	desc.pointer_levels.clear();
	for (const PointerLevel& level : projected.pointer_levels()) {
		desc.pointer_levels.push_back(level);
	}
	desc.array_dimensions.clear();
	desc.pointee_array_declarator = projected.has_pointee_array_declarator();
	if (FrontendContext* active = FrontendContext::active()) {
		noteCanonicalShapeImport(active->canonicalTypes(), projected, CanonicalShapeSite::SemanticAnalysis_AdoptStructuralRefresh);
	}
	if (projected.is_array() || desc.pointee_array_declarator) {
		for (const size_t dimension : projected.array_dimensions()) {
			desc.array_dimensions.push_back(dimension);
		}
	}
	desc.has_unsized_outer_array_dimension = projected.has_unsized_outer_array_dimension();
	// Scalar pointees have no pointer/array projection to refresh. Retain the
	// adopted identity: intern would otherwise drop it without republishing it.
	if (desc.pointer_levels.empty() && desc.array_dimensions.empty() && !desc.pointee_array_declarator &&
		!desc.has_unsized_outer_array_dimension) {
		desc.flags = clearFlag(desc.flags, CanonicalTypeFlags::PublishedPointerArray);
	}
	return desc;
}

// [dcl.ref]: a reference is not part of the type unary * and & operate on.
TypeId canonicalReferentType(CanonicalTypeTable& table, TypeId type_id) {
	while (type_id) {
		const CanonicalTypeNode node = table.node(type_id);
		if (!node.child || (node.kind != CanonicalTypeKind::LValueReference && node.kind != CanonicalTypeKind::RValueReference)) {
			break;
		}
		type_id = node.child;
	}
	return type_id;
}

// [expr.unary.op] and [conv.array]: an array operand decays, then indirection
// removes that one pointer, so exactly the outermost array is removed and its
// cv moves to the element. A pointer operand yields its pointee, including a
// pointer to an array. Cv on the pointer object does not qualify the result.
std::optional<TypeId> canonicalUnaryDereference(CanonicalTypeTable& table, TypeId type_id) {
	type_id = canonicalReferentType(table, type_id);
	CVQualifier array_cv = CVQualifier::None;
	while (type_id) {
		const CanonicalTypeNode node = table.node(type_id);
		if ((node.kind == CanonicalTypeKind::LValueReference || node.kind == CanonicalTypeKind::RValueReference) && node.child) {
			array_cv = CVQualifier::None;
			type_id = node.child;
			continue;
		}
		if (node.kind == CanonicalTypeKind::Qualified && node.child) {
			const CanonicalTypeNode inner = table.node(node.child);
			if (inner.kind == CanonicalTypeKind::Pointer || inner.kind == CanonicalTypeKind::MemberObjectPointer ||
				inner.kind == CanonicalTypeKind::MemberFunctionPointer) {
				type_id = node.child;
				continue;
			}
			array_cv |= node.qualifiers;
			if (inner.kind == CanonicalTypeKind::Array || inner.kind == CanonicalTypeKind::Qualified ||
				inner.kind == CanonicalTypeKind::LValueReference || inner.kind == CanonicalTypeKind::RValueReference) {
				type_id = node.child;
				continue;
			}
			return std::nullopt;
		}
		if (node.kind == CanonicalTypeKind::Array && node.child) {
			return array_cv == CVQualifier::None ? std::optional<TypeId>(node.child) : std::optional<TypeId>(table.qualify(node.child, array_cv));
		}
		if (node.kind == CanonicalTypeKind::Pointer && node.child) {
			return node.child;
		}
		return std::nullopt;
	}
	return std::nullopt;
}

// The operand descriptor is a local copy, so importing it cannot invalidate a
// live TypeContext::get() reference. A pointer the importer cannot represent
// yet stays empty; the caller peels one flat pointer level for that shape and
// still refuses an array object with no published identity.
TypeId resolveUnaryOperandStructuralType(const CanonicalTypeDesc& desc) {
	if (desc.structural_type_id) {
		return desc.structural_type_id;
	}
	TypeSpecifierNode syntax = materializeTypeSpecifier(desc);
	tryBindPublishedTypeEntity(syntax);
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const CanonicalTypeImport imported = importCanonicalNominalComponent(table, syntax, CanonicalTypeImportContext::Exact);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return {};
	}
	const CanonicalDeclaratorExport exported = exportCanonicalDeclarator(table, imported.type);
	return exported.status == CanonicalTypeImportStatus::Supported ? imported.type : TypeId{};
}

// C++20 [conv.array]/1 applies before [expr.cond] chooses a common pointer
// result and before [expr.add] selects pointer arithmetic. Keep this canonical
// so string literals, ordinary array expressions, and the operands of a
// difference such as `values - other` all decay through one rule; their
// parser-facing expression types are not necessarily already decayed.
std::optional<CanonicalTypeDesc> decayArrayToPointer(const CanonicalTypeDesc& desc) {
	// Every projectable array shape now publishes structural identity, so an
	// array/pointee-array descriptor without one is a publication defect rather
	// than a reason to read the flat projection.
	if (!desc.structural_type_id) {
		if (desc.pointee_array_declarator || !desc.array_dimensions.empty()) {
			throw InternalError("array descriptor has no published structural identity");
		}
		return std::nullopt;
	}
	// Read a structural id that canonicalizeType already published. Do not
	// import here: callers hold TypeContext::get() references, and import can
	// intern another descriptor and invalidate those references.
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	TypeId structural_id = desc.structural_type_id;
	CanonicalTypeNode node = table.node(structural_id);
	while (node.child && (node.kind == CanonicalTypeKind::LValueReference || node.kind == CanonicalTypeKind::RValueReference)) {
		structural_id = node.child;
		node = table.node(structural_id);
	}
	if (node.kind == CanonicalTypeKind::Qualified && node.child) {
		node = table.node(node.child);
	}
	// [conv.array] replaces the outermost array with a pointer to its element.
	// A pointer-to-array is a Pointer node and must not decay. The decayed
	// TypeId is that pointer. Do not rewrite the operand's flat dimensions:
	// erasing the first stored bound turned int[2][3] into an array of
	// pointers and int[][N] into a pointer to the scalar, and interning then
	// republished that projection over the decayed identity.
	if (node.kind != CanonicalTypeKind::Array || !node.child) {
		return std::nullopt;
	}
	return adoptPublishedStructuralType(desc, table.pointer(node.child));
}

std::optional<TypeSpecifierNode> tryGetIndirectCallReturnType(const CallExprNode& call) {
	if (call.has_parser_return_type_hint()) {
		return FlashCpp::ParserFunctionTypeHelpers::projectProjectablePointeeArrayReturnType(*call.parser_return_type_hint());
	}
	return FlashCpp::ParserFunctionTypeHelpers::tryGetReturnTypeFromFunctionType(
		call.callee().declaration().type_specifier_node(),
		call.called_from());
}

bool isExpressionResultCall(const CallExprNode& call) {
	const FunctionDeclarationNode* callee = call.callee().function_declaration_or_null();
	return call.has_receiver() && callee && callee->parent_struct_name().empty() &&
		callee->decl_node().identifier_token().value() == "operator()"sv;
}

// Return the common pointer type for a conditional expression whose operands
// are pointers and/or arrays.  Conversion-plan selection keeps qualification
// and alias rules in the shared overload/conversion layer instead of copying a
// second pointer-compatibility policy into semantic analysis.
std::optional<CanonicalTypeDesc> tryGetConditionalPointerType(
	const CanonicalTypeDesc& lhs,
	const CanonicalTypeDesc& rhs,
	bool lhs_is_null_pointer_constant,
	bool rhs_is_null_pointer_constant) {
	auto asPointer = [](const CanonicalTypeDesc& desc) -> std::optional<CanonicalTypeDesc> {
		if (auto decayed = decayArrayToPointer(desc)) {
			return decayed;
		}
		TypeId structural_id = desc.structural_type_id;
		if (!structural_id && desc.function_signature.has_value()) {
			const CanonicalTypeImport imported = tryImportCanonicalTypeDesc(desc);
			if (imported.status == CanonicalTypeImportStatus::Supported) {
				structural_id = imported.type;
			}
		}
		if (structural_id) {
			CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
			CanonicalTypeNode node = table.node(structural_id);
			while (node.child && (node.kind == CanonicalTypeKind::LValueReference || node.kind == CanonicalTypeKind::RValueReference)) {
				structural_id = node.child;
				node = table.node(structural_id);
			}
			CanonicalTypeNode unqualified = node;
			if (node.kind == CanonicalTypeKind::Qualified && node.child) {
				unqualified = table.node(node.child);
			}
			if (node.kind == CanonicalTypeKind::Function) {
				return adoptPublishedStructuralType(desc, table.pointer(structural_id));
			}
			if (node.kind == CanonicalTypeKind::Pointer || unqualified.kind == CanonicalTypeKind::Pointer) {
				if (unqualified.child && nodeUnderQualifiersAndReferences(table, unqualified.child).kind == CanonicalTypeKind::Function) {
					CanonicalTypeDesc pointer = adoptPublishedStructuralType(desc, stripCanonicalTopCv(table, structural_id).first);
					pointer.flags = clearFlag(pointer.flags, CanonicalTypeFlags::PublishedPointerArray);
					return pointer;
				}
				CanonicalTypeDesc pointer = desc;
				pointer.structural_type_id = structural_id;
				pointer.ref_qualifier = ReferenceQualifier::None;
				return pointer;
			}
			if (unqualified.kind == CanonicalTypeKind::MemberObjectPointer || unqualified.kind == CanonicalTypeKind::MemberFunctionPointer) {
				CanonicalTypeDesc member_pointer = desc;
				member_pointer.structural_type_id = stripCanonicalTopCv(table, structural_id).first;
				member_pointer.ref_qualifier = ReferenceQualifier::None;
				return member_pointer;
			}
			// A published pointer/array id is authoritative. Do not fall back
			// to flat pointer levels for that family.
			if (hasFlag(desc.flags, CanonicalTypeFlags::PublishedPointerArray)) {
				return std::nullopt;
			}
		}
		if (!desc.pointer_levels.empty()) {
			CanonicalTypeDesc pointer = desc;
			pointer.ref_qualifier = ReferenceQualifier::None;
			return pointer;
		}
		return std::nullopt;
	};

	const auto lhs_pointer = asPointer(lhs);
	const auto rhs_pointer = asPointer(rhs);
	if (!lhs_pointer && lhs_is_null_pointer_constant && rhs_pointer) {
		return *rhs_pointer;
	}
	if (!rhs_pointer && rhs_is_null_pointer_constant && lhs_pointer) {
		return *lhs_pointer;
	}
	if (!lhs_pointer || !rhs_pointer) {
		return std::nullopt;
	}

	const CanonicalTypeImport lhs_import = tryImportCanonicalTypeDesc(*lhs_pointer);
	const CanonicalTypeImport rhs_import = tryImportCanonicalTypeDesc(*rhs_pointer);
	ConversionPlan lhs_to_rhs = ConversionPlan::no_match();
	ConversionPlan rhs_to_lhs = ConversionPlan::no_match();
	if (lhs_import.status == CanonicalTypeImportStatus::Supported &&
		rhs_import.status == CanonicalTypeImportStatus::Supported) {
		CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
		lhs_to_rhs = buildCanonicalStructuralConversionPlan(
			canonical_types, lhs_import.type, rhs_import.type);
		rhs_to_lhs = buildCanonicalStructuralConversionPlan(
			canonical_types, rhs_import.type, lhs_import.type);
	} else if (lhs_import.status == CanonicalTypeImportStatus::Invalid ||
		rhs_import.status == CanonicalTypeImportStatus::Invalid) {
		return std::nullopt;
	} else {
		// Preserve the legacy conversion behavior for valid declarator families
		// that the canonical importer has not migrated yet. Keep this fallback
		// explicit so an unsupported import is distinguishable from incompatibility.
		TypeSpecifierNode lhs_syntax = materializeTypeSpecifier(*lhs_pointer);
		TypeSpecifierNode rhs_syntax = materializeTypeSpecifier(*rhs_pointer);
		tryBindPublishedTypeEntity(lhs_syntax);
		tryBindPublishedTypeEntity(rhs_syntax);
		lhs_to_rhs = buildConversionPlan(lhs_syntax, rhs_syntax);
		rhs_to_lhs = buildConversionPlan(rhs_syntax, lhs_syntax);
	}
	// The ternary lowering has one branch-cast slot. It can represent array
	// decay and qualification-only pointer changes, but not a derived-to-base
	// adjustment that needs a byte offset. Leave those cases unresolved until
	// that richer lowering exists rather than selecting a wrong result type.
	auto isRepresentablePointerConversion = [](const ConversionPlan& plan) {
		return plan.is_valid &&
			(plan.kind == StandardConversionKind::None ||
			 plan.kind == StandardConversionKind::QualificationAdjustment);
	};
	const bool lhs_to_rhs_supported = isRepresentablePointerConversion(lhs_to_rhs);
	const bool rhs_to_lhs_supported = isRepresentablePointerConversion(rhs_to_lhs);
	if (lhs_to_rhs_supported && rhs_to_lhs_supported) {
		return *lhs_pointer;
	}
	if (lhs_to_rhs_supported) {
		return *rhs_pointer;
	}
	if (rhs_to_lhs_supported) {
		return *lhs_pointer;
	}
	return std::nullopt;
}

std::optional<TypeCategory> getBuiltinCallReturnCategory(std::string_view callee_name) {
	if (callee_name == "__builtin_huge_valf"sv || callee_name == "__builtin_huge_valf__"sv ||
		callee_name == "__builtin_nanf"sv || callee_name == "__builtin_nanf__"sv ||
		callee_name == "__builtin_nansf"sv || callee_name == "__builtin_nansf__"sv) {
		return TypeCategory::Float;
	}
	if (callee_name == "__builtin_huge_val"sv || callee_name == "__builtin_huge_val__"sv ||
		callee_name == "__builtin_nan"sv || callee_name == "__builtin_nan__"sv ||
		callee_name == "__builtin_nans"sv || callee_name == "__builtin_nans__"sv) {
		return TypeCategory::Double;
	}
	if (callee_name == "__builtin_huge_vall"sv || callee_name == "__builtin_huge_vall__"sv ||
		callee_name == "__builtin_nanl"sv || callee_name == "__builtin_nanl__"sv ||
		callee_name == "__builtin_nansl"sv || callee_name == "__builtin_nansl__"sv) {
		return TypeCategory::LongDouble;
	}
	return std::nullopt;
}

// Builds a CanonicalTypeDesc for a base class subobject, inheriting the CV
// qualifier of the derived object so that const-ness propagates through
// inheritance when looking up pointer conversion operators.
static CanonicalTypeDesc makeBaseFromDesc(
	const CanonicalTypeDesc& from_desc,
	const BaseClassSpecifier& base) {
	CanonicalTypeDesc base_from_desc;
	base_from_desc.type_index = base.type_index;
	base_from_desc.base_cv = from_desc.base_cv;
	return base_from_desc;
}

// A pointer-to-array is a pointer even though it carries array bounds.
bool isStructPointerConversionResult(const CanonicalTypeDesc& desc) {
	if (desc.structural_type_id) {
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		const CanonicalTypeNode node = nodeUnderQualifiersAndReferences(table, desc.structural_type_id);
		if (node.kind == CanonicalTypeKind::Pointer) {
			return node.child != TypeId{};
		}
		if (node.kind == CanonicalTypeKind::Array) {
			return false;
		}
	}
	return !desc.pointer_levels.empty() && desc.array_dimensions.empty();
}

enum class PointerConversionReceiver : uint8_t { Mutable, Const };

const FunctionDeclarationNode* findStructPointerConversionOperator(const CanonicalTypeDesc& from_desc, const CanonicalTypeDesc& target_desc,
	SemanticAnalysis& sema, PointerConversionReceiver receiver, int depth) {
	// Mirrors the existing conversion-operator inheritance recursion guard:
	// deep or cyclic inheritance graphs stop probing and report no match.
	static constexpr int kMaxInheritanceDepth = 8;
	if (depth > kMaxInheritanceDepth)
		return nullptr;

	const TypeInfo* from_type_info = tryGetTypeInfo(from_desc.type_index);
	if (!from_type_info)
		return nullptr;
	const StructTypeInfo* struct_info = from_type_info->getStructInfo();
	if (!struct_info)
		return nullptr;

	const bool source_is_const = hasCVQualifier(from_desc.base_cv, CVQualifier::Const);
	for (const auto& mf : struct_info->member_functions) {
		if (!mf.is_conversion_operator())
			continue;
		if (source_is_const && !mf.is_const())
			continue;
		if (!source_is_const && mf.is_const() != (receiver == PointerConversionReceiver::Const))
			continue;
		if (!mf.function_decl.is<FunctionDeclarationNode>())
			continue;

		const FunctionDeclarationNode& function_decl = mf.function_decl.as<FunctionDeclarationNode>();
		const ASTNode& return_type_node = function_decl.decl_node().type_node();
		if (!return_type_node.is<TypeSpecifierNode>())
			continue;

		const CanonicalTypeId conv_op_return_type_id = sema.canonicalizeTypeForImplicitConversion(return_type_node.as<TypeSpecifierNode>());
		if (!conv_op_return_type_id)
			continue;
		const CanonicalTypeDesc& return_desc = sema.typeContext().get(conv_op_return_type_id);
		if (!isStructPointerConversionResult(return_desc))
			continue;
		if (!(return_desc == target_desc))
			continue;

		if (struct_info->name.isValid() && mf.getName().isValid()) {
			LazyMemberInstantiationRegistry::getInstance().markOdrUsed(
				struct_info->name, mf.getName(), /*is_const=*/mf.is_const());
			LazyMemberInstantiationRegistry::getInstance().markOdrUsedAllInClass(
				struct_info->name);
			if (function_decl.needs_body_materialization()) {
				sema.ensureMemberFunctionMaterialized(struct_info->name, function_decl);
			}
		}

		return &function_decl;
	}

	for (const auto& base : struct_info->base_classes) {
		if (base.is_deferred)
			continue;
		if (auto result = findStructPointerConversionOperator(makeBaseFromDesc(from_desc, base), target_desc, sema, receiver, depth + 1))
			return result;
	}

	return nullptr;
}

const FunctionDeclarationNode* findStructPointerConversionOperator(const CanonicalTypeDesc& from_desc, const CanonicalTypeDesc& target_desc,
	SemanticAnalysis& sema) {
	if (!hasCVQualifier(from_desc.base_cv, CVQualifier::Const)) {
		if (auto non_const = findStructPointerConversionOperator(from_desc, target_desc, sema, PointerConversionReceiver::Mutable, 0))
			return non_const;
	}
	return findStructPointerConversionOperator(from_desc, target_desc, sema, PointerConversionReceiver::Const, 0);
}

struct BuiltinSubscriptConversionTarget {
	TypeId pointer_type;
	StandardConversionKind trailing_conversion;
};

std::optional<BuiltinSubscriptConversionTarget> getBuiltinSubscriptConversionTarget(CanonicalTypeTable& table, TypeId return_type) {
	return_type = table.resolveAliasTemplateSpecializations(return_type);
	const TypeId referent = canonicalReferentType(table, return_type);
	const TypeId value_type = stripCanonicalTopCv(table, referent).first;
	const CanonicalTypeNode value_node = table.node(value_type);
	if (value_node.kind == CanonicalTypeKind::Pointer && value_node.child) {
		const CanonicalTypeNode pointee = table.node(stripCanonicalTopCv(table, value_node.child).first);
		if (pointee.kind == CanonicalTypeKind::Function || (pointee.kind == CanonicalTypeKind::Builtin && pointee.builtin == CanonicalBuiltinKind::Void)) {
			return std::nullopt;
		}
		return BuiltinSubscriptConversionTarget{value_type, StandardConversionKind::None};
	}
	if (value_node.kind == CanonicalTypeKind::Array && referent != return_type) {
		// [over.built], [conv.array]: replace only the outer bound with a pointer.
		if (const auto element = canonicalUnaryDereference(table, referent)) {
			return BuiltinSubscriptConversionTarget{table.pointer(*element), StandardConversionKind::ArrayToPointer};
		}
	}
	return std::nullopt;
}

const FunctionDeclarationNode* getCallTargetFunctionCandidate(const ASTNode& overload) {
	if (overload.is<FunctionDeclarationNode>()) {
		return &overload.as<FunctionDeclarationNode>();
	}
	if (overload.is<TemplateFunctionDeclarationNode>()) {
		return &overload.as<TemplateFunctionDeclarationNode>().function_decl_node();
	}
	return nullptr;
}

CanonicalTypeDesc canonicalTypeDescFromStructMember(const StructMember& member, CVQualifier object_cv) {
	CanonicalTypeDesc desc;
	if (member.canonical_type_id) {
		const TypeSpecifierNode materialized = typeSpecifierFromStructMemberProjection(member);
		desc.type_index = materialized.type_index();
		desc.base_cv = materialized.cv_qualifier();
		desc.ref_qualifier = materialized.reference_qualifier();
		for (const PointerLevel& pointer : materialized.pointer_levels()) {
			desc.pointer_levels.push_back(pointer);
		}
		desc.pointee_array_declarator = materialized.has_pointee_array_declarator();
		if (materialized.is_array() || desc.pointee_array_declarator) {
			for (const size_t dimension : materialized.array_dimensions()) {
				desc.array_dimensions.push_back(dimension);
			}
		}
		const CVQualifier receiver_cv = member.reference_qualifier == ReferenceQualifier::None ? object_cv : CVQualifier::None;
		if (materialized.has_ordered_declarator() && !materialized.ordered_declarator_has_legacy_projection()) {
			desc.structural_type_id = requireFrontendContext().canonicalTypes().qualify(member.canonical_type_id, receiver_cv);
		}
		if (materialized.has_function_signature()) {
			desc.function_signature = materialized.function_signature();
			desc.flags = desc.flags | CanonicalTypeFlags::IsFunctionType;
		}
		if (!desc.structural_type_id) {
			if (desc.pointer_levels.empty()) {
				desc.base_cv |= receiver_cv;
			} else {
				desc.pointer_levels.back().cv_qualifier |= receiver_cv;
			}
		}
		return desc;
	}
	desc.type_index = member.type_index.withCategory(member.memberType());
	desc.ref_qualifier = member.reference_qualifier;
	if (member.pointee_array_declarator) {
		// C++20 [dcl.ptr]/1: bounds bound by a parenthesized declarator
		// belong to the pointee; the member object is a scalar pointer.
		desc.pointee_array_declarator = true;
		desc.array_dimensions = member.array_dimensions;
	} else if (member.is_array) {
		desc.array_dimensions = member.array_dimensions;
	}
	if (member.function_signature.has_value()) {
		desc.function_signature = member.function_signature;
	}
	for (int i = 0; i < member.pointer_depth; ++i) {
		desc.pointer_levels.push_back(PointerLevel{});
	}
	// [expr.ref]: receiver qualification applies to the member object, not
	// the pointee of a pointer member (or an array's pointer elements).
	const CVQualifier member_cv = member.member_cv_qualifier | (member.reference_qualifier == ReferenceQualifier::None ? object_cv : CVQualifier::None);
	if (desc.pointer_levels.empty()) {
		desc.base_cv = member_cv;
	} else {
		desc.pointer_levels.back().cv_qualifier = member_cv;
	}
	return desc;
}

CanonicalTypeDesc canonicalTypeDescFromStaticMember(const StructStaticMember& member) {
	CanonicalTypeDesc desc;
	if (member.canonical_type_id) {
		const TypeSpecifierNode materialized = materializeStaticMemberTypeSpecifier(
			requireFrontendContext().canonicalTypes(),
			member,
			Token{});
		desc.type_index = materialized.type_index();
		desc.base_cv = materialized.cv_qualifier();
		desc.ref_qualifier = materialized.reference_qualifier();
		for (const PointerLevel& pointer : materialized.pointer_levels()) {
			desc.pointer_levels.push_back(pointer);
		}
		desc.pointee_array_declarator =
			materialized.has_pointee_array_declarator();
		if (materialized.is_array() || desc.pointee_array_declarator) {
			for (const size_t dimension : materialized.array_dimensions()) {
				desc.array_dimensions.push_back(dimension);
			}
		}
		if (materialized.has_ordered_declarator() &&
			!materialized.ordered_declarator_has_legacy_projection()) {
			desc.structural_type_id = member.canonical_type_id;
		}
		if (materialized.has_function_signature()) {
			desc.function_signature = materialized.function_signature();
			desc.flags = desc.flags | CanonicalTypeFlags::IsFunctionType;
		}
		return desc;
	}
	desc.type_index = member.type_index.withCategory(member.memberType());
	desc.base_cv = member.cv_qualifier;
	desc.ref_qualifier = member.reference_qualifier;
	if (member.pointee_array_declarator) {
		// C++20 [dcl.ptr]/1: bounds bound by a parenthesized declarator
		// belong to the pointee; the member object is a scalar pointer.
		desc.pointee_array_declarator = true;
		desc.array_dimensions = member.array_dimensions;
	} else if (member.is_array) {
		desc.array_dimensions = member.array_dimensions;
	}
	for (int i = 0; i < member.pointer_depth; ++i) {
		desc.pointer_levels.push_back(PointerLevel{});
	}
	return desc;
}

CanonicalTypeDesc canonicalTypeDescFromTemplateArgInfo(const TypeInfo::TemplateArgInfo& arg) {
	CanonicalTypeDesc desc;
	desc.type_index = arg.type_index.withCategory(arg.typeEnum());
	desc.base_cv = arg.cv_qualifier;
	desc.ref_qualifier = arg.ref_qualifier;
	for (size_t i = 0; i < arg.pointer_depth; ++i) {
		CVQualifier level_cv = i < arg.pointer_cv_qualifiers.size()
								   ? arg.pointer_cv_qualifiers[i]
								   : CVQualifier::None;
		desc.pointer_levels.push_back(PointerLevel{level_cv});
	}
	if (arg.is_array && !arg.array_dimensions.empty()) {
		for (size_t dim : arg.array_dimensions) {
			desc.array_dimensions.push_back(dim);
		}
	}
	return desc;
}

TypeInfo* findStructTypeInfoByNameFragment(std::string_view struct_name) {
	if (struct_name.empty()) {
		return nullptr;
	}

	const StringHandle struct_name_handle = StringTable::getOrInternStringHandle(struct_name);
	auto exact_it = getTypesByNameMap().find(struct_name_handle);
	if (exact_it != getTypesByNameMap().end() && exact_it->second && exact_it->second->getStructInfo()) {
		return exact_it->second;
	}

	for (const auto& [handle, type_info] : getTypesByNameMap()) {
		if (!type_info || !type_info->getStructInfo()) {
			continue;
		}

		const std::string_view registered_name = handle.view();
		if (registered_name == struct_name) {
			return type_info;
		}
		if (registered_name.size() > struct_name.size() + 1) {
			const size_t prefix_end = registered_name.size() - struct_name.size();
			if (registered_name.substr(prefix_end) == struct_name &&
				(registered_name[prefix_end - 1] == ':' || registered_name[prefix_end - 1] == '<')) {
				return type_info;
			}
		}
		if (registered_name.size() > struct_name.size() &&
			registered_name[struct_name.size()] == '<' &&
			registered_name.starts_with(struct_name)) {
			return type_info;
		}
	}

	return nullptr;
}

TypeInfo* findStructTypeInfoForDeclaration(const StructDeclarationNode& declaration) {
	for (const auto& [_, type_info] : getTypesByNameMap()) {
		if (type_info && type_info->getStructInfo() &&
			type_info->getStructInfo()->declaration_node == &declaration) {
			return type_info;
		}
	}
	return findStructTypeInfoByNameFragment(declaration.name().view());
}

bool descriptorHasProjectablePointerOrArray(const CanonicalTypeDesc& desc) {
	return !desc.pointer_levels.empty() || !desc.array_dimensions.empty() || desc.pointee_array_declarator ||
		desc.has_unsized_outer_array_dimension;
}

// Import a projectable pointer or array into structural_type_id. The descriptor
// argument is a local copy: import can intern other descriptors, so callers must
// not pass a TypeContext::get() reference. Shapes the importer cannot represent
// stay flat. PublishedPointerArray marks descriptors whose flat-field writers
// still require identity refresh when TypeContext interns their next version.
void publishPointerArrayStructuralId(CanonicalTypeDesc& desc) {
	if (desc.structural_type_id || hasFlag(desc.flags, CanonicalTypeFlags::PublishedPointerArray)) {
		return;
	}
	if (desc.category() == TypeCategory::MemberFunctionPointer || desc.category() == TypeCategory::MemberObjectPointer) {
		return;
	}
	if (!descriptorHasProjectablePointerOrArray(desc)) {
		return;
	}
	// A cold function_signature no longer blocks publication: the flat shape
	// here is an array or pointer-to-array whose element is a callable
	// (`int (*a[2])(int)`), and the importer wraps the recorded bounds around
	// the callable element. A bare function type carries neither pointer levels
	// nor array dimensions, so it already returned above.
	// Guard against re-entry through the import path. thread_local rather than a
	// shared static so a multi-threaded front end cannot race on it.
	thread_local int publish_depth = 0;
	if (publish_depth != 0) {
		return;
	}
	struct DepthGuard {
		explicit DepthGuard(int& depth) : depth_(depth) { ++depth_; }
		~DepthGuard() { --depth_; }
		int& depth_;
	} guard(publish_depth);
	TypeSpecifierNode syntax = materializeTypeSpecifier(desc);
	tryBindPublishedTypeEntity(syntax);
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	// A materialized descriptor cannot carry a class-template specialization's
	// primary and argument identity, so recover the class from the descriptor's
	// TypeIndex when the direct import reports UnmigratedNominal. Without this an
	// array of specializations stays flat-only.
	const CanonicalTypeImport imported = importCanonicalNominalComponent(table, syntax, CanonicalTypeImportContext::Exact);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return;
	}
	const CanonicalDeclaratorExport exported = exportCanonicalDeclarator(table, imported.type);
	if (exported.status != CanonicalTypeImportStatus::Supported) {
		return;
	}
	desc.structural_type_id = imported.type;
	desc.flags = desc.flags | CanonicalTypeFlags::PublishedPointerArray;
}

void dropPublishedPointerArrayIdentity(CanonicalTypeDesc& desc) {
	if (!hasFlag(desc.flags, CanonicalTypeFlags::PublishedPointerArray)) {
		return;
	}
	desc.structural_type_id = {};
	desc.flags = clearFlag(desc.flags, CanonicalTypeFlags::PublishedPointerArray);
}

// [expr.unary.op] result of builtin *, not yet interned. Arrow uses this same
// pointee: one pointer peel, or array decay plus one indirection. The operand
// is a local copy, so the import inside cannot see a live get() reference.
std::optional<CanonicalTypeDesc> canonicalBuiltinIndirection(CanonicalTypeDesc operand) {
	const TypeId operand_type = resolveUnaryOperandStructuralType(operand);
	if (!operand_type) {
		// Only an operand with no publishable identity reaches this compatibility
		// peel. A dependent pattern or an instantiation whose owner cannot be
		// imported still denotes one pointer object. An array object's element
		// identity needs the canonical peel, so a missing id stays a publication defect.
		if (!operand.pointer_levels.empty()) {
			operand.ref_qualifier = ReferenceQualifier::None;
			dropPublishedPointerArrayIdentity(operand);
			operand.pointer_levels.pop_back();
			if (operand.pointer_levels.empty()) {
				operand.pointee_array_declarator = false;
			}
			return operand;
		}
		if (descriptorHasProjectablePointerOrArray(operand)) {
			throw InternalError("dereference operand has no published structural identity");
		}
		return std::nullopt;
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const std::optional<TypeId> dereferenced = canonicalUnaryDereference(table, operand_type);
	if (!dereferenced.has_value()) {
		return std::nullopt;
	}
	TypeId pointee = *dereferenced;
	const CanonicalTypeNode pointee_node = table.node(pointee);
	// A pointer result already carries pointee cv inside that pointer. An array
	// or object result takes the operand base cv, which is how a const array
	// publishes the element qualification.
	if (operand.base_cv != CVQualifier::None && pointee_node.kind != CanonicalTypeKind::Pointer &&
		pointee_node.kind != CanonicalTypeKind::MemberObjectPointer && pointee_node.kind != CanonicalTypeKind::MemberFunctionPointer &&
		pointee_node.kind != CanonicalTypeKind::Qualified) {
		pointee = table.qualify(pointee, operand.base_cv);
	}
	return adoptPublishedStructuralType(operand, pointee);
}

// [expr.new]: the result is a pointer to the allocated object, or to its initial
// element when that object is an array. array_new's bound is not part of this
// type. A typedef of an array still allocates that array, so one bound is removed.
// The descriptor is a local copy, so the import cannot see a live get() reference.
std::optional<CanonicalTypeDesc> canonicalNewExpressionType(CanonicalTypeDesc allocated, bool array_new) {
	const TypeId allocated_type = resolveUnaryOperandStructuralType(allocated);
	if (!allocated_type) {
		if (descriptorHasProjectablePointerOrArray(allocated)) {
			throw InternalError("new type has no published structural identity");
		}
		allocated.ref_qualifier = ReferenceQualifier::None;
		allocated.pointer_levels.push_back(PointerLevel{CVQualifier::None});
		return allocated;
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const TypeId referent = canonicalReferentType(table, allocated_type);
	if (!referent) {
		return std::nullopt;
	}
	const CanonicalTypeNode referent_node = table.node(referent);
	if (referent_node.kind == CanonicalTypeKind::LValueReference || referent_node.kind == CanonicalTypeKind::RValueReference) {
		return std::nullopt;
	}
	// base_cv is the allocated object's cv. On a pointer it already qualifies
	// that pointer; on an array or scalar it belongs to the element [dcl.array].
	TypeId pointed_to = referent;
	if (allocated.base_cv != CVQualifier::None && referent_node.kind != CanonicalTypeKind::Pointer &&
		referent_node.kind != CanonicalTypeKind::MemberObjectPointer && referent_node.kind != CanonicalTypeKind::MemberFunctionPointer) {
		pointed_to = table.qualify(pointed_to, allocated.base_cv);
	}
	if (!array_new) {
		CVQualifier array_cv = CVQualifier::None;
		for (;;) {
			const CanonicalTypeNode node = table.node(pointed_to);
			if (node.kind == CanonicalTypeKind::Qualified && node.child) {
				const CanonicalTypeNode inner = table.node(node.child);
				if (inner.kind != CanonicalTypeKind::Array && inner.kind != CanonicalTypeKind::Qualified) {
					break;
				}
				array_cv |= node.qualifiers;
				pointed_to = node.child;
				continue;
			}
			if (node.kind == CanonicalTypeKind::Array && node.child) {
				pointed_to = array_cv == CVQualifier::None ? node.child : table.qualify(node.child, array_cv);
			}
			break;
		}
	}
	return adoptPublishedStructuralType(allocated, table.pointer(pointed_to));
}
} // namespace

struct SemanticAnalysis::BuiltinSubscriptConversion {
	TypeId pointer_type;
	UserDefinedConversionOperatorSelection selection;
};

TypeSpecifierNode materializeCanonicalTypeSpecifier(const CanonicalTypeDesc& desc) {
	return materializeTypeSpecifier(desc);
}

// --- CanonicalTypeDesc::operator== ---

bool CanonicalTypeDesc::operator==(const CanonicalTypeDesc& other) const {
	if (structural_type_id || other.structural_type_id) {
		return structural_type_id &&
			structural_type_id == other.structural_type_id &&
			flags == other.flags;
	}
	if (type_index.category() != other.type_index.category())
		return false;
	if (type_index != other.type_index)
		return false;
	if (base_cv != other.base_cv)
		return false;
	if (ref_qualifier != other.ref_qualifier)
		return false;
	if (flags != other.flags)
		return false;
	if (pointer_levels.size() != other.pointer_levels.size())
		return false;
	for (size_t i = 0; i < pointer_levels.size(); ++i) {
		if (pointer_levels[i].cv_qualifier != other.pointer_levels[i].cv_qualifier)
			return false;
	}
	if (array_dimensions != other.array_dimensions)
		return false;
	if (has_unsized_outer_array_dimension != other.has_unsized_outer_array_dimension)
		return false;
	if (pointee_array_declarator != other.pointee_array_declarator)
		return false;
	if (function_signature.has_value() != other.function_signature.has_value())
		return false;
	if (function_signature.has_value()) {
		const auto& a = *function_signature;
		const auto& b = *other.function_signature;
		if (!FlashCpp::equalFunctionSignatureIdentity(a, b))
			return false;
	}
	return true;
}

// --- TypeContext ---

CanonicalTypeId TypeContext::intern(const CanonicalTypeDesc& desc) {
	// Copy before publishing. desc may be a get() reference, and publishing a
	// pointer or array imports on the local copy so a later intern cannot
	// invalidate that reference before the copy exists.
	CanonicalTypeDesc stored = desc;
	// Re-derive the flat-projection identity from the descriptor's current flat
	// pointer/array fields. A path that mutates that projection does not have to
	// remember to drop the published id: interning recomputes it, so a stale
	// structural id can never reach the index or the stored descriptor.
	dropPublishedPointerArrayIdentity(stored);
	publishPointerArrayStructuralId(stored);
	auto it = index_.find(stored);
	if (it != index_.end())
		return it->second;
	types_.push_back(stored);
	const CanonicalTypeId id{static_cast<uint32_t>(types_.size())}; // 1-based
	index_.emplace(stored, id);
	// Report the arena's cumulative bytes from every intern, including the last
	// one, so the semantic Descriptors accounting does not lag. Bind lazily to
	// the active frontend context; the descriptor store is owned here, not by
	// CanonicalTypeTable.
	if (arena_accounting_ == nullptr) {
		if (FrontendContext* context = frontendContext()) {
			arena_accounting_ = &context->semanticAccounting();
		}
	}
	if (arena_accounting_ != nullptr) {
		arena_accounting_->update(
			SemanticArenaComponent::Descriptors,
			types_.usedBytes(),
			types_.reservedBytes());
	}
	return id;
}

const CanonicalTypeDesc& TypeContext::get(CanonicalTypeId id) const {
	assert(id.value > 0 && id.value <= types_.size());
	return types_[id.value - 1];
}

// NOTE: determineConversionKind() was removed in Phase 11 and unified into
// buildConversionPlan() (OverloadResolution.h), which returns both the
// ConversionRank and StandardConversionKind in a single call.
// See tryAnnotateConversionByTypeId() below for usage.

namespace {
template <typename T>
inline constexpr bool postParseBoundaryDependentFalse = false;

std::string_view postParseBoundaryRoleName(ExpressionStructure::ExpressionChildRole role) {
	using ExpressionChildRole = ExpressionStructure::ExpressionChildRole;
	switch (role) {
	case ExpressionChildRole::Operand:
		return "Operand";
	case ExpressionChildRole::Condition:
		return "Condition";
	case ExpressionChildRole::TrueBranch:
		return "TrueBranch";
	case ExpressionChildRole::FalseBranch:
		return "FalseBranch";
	case ExpressionChildRole::Receiver:
		return "Receiver";
	case ExpressionChildRole::TemplateArgument:
		return "TemplateArgument";
	case ExpressionChildRole::CallArgument:
		return "CallArgument";
	case ExpressionChildRole::ConstructorArgument:
		return "ConstructorArgument";
	case ExpressionChildRole::PlacementArgument:
		return "PlacementArgument";
	case ExpressionChildRole::ConstructedType:
		return "ConstructedType";
	case ExpressionChildRole::ArrayBound:
		return "ArrayBound";
	case ExpressionChildRole::TypeOperand:
		return "TypeOperand";
	case ExpressionChildRole::TypeArgument:
		return "TypeArgument";
	case ExpressionChildRole::CastTarget:
		return "CastTarget";
	case ExpressionChildRole::CaptureInitializer:
		return "CaptureInitializer";
	case ExpressionChildRole::LambdaParameter:
		return "LambdaParameter";
	case ExpressionChildRole::LambdaReturnType:
		return "LambdaReturnType";
	case ExpressionChildRole::Body:
		return "Body";
	case ExpressionChildRole::FoldInitializer:
		return "FoldInitializer";
	case ExpressionChildRole::FoldPackExpression:
		return "FoldPackExpression";
	case ExpressionChildRole::PackPattern:
		return "PackPattern";
	case ExpressionChildRole::InitializerElementType:
		return "InitializerElementType";
	case ExpressionChildRole::InitializerTargetType:
		return "InitializerTargetType";
	case ExpressionChildRole::InitializerElement:
		return "InitializerElement";
	}
	throw InternalError("Post-parse boundary encountered an unknown expression child role");
}

template <typename T>
std::string_view postParseBoundaryExpressionName() {
	using ExpressionType = std::remove_cvref_t<T>;
	if constexpr (std::is_same_v<ExpressionType, IdentifierNode>) {
		return "Identifier";
	} else if constexpr (std::is_same_v<ExpressionType, QualifiedIdentifierNode>) {
		return "QualifiedIdentifier";
	} else if constexpr (std::is_same_v<ExpressionType, StringLiteralNode>) {
		return "StringLiteral";
	} else if constexpr (std::is_same_v<ExpressionType, NumericLiteralNode>) {
		return "NumericLiteral";
	} else if constexpr (std::is_same_v<ExpressionType, BoolLiteralNode>) {
		return "BoolLiteral";
	} else if constexpr (std::is_same_v<ExpressionType, BinaryOperatorNode>) {
		return "BinaryOperator";
	} else if constexpr (std::is_same_v<ExpressionType, UnaryOperatorNode>) {
		return "UnaryOperator";
	} else if constexpr (std::is_same_v<ExpressionType, TernaryOperatorNode>) {
		return "TernaryOperator";
	} else if constexpr (std::is_same_v<ExpressionType, ConstructorCallNode>) {
		return "ConstructorCall";
	} else if constexpr (std::is_same_v<ExpressionType, MemberAccessNode>) {
		return "MemberAccess";
	} else if constexpr (std::is_same_v<ExpressionType, PointerToMemberAccessNode>) {
		return "PointerToMemberAccess";
	} else if constexpr (std::is_same_v<ExpressionType, ArraySubscriptNode>) {
		return "ArraySubscript";
	} else if constexpr (std::is_same_v<ExpressionType, SizeofExprNode>) {
		return "SizeofExpr";
	} else if constexpr (std::is_same_v<ExpressionType, SizeofPackNode>) {
		return "SizeofPack";
	} else if constexpr (std::is_same_v<ExpressionType, AlignofExprNode>) {
		return "AlignofExpr";
	} else if constexpr (std::is_same_v<ExpressionType, OffsetofExprNode>) {
		return "OffsetofExpr";
	} else if constexpr (std::is_same_v<ExpressionType, TypeTraitExprNode>) {
		return "TypeTraitExpr";
	} else if constexpr (std::is_same_v<ExpressionType, NewExpressionNode>) {
		return "NewExpression";
	} else if constexpr (std::is_same_v<ExpressionType, DeleteExpressionNode>) {
		return "DeleteExpression";
	} else if constexpr (std::is_same_v<ExpressionType, StaticCastNode>) {
		return "StaticCast";
	} else if constexpr (std::is_same_v<ExpressionType, DynamicCastNode>) {
		return "DynamicCast";
	} else if constexpr (std::is_same_v<ExpressionType, ConstCastNode>) {
		return "ConstCast";
	} else if constexpr (std::is_same_v<ExpressionType, ReinterpretCastNode>) {
		return "ReinterpretCast";
	} else if constexpr (std::is_same_v<ExpressionType, TypeidNode>) {
		return "Typeid";
	} else if constexpr (std::is_same_v<ExpressionType, LambdaExpressionNode>) {
		return "LambdaExpression";
	} else if constexpr (std::is_same_v<ExpressionType, TemplateParameterReferenceNode>) {
		return "TemplateParameterReference";
	} else if constexpr (std::is_same_v<ExpressionType, FoldExpressionNode>) {
		return "FoldExpression";
	} else if constexpr (std::is_same_v<ExpressionType, PackExpansionExprNode>) {
		return "PackExpansionExpr";
	} else if constexpr (std::is_same_v<ExpressionType, PseudoDestructorCallNode>) {
		return "PseudoDestructorCall";
	} else if constexpr (std::is_same_v<ExpressionType, NoexceptExprNode>) {
		return "NoexceptExpr";
	} else if constexpr (std::is_same_v<ExpressionType, InitializerListConstructionNode>) {
		return "InitializerListConstruction";
	} else if constexpr (std::is_same_v<ExpressionType, ThrowExpressionNode>) {
		return "ThrowExpression";
	} else if constexpr (std::is_same_v<ExpressionType, CallExprNode>) {
		return "CallExpr";
	} else {
		static_assert(postParseBoundaryDependentFalse<ExpressionType>,
			"Every ExpressionNode alternative must have a post-parse diagnostic name");
	}
}

struct PostParseBoundarySample {
	const char* node_kind = "";
	Token token;
	StringHandle owner_path;
	StringHandle child_path;
};

struct PostParseBoundaryReport {
	size_t fold_expression_count = 0;
	size_t pack_expansion_count = 0;
	std::vector<PostParseBoundarySample> samples;

	bool hasViolations() const {
		return fold_expression_count != 0 || pack_expansion_count != 0;
	}

	void recordFold(const Token& token, StringHandle owner_path, StringHandle child_path) {
		++fold_expression_count;
		recordSample("FoldExpressionNode", token, owner_path, child_path);
	}

	void recordPackExpansion(const Token& token, StringHandle owner_path, StringHandle child_path) {
		++pack_expansion_count;
		recordSample("PackExpansionExprNode", token, owner_path, child_path);
	}

	const PostParseBoundarySample* firstSample(std::string_view node_kind) const {
		for (const auto& sample : samples) {
			if (sample.node_kind == node_kind) {
				return &sample;
			}
		}
		return nullptr;
	}

private:
	void recordSample(
		const char* node_kind,
		const Token& token,
		StringHandle owner_path,
		StringHandle child_path) {
		if (samples.size() >= 8) {
			return;
		}
		samples.push_back(PostParseBoundarySample{node_kind, token, owner_path, child_path});
	}
};

void appendPostParseBoundarySampleDetails(
	std::string& message,
	const PostParseBoundarySample* sample) {
	if (sample == nullptr) {
		return;
	}
	message += " [node kind=";
	message += sample->node_kind;
	message += ", owner=";
	message += sample->owner_path.isValid()
		? std::string(StringTable::getStringView(sample->owner_path))
		: "<root>";
	message += ", child=";
	message += sample->child_path.isValid()
		? std::string(StringTable::getStringView(sample->child_path))
		: "<root>";
	message += ", source token='";
	message += std::string(sample->token.value());
	message += "' at ";
	message += std::to_string(sample->token.line());
	message += ":";
	message += std::to_string(sample->token.column());
	message += " file#";
	message += std::to_string(sample->token.file_index());
	message += "]";
}

class PostParseBoundaryChecker {
public:
	PostParseBoundaryReport run(std::span<const ASTNode> roots) {
		for (const auto& root : roots) {
			visit(root);
		}
		return report_;
	}

private:
	bool pushContext(std::string_view context_name) {
		if (context_name.empty()) {
			return false;
		}
		context_stack_.push_back(StringTable::getOrInternStringHandle(context_name));
		return true;
	}

	void popContext(bool pushed) {
		if (pushed) {
			context_stack_.pop_back();
		}
	}

	StringHandle currentContextPath() const {
		if (context_stack_.empty()) {
			return {};
		}

		StringBuilder path_builder;
		for (size_t index = 0; index < context_stack_.size(); ++index) {
			if (index != 0) {
				path_builder.append("::");
			}
			path_builder.append(context_stack_[index]);
		}
		return StringTable::getOrInternStringHandle(path_builder.commit());
	}

	StringHandle currentExpressionChildPath() const {
		if (expression_node_stack_.empty()) {
			return {};
		}

		StringBuilder path_builder;
		const size_t node_count = role_stack_.empty()
			? expression_node_stack_.size()
			: expression_node_stack_.size() - 1;
		for (size_t index = 0; index < node_count; ++index) {
			if (index != 0) {
				path_builder.append("."sv);
			}
			path_builder.append(expression_node_stack_[index]);
			if (index < role_stack_.size()) {
				path_builder.append("."sv).append(role_stack_[index]);
			}
		}
		return StringTable::getOrInternStringHandle(path_builder.commit());
	}

	static StringHandle makeRolePathSegment(
		ExpressionStructure::ExpressionChildRole role,
		size_t occurrence_index) {
		StringBuilder role_builder;
		role_builder.append(postParseBoundaryRoleName(role))
			.append("["sv)
			.append(static_cast<uint64_t>(occurrence_index))
			.append("]"sv);
		return StringTable::getOrInternStringHandle(role_builder.commit());
	}

	static size_t nextRoleOccurrence(
		std::vector<std::pair<ExpressionStructure::ExpressionChildRole, size_t>>& occurrences,
		ExpressionStructure::ExpressionChildRole role) {
		for (auto& occurrence : occurrences) {
			if (occurrence.first == role) {
				return occurrence.second++;
			}
		}
		occurrences.emplace_back(role, 1);
		return 0;
	}

	void visit(const ASTNode& node) {
		if (!node.has_value()) {
			return;
		}

		if (node.is<ExpressionNode>()) {
			visitExpression(node.as<ExpressionNode>());
			return;
		}

		if (node.is<FunctionDeclarationNode>()) {
			const auto& func = node.as<FunctionDeclarationNode>();
			const bool pushed = pushContext(func.decl_node().identifier_token().value());
			// Saved body positions are provenance only. A concrete materialized clone
			// is checked even when it retains a replay position for diagnostics.
			if (func.ownership_phase() == AstOwnershipPhase::ParserPattern ||
				func.ownership_phase() == AstOwnershipPhase::ParserDeferredBody) {
				popContext(pushed);
				return;
			}
			for (const auto& param : func.parameter_nodes()) {
				visit(param);
			}
			if (func.is_materialized()) {
				visit(*func.get_definition());
			}
			popContext(pushed);
			return;
		}

		if (node.is<ConstructorDeclarationNode>()) {
			const auto& ctor = node.as<ConstructorDeclarationNode>();
			const bool pushed = pushContext(StringTable::getStringView(ctor.name()));
			if (ctor.ownership_phase() == AstOwnershipPhase::ParserPattern ||
				ctor.ownership_phase() == AstOwnershipPhase::ParserDeferredBody) {
				popContext(pushed);
				return;
			}
			for (const auto& param : ctor.parameter_nodes()) {
				visit(param);
			}
			for (const auto& mi : ctor.member_initializers()) {
				visit(mi.initializer_expr);
			}
			for (const auto& bi : ctor.base_initializers()) {
				for (const auto& arg : bi.arguments) {
					visit(arg);
				}
			}
			if (ctor.delegating_initializer().has_value()) {
				for (const auto& arg : ctor.delegating_initializer()->arguments) {
					visit(arg);
				}
			}
			if (ctor.is_materialized()) {
				visit(*ctor.get_definition());
			} else if (ctor.has_template_body_position()) {
				// Instantiated out-of-line template constructors may already have concrete
				// parameter and initializer surfaces, but their deferred body is still
				// parser-owned until lazy materialization reparses it.
			}
			popContext(pushed);
			return;
		}

		if (node.is<DestructorDeclarationNode>()) {
			const auto& dtor = node.as<DestructorDeclarationNode>();
			const bool pushed = pushContext(StringTable::getStringView(dtor.name()));
			if (dtor.ownership_phase() == AstOwnershipPhase::ParserPattern ||
				dtor.ownership_phase() == AstOwnershipPhase::ParserDeferredBody) {
				popContext(pushed);
				return;
			}
			if (dtor.is_materialized()) {
				visit(*dtor.get_definition());
			}
			popContext(pushed);
			return;
		}

		if (node.is<StructDeclarationNode>()) {
			const auto& decl = node.as<StructDeclarationNode>();
			const bool pushed = pushContext(StringTable::getStringView(decl.name()));
			if (decl.ownership_phase() == AstOwnershipPhase::ParserPattern ||
				decl.ownership_phase() == AstOwnershipPhase::ParserDeferredBody) {
				popContext(pushed);
				return;
			}
			for (const auto& member : decl.members()) {
				visit(member.declaration);
				if (member.default_initializer.has_value()) {
					visit(*member.default_initializer);
				}
				if (member.bitfield_width_expr.has_value()) {
					visit(*member.bitfield_width_expr);
				}
			}
			for (const auto& member_func : decl.member_functions()) {
				visit(member_func.function_declaration);
			}
			for (const auto& friend_decl : decl.friend_declarations()) {
				visit(friend_decl);
			}
			for (const auto& nested_class : decl.nested_classes()) {
				visit(nested_class);
			}
			for (const auto& static_member : decl.static_members()) {
				if (static_member.initializer.has_value()) {
					visit(*static_member.initializer);
				}
			}
			popContext(pushed);
			return;
		}

		if (node.is<NamespaceDeclarationNode>()) {
			const auto& namespace_node = node.as<NamespaceDeclarationNode>();
			const bool pushed = pushContext(namespace_node.is_anonymous() ? kAnonymousNamespaceContext : namespace_node.name());
			for (const auto& decl : namespace_node.declarations()) {
				visit(decl);
			}
			popContext(pushed);
			return;
		}

		if (node.is<DeclarationNode>()) {
			const auto& decl = node.as<DeclarationNode>();
			for (const auto& dim : decl.array_dimensions()) {
				visit(dim);
			}
			if (decl.has_default_value()) {
				visit(decl.default_value());
			}
			return;
		}

		if (node.is<VariableDeclarationNode>()) {
			const auto& var = node.as<VariableDeclarationNode>();
			visit(var.declaration_node());
			if (var.initializer().has_value()) {
				visit(*var.initializer());
			}
			return;
		}

		if (node.is<InitializerListNode>()) {
			for (const auto& init : node.as<InitializerListNode>().initializers()) {
				visit(init);
			}
			return;
		}

		if (node.is<BlockNode>()) {
			for (const auto& stmt : node.as<BlockNode>().get_statements()) {
				visit(stmt);
			}
			return;
		}

		if (node.is<ReturnStatementNode>()) {
			const auto& ret = node.as<ReturnStatementNode>();
			if (ret.expression().has_value()) {
				visit(*ret.expression());
			}
			return;
		}

		if (node.is<IfStatementNode>()) {
			const auto& stmt = node.as<IfStatementNode>();
			if (stmt.has_init()) {
				visit(stmt.get_init_statement().value());
			}
			visit(stmt.get_condition());
			visit(stmt.get_then_statement());
			if (stmt.has_else()) {
				visit(stmt.get_else_statement().value());
			}
			return;
		}

		if (node.is<ForStatementNode>()) {
			const auto& stmt = node.as<ForStatementNode>();
			if (stmt.has_init()) {
				visit(stmt.get_init_statement().value());
			}
			if (stmt.has_condition()) {
				visit(stmt.get_condition().value());
			}
			if (stmt.has_update()) {
				visit(stmt.get_update_expression().value());
			}
			visit(stmt.get_body_statement());
			return;
		}

		if (node.is<WhileStatementNode>()) {
			const auto& stmt = node.as<WhileStatementNode>();
			visit(stmt.get_condition());
			visit(stmt.get_body_statement());
			return;
		}

		if (node.is<DoWhileStatementNode>()) {
			const auto& stmt = node.as<DoWhileStatementNode>();
			visit(stmt.get_body_statement());
			visit(stmt.get_condition());
			return;
		}

		if (node.is<SwitchStatementNode>()) {
			const auto& stmt = node.as<SwitchStatementNode>();
			visit(stmt.get_condition());
			visit(stmt.get_body());
			return;
		}

		if (node.is<CaseLabelNode>()) {
			const auto& case_node = node.as<CaseLabelNode>();
			visit(case_node.get_case_value());
			if (case_node.has_statement()) {
				visit(*case_node.get_statement());
			}
			return;
		}

		if (node.is<DefaultLabelNode>()) {
			const auto& default_node = node.as<DefaultLabelNode>();
			if (default_node.has_statement()) {
				visit(*default_node.get_statement());
			}
			return;
		}

		if (node.is<RangedForStatementNode>()) {
			const auto& stmt = node.as<RangedForStatementNode>();
			if (stmt.has_init_statement()) {
				visit(*stmt.get_init_statement());
			}
			visit(stmt.get_range_expression());
			visit(stmt.get_body_statement());
			return;
		}

		if (node.is<TryStatementNode>()) {
			const auto& stmt = node.as<TryStatementNode>();
			visit(stmt.try_block());
			for (const auto& catch_clause : stmt.catch_clauses()) {
				visit(catch_clause);
			}
			return;
		}

		if (node.is<CatchClauseNode>()) {
			const auto& clause = node.as<CatchClauseNode>();
			if (clause.exception_declaration().has_value()) {
				visit(*clause.exception_declaration());
			}
			visit(clause.body());
			return;
		}

		if (node.is<SehTryExceptStatementNode>()) {
			const auto& stmt = node.as<SehTryExceptStatementNode>();
			visit(stmt.try_block());
			visit(stmt.except_clause());
			return;
		}

		if (node.is<SehExceptClauseNode>()) {
			const auto& clause = node.as<SehExceptClauseNode>();
			visit(clause.filter_expression());
			visit(clause.body());
			return;
		}

		if (node.is<SehFilterExpressionNode>()) {
			visit(node.as<SehFilterExpressionNode>().expression());
			return;
		}

		if (node.is<SehTryFinallyStatementNode>()) {
			const auto& stmt = node.as<SehTryFinallyStatementNode>();
			visit(stmt.try_block());
			visit(stmt.finally_clause());
			return;
		}

		if (node.is<SehFinallyClauseNode>()) {
			visit(node.as<SehFinallyClauseNode>().body());
			return;
		}

		if (node.is<ThrowStatementNode>()) {
			const auto& stmt = node.as<ThrowStatementNode>();
			if (stmt.expression().has_value()) {
				visit(*stmt.expression());
			}
			return;
		}

		if (node.is<FriendDeclarationNode>()) {
			const auto& friend_decl = node.as<FriendDeclarationNode>();
			if (friend_decl.function_declaration().has_value()) {
				visit(*friend_decl.function_declaration());
			}
			return;
		}

		// Phase 1 intentionally skips parser-owned template declarations and other
		// non-sema roots here. The guardrail is scoped to the ordinary AST surface
		// that semantic analysis is about to own.
	}

	void visitExpression(const ExpressionNode& expr) {
		const StringHandle expression_name = std::visit(
			[](const auto& expression) {
				return StringTable::getOrInternStringHandle(
					postParseBoundaryExpressionName<decltype(expression)>());
			},
			expr);
		expression_node_stack_.push_back(expression_name);

		std::visit([this](const auto& expression) {
			using ExpressionType = std::decay_t<decltype(expression)>;
			if constexpr (std::is_same_v<ExpressionType, FoldExpressionNode>) {
				report_.recordFold(
					expression.get_token(),
					currentContextPath(),
					currentExpressionChildPath());
			} else if constexpr (std::is_same_v<ExpressionType, PackExpansionExprNode>) {
				report_.recordPackExpansion(
					expression.get_token(),
					currentContextPath(),
					currentExpressionChildPath());
			}
		}, expr);

		std::vector<std::pair<ExpressionStructure::ExpressionChildRole, size_t>> occurrences;
		ExpressionStructure::visitExpressionChildren(
			expr,
			[this, &occurrences](ExpressionStructure::ExpressionChildRole role, const ASTNode& child) {
				const size_t occurrence_index = nextRoleOccurrence(occurrences, role);
				role_stack_.push_back(makeRolePathSegment(role, occurrence_index));
				visit(child);
				role_stack_.pop_back();
			});
		expression_node_stack_.pop_back();
	}

	PostParseBoundaryReport report_;
	std::vector<StringHandle> context_stack_;
	std::vector<StringHandle> expression_node_stack_;
	std::vector<StringHandle> role_stack_;
};

void logPostParseBoundaryReport(const PostParseBoundaryReport& report) {
	if (!report.hasViolations()) {
		FLASH_LOG(General, Debug,
				  "Post-parse boundary check: sema-owned AST surface is free of forbidden fold/pack helper nodes");
		return;
	}

	// Phase 4: since hasViolations() returned true above, at least one of
	// fold or pack counts is nonzero; the old Warning-only else branches were
	// dead code and have been removed.
	const size_t total_violations = report.fold_expression_count + report.pack_expansion_count;
	const auto* first_fold_sample = report.firstSample("FoldExpressionNode");
	const auto* first_pack_sample = report.firstSample("PackExpansionExprNode");
	const bool has_fold_violation = report.fold_expression_count != 0;
	const bool has_pack_violation = report.pack_expansion_count != 0;
	if (has_fold_violation) {
		FLASH_LOG(General, Error,
				  "Post-parse boundary check: found ", report.fold_expression_count,
				  " FoldExpressionNode and ", report.pack_expansion_count,
				  " PackExpansionExprNode instances on the sema-owned AST surface; enforcing fold boundary before semantic normalization");
	} else {
		FLASH_LOG(General, Error,
				  "Post-parse boundary check: found ", report.pack_expansion_count,
				  " PackExpansionExprNode instances on the sema-owned AST surface; pack expansion is unsupported there before semantic normalization");
	}

	if (IS_FLASH_LOG_ENABLED(General, Error)) {
		for (const auto& sample : report.samples) {
			FLASH_LOG(General, Error,
					  "  sample ", sample.node_kind,
					  " owner: ", sample.owner_path.isValid()
						? StringTable::getStringView(sample.owner_path)
						: "<root>"sv,
					  " child: ", sample.child_path.isValid()
						? StringTable::getStringView(sample.child_path)
						: "<root>"sv,
					  " source token: '", sample.token.value(), "' at ", sample.token.line(), ":",
					  sample.token.column(), " file#", sample.token.file_index());
		}
	}

	if (report.samples.size() < total_violations) {
		FLASH_LOG(General, Error,
				  "  ... ", (total_violations - report.samples.size()),
				  " additional post-parse boundary sample(s) omitted");
	}

	if (has_fold_violation) {
		std::string message = "unexpanded FoldExpressionNode reached semantic analysis after parsing/template substitution";
		if (first_fold_sample && first_fold_sample->token.line() > 0) {
			message += " near line " + std::to_string(first_fold_sample->token.line()) +
					   ":" + std::to_string(first_fold_sample->token.column());
		}
		appendPostParseBoundarySampleDetails(message, first_fold_sample);
		throw InternalError(message);
	}

	if (has_pack_violation) {
		std::string message =
			"unsupported PackExpansionExprNode reached semantic analysis; pack expansion should have been eliminated during template substitution";
		if (first_pack_sample && first_pack_sample->token.line() > 0) {
			message += " near line " + std::to_string(first_pack_sample->token.line()) +
					   ":" + std::to_string(first_pack_sample->token.column());
		}
		appendPostParseBoundarySampleDetails(message, first_pack_sample);
		throw InternalError(message);
	}
}
} // namespace

class PostParseSemanticNormalizer {
public:
	explicit PostParseSemanticNormalizer(SemanticAnalysis& owner)
		: owner_(owner) {
	}

	void run() {
		Parser& attached_parser = owner_.parser();
		if (owner_.lifecycle_state_ != SemanticAnalysis::LifecycleState::ParserAttached) {
			throw InternalError("SemanticAnalysis::run() requires attached parser in ParserAttached state");
		}
		owner_.lifecycle_state_ = SemanticAnalysis::LifecycleState::PostParseNormalizationStarted;
		attached_parser.clearPendingSemanticRoots();

		const auto& nodes = attached_parser.get_nodes();
		const size_t initial_root_count = nodes.size();
		owner_.stats_.total_roots = initial_root_count;

		FLASH_LOG(General, Debug, "SemanticAnalysis: starting pass over ", initial_root_count, " top-level nodes");
		logPostParseBoundaryReport(PostParseBoundaryChecker{}.run(nodes));

		for (size_t root_index = 0; root_index < initial_root_count; ++root_index) {
			ASTNode node = attached_parser.get_nodes()[root_index];
			owner_.normalizeTopLevelNode(node);
		}

		normalizePendingSemanticRoots();

		// Materialize any lazy members sema marked ODR-used before codegen starts.
		if (owner_.drainLazyMemberRegistry() > 0) {
			normalizePendingSemanticRoots();
		}
		owner_.resolvePendingReceiverCallAnnotations();
		if (owner_.drainLazyMemberRegistry() > 0) {
			normalizePendingSemanticRoots();
			owner_.resolvePendingReceiverCallAnnotations();
		}

		owner_.resolveRemainingAutoReturns();

		// Retry any copy-init converting-constructor annotations that were deferred
		// because the init-expression type was not yet available (e.g. calls to lazy
		// auto-return functions that were materialized during drainLazyMemberRegistry).
		// Auto-return types are now fully resolved so the retry will succeed.
		owner_.resolvePendingCopyInitAnnotations();
		owner_.finalizeCodegenReadyTypes();
		owner_.finalizeImplicitDefaultConstructors();

		FLASH_LOG(General, Debug, "SemanticAnalysis: pass complete - ",
				  owner_.stats_.roots_visited, " roots visited, ",
				  owner_.stats_.expressions_visited, " expressions, ",
				  owner_.stats_.statements_visited, " statements, ",
				  owner_.stats_.canonical_types_interned, " canonical types, ",
				  owner_.stats_.direct_call_unresolved_after_lookup, " direct-call lookup terminals, ",
				  owner_.stats_.direct_call_unresolved_after_overload, " direct-call overload terminals");
		owner_.lifecycle_state_ = SemanticAnalysis::LifecycleState::PostParseNormalizationCompleted;
	}

	size_t normalizePendingSemanticRoots() {
		size_t normalized_root_count = 0;

		while (true) {
			std::vector<ASTNode> pending_roots = owner_.parser().takePendingSemanticRoots();
			if (pending_roots.empty()) {
				break;
			}

			owner_.stats_.total_roots += pending_roots.size();
			logPostParseBoundaryReport(PostParseBoundaryChecker{}.run(pending_roots));

			for (const ASTNode& pending_root : pending_roots) {
				if (!pending_root.has_value()) {
					continue;
				}

				owner_.normalizeTopLevelNode(pending_root);
				ASTNode root_handle_for_auto_return_resolution = pending_root;
				owner_.resolveRemainingAutoReturnsInNode(root_handle_for_auto_return_resolution);
				++normalized_root_count;
			}
		}

		return normalized_root_count;
	}

private:
	SemanticAnalysis& owner_;
};

// --- SemanticAnalysis ---

ParserSemanticServices::ParserSemanticServices(SemanticAnalysis& owner)
	: owner_(&owner) {
}

size_t ParserSemanticServices::normalizePendingSemanticRoots() {
	requireParserSemanticServicesAttachment(*owner_, "normalizePendingSemanticRoots");
	return owner_->normalizePendingSemanticRoots();
}

std::optional<TypeSpecifierNode> ParserSemanticServices::getExpressionType(const ASTNode& node) const {
	return owner_->getExpressionType(node);
}

SemanticExprInfo ParserSemanticServices::getExpressionSemantics(const ASTNode& node) const {
	return owner_->expressionSemantics(node);
}

const SemanticLambdaConversionFact* ParserSemanticServices::getLambdaClosureConversion(const ASTNode& node) const {
	return owner_->getPublishedLambdaClosureConversion(node);
}

const SemanticLambdaConversionFact* ParserSemanticServices::findLambdaClosureConversion(TypeIndex closure_type_index) const {
	return owner_->findPublishedLambdaClosureConversion(closure_type_index);
}

ValueCategory ParserSemanticServices::getExpressionValueCategory(const ASTNode& node) const {
	return owner_->expressionValueCategory(node);
}

TypeSpecifierNode ParserSemanticServices::applyDecltypeAutoReturnValueCategory(
	const ASTNode& expression,
	TypeSpecifierNode type) {
	requireParserSemanticServicesAttachment(
		*owner_,
		"applyDecltypeAutoReturnValueCategory");
	return owner_->applyDecltypeAutoReturnValueCategory(expression, std::move(type));
}

TypeSpecifierQueryResult ParserSemanticServices::getExpressionTypeQuery(const ASTNode& node) const {
	return owner_->getExpressionTypeQuery(node);
}

std::optional<TypeSpecifierNode> ParserSemanticServices::getExpressionTypeWithCategory(const ASTNode& node, ValueCategory category) const {
	TypeSpecifierQueryResult query = owner_->getExpressionTypeQuery(node);
	if (!query.hasValue()) {
		return std::nullopt;
	}
	TypeSpecifierNode type = *query.type;
	switch (category) {
		case ValueCategory::LValue:
			type.set_reference_qualifier(ReferenceQualifier::LValueReference);
			break;
		case ValueCategory::XValue:
			type.set_reference_qualifier(ReferenceQualifier::RValueReference);
			break;
		case ValueCategory::PRValue:
			type.set_reference_qualifier(ReferenceQualifier::None);
			break;
		default:
			throw InternalError("Unexpected semantic value category for published expression type");
	}
	return type;
}

std::optional<TypeSpecifierNode> ParserSemanticServices::getForwardingDeductionType(const ASTNode& node) const {
	return getExpressionTypeWithCategory(node, owner_->expressionSourceValueCategory(node));
}

TypeSpecifierQueryResult ParserSemanticServices::getOverloadResolutionArgTypeQuery(const ASTNode& arg) const {
	return owner_->getOverloadResolutionArgTypeQuery(arg);
}

std::optional<TypeSpecifierNode> ParserSemanticServices::getOverloadResolutionArgType(const ASTNode& arg) const {
	requireParserSemanticServicesAttachment(*owner_, "getOverloadResolutionArgType");
	return owner_->getOverloadResolutionArgType(arg);
}

ResolvedFunctionQueryResult ParserSemanticServices::getResolvedOpCallQuery(const void* key) const {
	return owner_->getResolvedOpCallQuery(key);
}

ResolvedFunctionQueryResult ParserSemanticServices::getResolvedOpCallQuery(const CallExprNode* key) const {
	return owner_->getResolvedOpCallQuery(key);
}

const FunctionDeclarationNode* ParserSemanticServices::getResolvedOpCall(const void* key) const {
	return owner_->getResolvedOpCall(key);
}

const FunctionDeclarationNode* ParserSemanticServices::getResolvedOpCall(const CallExprNode* key) const {
	return owner_->getResolvedOpCall(key);
}

void ParserSemanticServices::ensureCallableOperatorResolved(const CallExprNode& call_node) {
	owner_->ensureCallableOperatorResolved(call_node);
}

ResolvedFunctionQueryResult ParserSemanticServices::getResolvedOpSubscriptQuery(const ArraySubscriptNode* key) const {
	return owner_->getResolvedOpSubscriptQuery(key);
}

const FunctionDeclarationNode* ParserSemanticServices::getResolvedOpSubscript(const ArraySubscriptNode* key) const {
	return owner_->getResolvedOpSubscript(key);
}

ResolvedFunctionQueryResult ParserSemanticServices::getResolvedDirectCallQuery(const void* key) const {
	return owner_->getResolvedDirectCallQuery(key);
}

ResolvedFunctionQueryResult ParserSemanticServices::getResolvedDirectCallQuery(const CallExprNode* key) const {
	return owner_->getResolvedDirectCallQuery(key);
}

const FunctionDeclarationNode* ParserSemanticServices::getResolvedDirectCall(const void* key) const {
	return owner_->getResolvedDirectCall(key);
}

const FunctionDeclarationNode* ParserSemanticServices::getResolvedDirectCall(const CallExprNode* key) const {
	return owner_->getResolvedDirectCall(key);
}

std::optional<ASTNode> ParserSemanticServices::ensureMemberFunctionMaterialized(
	StringHandle struct_name,
	const FunctionDeclarationNode& function_decl) {
	requireParserSemanticServicesAttachment(*owner_, "ensureMemberFunctionMaterialized(function)");
	return owner_->ensureMemberFunctionMaterialized(struct_name, function_decl);
}

std::optional<ASTNode> ParserSemanticServices::ensureMemberFunctionMaterialized(
	StringHandle struct_name,
	const ConstructorDeclarationNode& ctor_decl) {
	requireParserSemanticServicesAttachment(*owner_, "ensureMemberFunctionMaterialized(constructor)");
	return owner_->ensureMemberFunctionMaterialized(struct_name, ctor_decl);
}

std::optional<ASTNode> ParserSemanticServices::ensureMemberFunctionMaterialized(
	StringHandle struct_name,
	StringHandle member_name,
	std::optional<bool> is_const_member) {
	requireParserSemanticServicesAttachment(*owner_, "ensureMemberFunctionMaterialized(name)");
	return owner_->ensureMemberFunctionMaterialized(struct_name, member_name, is_const_member);
}

bool ParserSemanticServices::tryInstantiateLazyStaticMember(
	StringHandle struct_name,
	StringHandle member_name) {
	requireParserSemanticServicesAttachment(*owner_, "tryInstantiateLazyStaticMember");
	return owner_->tryInstantiateLazyStaticMember(struct_name, member_name);
}

void ParserSemanticServices::markResolvedOperatorOverloadOdrUsed(
	const StructMemberFunction& member_overload) {
	owner_->markResolvedOperatorOverloadOdrUsed(member_overload);
}

std::span<const OdrUsedSpecialMember> ParserSemanticServices::odrUsedSpecialMembers() const {
	return owner_->odrUsedSpecialMembers();
}

bool ParserSemanticServices::isParserAttached() const {
	return owner_->isParserAttached();
}

bool ParserSemanticServices::hasPostParseNormalizationStarted() const {
	return owner_->hasPostParseNormalizationStarted();
}

bool ParserSemanticServices::hasPostParseNormalizationCompleted() const {
	return owner_->hasPostParseNormalizationCompleted();
}

SemanticAnalysis::SemanticAnalysis(CompileContext& context, SymbolTable& symbols)
	: context_(context), symbols_(symbols) {
	(void)context_;

	// Pre-intern the canonical bool type so tryAnnotateContextualBool avoids
	// repeated interning on every call.
	CanonicalTypeDesc bool_desc;
	bool_desc.type_index = nativeTypeIndex(TypeCategory::Bool);
	bool_type_id_ = type_context_.intern(bool_desc);

	if (FrontendContext* active_context = FrontendContext::active()) {
		active_context->setSemanticAnalysis(this);
	}
}

SemanticAnalysis::~SemanticAnalysis() {
	if (FrontendContext* active_context = FrontendContext::active();
		active_context != nullptr && active_context->semanticAnalysis() == this) {
		active_context->setSemanticAnalysis(nullptr);
	}
}

void SemanticAnalysis::attachParser(Parser& parser) {
	if (lifecycle_state_ != LifecycleState::ParserDetached) {
		throw InternalError("SemanticAnalysis::attachParser called after initialization");
	}
	parser_ = &parser;
	lifecycle_state_ = LifecycleState::ParserAttached;
}

bool SemanticAnalysis::hasPostParseNormalizationStarted() const {
	return lifecycle_state_ == LifecycleState::PostParseNormalizationStarted ||
		   lifecycle_state_ == LifecycleState::PostParseNormalizationCompleted;
}

bool SemanticAnalysis::hasPostParseNormalizationCompleted() const {
	return lifecycle_state_ == LifecycleState::PostParseNormalizationCompleted;
}

Parser& SemanticAnalysis::parser() {
	if (parser_ == nullptr) {
		throw InternalError("SemanticAnalysis parser attachment is missing");
	}
	return *parser_;
}

const Parser& SemanticAnalysis::parser() const {
	if (parser_ == nullptr) {
		throw InternalError("SemanticAnalysis parser attachment is missing");
	}
	return *parser_;
}

void SemanticAnalysis::run() {
	PostParseSemanticNormalizer(*this).run();
}

size_t SemanticAnalysis::normalizePendingSemanticRoots() {
	return PostParseSemanticNormalizer(*this).normalizePendingSemanticRoots();
}

std::vector<ASTNode> SemanticAnalysis::normalizeGenericLambdaParams(
	std::span<const ASTNode> parameter_nodes,
	std::span<const std::pair<size_t, TypeSpecifierNode>> deduced_types) const {
	if (deduced_types.empty()) {
		return std::vector<ASTNode>(parameter_nodes.begin(), parameter_nodes.end());
	}

	std::vector<ASTNode> resolved_nodes;
	resolved_nodes.reserve(parameter_nodes.size());

	for (size_t index = 0; index < parameter_nodes.size(); ++index) {
		const ASTNode& param_node = parameter_nodes[index];
		if (!param_node.is<DeclarationNode>()) {
			resolved_nodes.push_back(param_node);
			continue;
		}

		const TypeSpecifierNode* deduced_type = nullptr;
		for (const auto& [deduced_index, type_node] : deduced_types) {
			if (deduced_index == index) {
				deduced_type = &type_node;
				break;
			}
		}

		if (!deduced_type) {
			resolved_nodes.push_back(param_node);
			continue;
		}

		const DeclarationNode& param_decl = param_node.as<DeclarationNode>();
		DeclarationNode& resolved_decl = gChunkedAnyStorage.emplace_back<DeclarationNode>(param_decl);
		resolved_decl.set_type_node(*deduced_type);
		resolved_nodes.push_back(ASTNode::emplace_node<DeclarationNode>(resolved_decl));
	}

	return resolved_nodes;
}

void SemanticAnalysis::registerOuterTemplateBindingsInScope(const FunctionDeclarationNode& func) {
	if (!func.has_outer_template_bindings()) {
		return;
	}

	const auto& param_names = func.outer_template_param_names();
	const auto& param_args = func.outer_template_args();
	const size_t binding_count = std::min(param_names.size(), param_args.size());
	for (size_t i = 0; i < binding_count; ++i) {
		const StringHandle param_name = param_names[i];
		if (!param_name.isValid()) {
			continue;
		}

		const CanonicalTypeDesc desc = canonicalTypeDescFromTemplateArgInfo(param_args[i]);
		if (desc.category() == TypeCategory::Invalid) {
			continue;
		}

		addLocalType(param_name, type_context_.intern(desc));
	}
}

void SemanticAnalysis::registerOuterTemplateBindingsInScope(const LambdaExpressionNode& lambda) {
	if (!lambda.has_outer_template_bindings()) {
		return;
	}

	TemplateParamNameVector param_names;
	TemplateArgInfoVector param_args;
	populateTemplateEnvironmentLegacyViews(TemplateEnvironmentSnapshot{lambda.outer_template_environment_snapshot()}, param_names, param_args);
	const size_t binding_count = std::min(param_names.size(), param_args.size());
	for (size_t i = 0; i < binding_count; ++i) {
		const StringHandle param_name = param_names[i];
		if (!param_name.isValid()) {
			continue;
		}

		const CanonicalTypeDesc desc = canonicalTypeDescFromTemplateArgInfo(param_args[i]);
		if (desc.category() == TypeCategory::Invalid) {
			continue;
		}

		addLocalType(param_name, type_context_.intern(desc));
	}
}

void SemanticAnalysis::registerOuterTemplateBindingsInScope(const LambdaInfo& lambda_info) {
	TemplateParamNameVector param_names;
	TemplateArgInfoVector param_args;
	if (hasTemplateEnvironmentSnapshotBindings(lambda_info.outer_template_environment_snapshot)) {
		populateTemplateEnvironmentLegacyViews(
			lambda_info.outer_template_environment_snapshot,
			param_names,
			param_args);
	} else {
		param_names = lambda_info.outer_template_param_names;
		param_args = lambda_info.outer_template_args;
	}
	const size_t binding_count = std::min(param_names.size(), param_args.size());
	for (size_t i = 0; i < binding_count; ++i) {
		const StringHandle param_name = param_names[i];
		if (!param_name.isValid()) {
			continue;
		}

		const CanonicalTypeDesc desc = canonicalTypeDescFromTemplateArgInfo(param_args[i]);
		if (desc.category() == TypeCategory::Invalid) {
			continue;
		}

		addLocalType(param_name, type_context_.intern(desc));
	}

	for (const auto& [param_index, type_node] : lambda_info.deduced_auto_types) {
		if (param_index >= lambda_info.parameter_nodes.size()) {
			continue;
		}
		const ASTNode& param_node = lambda_info.parameter_nodes[param_index];
		if (!param_node.is<DeclarationNode>()) {
			continue;
		}
		const TypeSpecifierNode& original_type = param_node.as<DeclarationNode>().type_specifier_node();
		const std::string_view original_name = original_type.token().value();
		if (original_name.empty()) {
			continue;
		}
		const bool is_own_template_param = std::any_of(
			lambda_info.own_template_param_names.begin(),
			lambda_info.own_template_param_names.end(),
			[&](StringHandle template_param_name) {
				return StringTable::getStringView(template_param_name) == original_name;
			});
		if (!is_own_template_param) {
			continue;
		}
		const CanonicalTypeId type_id = canonicalizeType(type_node);
		if (type_id) {
			addLocalType(StringTable::getOrInternStringHandle(original_name), type_id);
		}
	}
}

void SemanticAnalysis::registerOuterTemplateBindingsInScope(const StructDeclarationNode& decl) {
	if (!decl.has_outer_template_bindings()) {
		return;
	}

	TemplateParamNameVector param_names;
	TemplateArgInfoVector param_args;
	populateTemplateEnvironmentLegacyViews(TemplateEnvironmentSnapshot{decl.outer_template_environment_snapshot()}, param_names, param_args);
	const size_t binding_count = std::min(param_names.size(), param_args.size());
	for (size_t i = 0; i < binding_count; ++i) {
		const StringHandle param_name = param_names[i];
		if (!param_name.isValid()) {
			continue;
		}

		const CanonicalTypeDesc desc = canonicalTypeDescFromTemplateArgInfo(param_args[i]);
		if (desc.category() == TypeCategory::Invalid) {
			continue;
		}

		addLocalType(param_name, type_context_.intern(desc));
	}
}

void SemanticAnalysis::registerOuterTemplateBindingsInScope(const VariableDeclarationNode& var) {
	if (!var.has_outer_template_bindings()) {
		return;
	}

	TemplateParamNameVector param_names;
	TemplateArgInfoVector param_args;
	populateTemplateEnvironmentLegacyViews(TemplateEnvironmentSnapshot{var.outer_template_environment_snapshot()}, param_names, param_args);
	const size_t binding_count = std::min(param_names.size(), param_args.size());
	for (size_t i = 0; i < binding_count; ++i) {
		const StringHandle param_name = param_names[i];
		if (!param_name.isValid()) {
			continue;
		}

		const CanonicalTypeDesc desc = canonicalTypeDescFromTemplateArgInfo(param_args[i]);
		if (desc.category() == TypeCategory::Invalid) {
			continue;
		}

		addLocalType(param_name, type_context_.intern(desc));
	}
}

void SemanticAnalysis::registerOuterTemplateBindingsInScope(const ConstructorDeclarationNode& ctor) {
	if (!ctor.has_outer_template_bindings()) {
		return;
	}

	TemplateParamNameVector param_names;
	TemplateArgInfoVector param_args;
	populateTemplateEnvironmentLegacyViews(TemplateEnvironmentSnapshot{ctor.outer_template_environment_snapshot()}, param_names, param_args);
	const size_t binding_count = std::min(param_names.size(), param_args.size());
	for (size_t i = 0; i < binding_count; ++i) {
		const StringHandle param_name = param_names[i];
		if (!param_name.isValid()) {
			continue;
		}

		const CanonicalTypeDesc desc = canonicalTypeDescFromTemplateArgInfo(param_args[i]);
		if (desc.category() == TypeCategory::Invalid) {
			continue;
		}

		addLocalType(param_name, type_context_.intern(desc));
	}
}

void SemanticAnalysis::registerOuterTemplateBindingsInScope(const DestructorDeclarationNode& dtor) {
	if (!dtor.has_outer_template_bindings()) {
		return;
	}

	TemplateParamNameVector param_names;
	TemplateArgInfoVector param_args;
	populateTemplateEnvironmentLegacyViews(TemplateEnvironmentSnapshot{dtor.outer_template_environment_snapshot()}, param_names, param_args);
	const size_t binding_count = std::min(param_names.size(), param_args.size());
	for (size_t i = 0; i < binding_count; ++i) {
		const StringHandle param_name = param_names[i];
		if (!param_name.isValid()) {
			continue;
		}

		const CanonicalTypeDesc desc = canonicalTypeDescFromTemplateArgInfo(param_args[i]);
		if (desc.category() == TypeCategory::Invalid) {
			continue;
		}

		addLocalType(param_name, type_context_.intern(desc));
	}
}

std::optional<TypeSpecifierNode> tryDeduceLambdaConversionReturnType(
	const LambdaExpressionNode& lambda, std::span<const TypeSpecifierNode> parameter_types,
	std::span<const std::optional<TypeSpecifierNode>> explicit_template_arguments) {
	FrontendContext* active_context = FrontendContext::active();
	SemanticAnalysis* semantic_analysis = active_context != nullptr ? active_context->semanticAnalysis() : nullptr;
	if (semantic_analysis == nullptr) {
		return std::nullopt;
	}
	return semantic_analysis->deduceLambdaConversionReturnType(lambda, parameter_types, explicit_template_arguments);
}

std::optional<TypeSpecifierNode> SemanticAnalysis::deduceLambdaConversionReturnType(
	const LambdaExpressionNode& lambda, std::span<const TypeSpecifierNode> parameter_types,
	std::span<const std::optional<TypeSpecifierNode>> explicit_template_arguments) {
	TypeCategory placeholder_type = TypeCategory::Auto;
	if (lambda.return_type().has_value() && lambda.return_type()->is<TypeSpecifierNode>()) {
		const TypeSpecifierNode& declared_return = lambda.return_type()->as<TypeSpecifierNode>();
		if (!isPlaceholderAutoType(declared_return.type())) {
			return declared_return;
		}
		placeholder_type = declared_return.type();
	}
	if (parameter_types.size() != lambda.parameters().size()) {
		return std::nullopt;
	}
	// A return expression may itself select a lambda conversion. Keep the
	// deduction re-entrant-safe instead of recursing through the same lambda.
	if (!lambda_conversion_return_deductions_.insert(lambda.lambda_id()).second) {
		return std::nullopt;
	}
	auto deduction_guard = ScopeGuard([this, &lambda]() {
		lambda_conversion_return_deductions_.erase(lambda.lambda_id());
	});

	std::vector<std::pair<size_t, TypeSpecifierNode>> deduced_types;
	deduced_types.reserve(parameter_types.size());
	for (size_t index = 0; index < parameter_types.size(); ++index) {
		deduced_types.emplace_back(index, parameter_types[index]);
	}
	const std::vector<ASTNode> resolved_params = normalizeGenericLambdaParams(lambda.parameters(), deduced_types);

	symbols_.enter_scope(ScopeType::Function);
	pushScope();
	auto scope_guard = ScopeGuard([this]() {
		popScope();
		symbols_.exit_scope();
	});
	registerOuterTemplateBindingsInScope(lambda);
	const auto lambda_template_params = lambda.template_params();
	const size_t explicit_binding_count = std::min(lambda_template_params.size(), explicit_template_arguments.size());
	for (size_t index = 0; index < explicit_binding_count; ++index) {
		if (!explicit_template_arguments[index].has_value()) {
			continue;
		}
		const StringHandle template_param_name = StringTable::getOrInternStringHandle(lambda_template_params[index]);
		if (template_param_name.isValid()) {
			addLocalType(template_param_name, canonicalizeType(*explicit_template_arguments[index]));
		}
	}
	for (const ASTNode& param_node : resolved_params) {
		if (!param_node.is<DeclarationNode>()) {
			continue;
		}
		const DeclarationNode& param_decl = param_node.as<DeclarationNode>();
		symbols_.insert(param_decl.identifier_token().value(), param_node);
		TypeSpecifierNode param_type = param_decl.type_specifier_node();
		applyDeclarationArrayBoundsToTypeSpec(param_decl, param_type, *this);
		const StringHandle param_name = param_decl.identifier_token().handle();
		if (param_name.isValid()) {
			addLocalType(param_name, canonicalizeType(param_type));
		}
	}
	// This is a viability probe, not the lowering pass. Keep the probed branch
	// decisions out of the shared lambda body; the selected specialization's
	// normalization records its own decisions before IR consumes them.
	std::unordered_map<const IfStatementNode*, bool> probe_if_constexpr_decisions;
	return deducePlaceholderReturnType(lambda.body(), placeholder_type, &probe_if_constexpr_decisions);
}

std::optional<bool> tryEvaluateLambdaConversionConstraints(
	const LambdaExpressionNode& lambda,
	std::span<const std::optional<TypeSpecifierNode>> explicit_template_arguments) {
	FrontendContext* active_context = FrontendContext::active();
	SemanticAnalysis* semantic_analysis = active_context != nullptr ? active_context->semanticAnalysis() : nullptr;
	if (semantic_analysis == nullptr) {
		return std::nullopt;
	}
	return semantic_analysis->lambdaConversionConstraintsSatisfied(lambda, explicit_template_arguments);
}

bool SemanticAnalysis::lambdaConversionConstraintsSatisfied(
	const LambdaExpressionNode& lambda,
	std::span<const std::optional<TypeSpecifierNode>> explicit_template_arguments) {
	if (!lambda.has_requires_clause()) {
		return true;
	}
	if (!lambda.requires_clause()->is<RequiresClauseNode>()) {
		return false;
	}
	const auto lambda_template_params = lambda.template_params();
	if (explicit_template_arguments.size() != lambda_template_params.size()) {
		return false;
	}
	TemplateParamNameViewVector parameter_names;
	TemplateParameterVector template_params;
	TemplateArgumentVector template_arguments;
	parameter_names.reserve(lambda_template_params.size());
	template_params.reserve(lambda_template_params.size());
	template_arguments.reserve(lambda_template_params.size());
	for (size_t index = 0; index < lambda_template_params.size(); ++index) {
		if (!explicit_template_arguments[index].has_value()) {
			return false;
		}
		const StringHandle parameter_name = StringTable::getOrInternStringHandle(lambda_template_params[index]);
		parameter_names.push_back(lambda_template_params[index]);
		template_params.push_back(TemplateParameterNode(parameter_name, lambda.lambda_token()));
		template_arguments.push_back(TemplateTypeArg(*explicit_template_arguments[index]));
	}
	const RequiresClauseNode& requires_clause = lambda.requires_clause()->as<RequiresClauseNode>();
	return evaluateConstraint(
		requires_clause.constraint_expr(), template_arguments, parameter_names, parser(), template_params).satisfied();
}

void SemanticAnalysis::normalizeInstantiatedLambdaBody(LambdaInfo& lambda_info) {
	if (!lambda_info.lambda_body.has_value()) {
		return;
	}

	if (lambda_info.is_generic && lambda_info.deduced_auto_types.empty()) {
		return;
	}

	bool body_already_normalized = false;
	if (lambda_info.is_generic) {
		if (lambda_info.normalized_deduced_auto_types_generation == lambda_info.deduced_auto_types_generation) {
			return;
		}

		lambda_info.resolved_param_nodes = normalizeGenericLambdaParams(
			lambda_info.parameter_nodes,
			lambda_info.deduced_auto_types);
	} else {
		const void* non_generic_body_key = lambda_info.lambda_body.raw_pointer();
		if (normalized_ast_nodes_.count(non_generic_body_key) > 0) {
			// A deduced return type can still be a placeholder even after the body
			// was normalized (for example `return &value;`). Keep going so sema
			// can deduce the actual return type, but do not normalize the body twice.
			body_already_normalized = true;
			if (!isPlaceholderAutoType(lambda_info.return_type_index.category())) {
				return;
			}
		} else {
			normalized_ast_nodes_.insert(non_generic_body_key);
		}
	}

	const auto& param_nodes = lambda_info.resolved_param_nodes.empty()
								  ? lambda_info.parameter_nodes
								  : lambda_info.resolved_param_nodes;

	symbols_.enter_scope(ScopeType::Function);
	pushScope();
	auto cleanup = ScopeGuard([&]() {
		popScope();
		symbols_.exit_scope();
	});
	registerOuterTemplateBindingsInScope(lambda_info);

	for (const auto& param_node : param_nodes) {
		if (!param_node.is<DeclarationNode>()) {
			continue;
		}

		const auto& param_decl = param_node.as<DeclarationNode>();
		symbols_.insert(param_decl.identifier_token().value(), param_node);

		const ASTNode& param_type_node = param_decl.type_node();
		if (param_type_node.is<TypeSpecifierNode>()) {
			TypeSpecifierNode param_type = param_type_node.as<TypeSpecifierNode>();
			applyDeclarationArrayBoundsToTypeSpec(param_decl, param_type, *this);
			const CanonicalTypeId tid = canonicalizeType(param_type);
			const StringHandle pname = param_decl.identifier_token().handle();
			if (pname.isValid()) {
				addLocalType(pname, tid);
			}
		}
	}

	for (const auto& capture_decl_node : lambda_info.captured_var_decls) {
		if (const DeclarationNode* capture_decl = get_decl_from_symbol(capture_decl_node)) {
			ASTNode symbol_node = capture_decl_node.is<DeclarationNode>()
									  ? capture_decl_node
									  : ASTNode::emplace_node<DeclarationNode>(*capture_decl);
			symbols_.insert(capture_decl->identifier_token().value(), symbol_node);
			{
				TypeSpecifierNode capture_type = capture_decl->type_specifier_node();
				applyDeclarationArrayBoundsToTypeSpec(*capture_decl, capture_type, *this);
				const CanonicalTypeId tid = canonicalizeType(capture_type);
				const StringHandle name = capture_decl->identifier_token().handle();
				if (name.isValid()) {
					addLocalType(name, tid);
				}
			}
		}
	}
	// Evaluate the body even when the conversion already supplied a concrete
	// return type: lowering needs this specialization's if constexpr decisions,
	// not the decisions left by the last conversion viability probe.
	std::optional<TypeSpecifierNode> deduced_type =
		deducePlaceholderReturnType(lambda_info.lambda_body, lambda_info.returnType(), &lambda_info.if_constexpr_decisions);
	if (isPlaceholderAutoType(lambda_info.return_type_index.category()) && deduced_type.has_value()) {
		lambda_info.return_type_index = deduced_type->type_index().withCategory(deduced_type->type());
		lambda_info.return_pointer_depth = static_cast<int>(deduced_type->runtime_pointer_depth());
		lambda_info.return_type_specifier = *deduced_type;
		lambda_info.has_return_type_specifier = true;
		lambda_info.return_value_mode = ReturnValueMode::None;
		if (deduced_type->pointer_depth() > 0) {
			lambda_info.return_value_mode |= ReturnValueMode::Pointer;
		}
		if (deduced_type->is_reference() || deduced_type->is_rvalue_reference()) {
			lambda_info.return_value_mode |= ReturnValueMode::Reference;
			lambda_info.return_ref_qualifier = deduced_type->reference_qualifier();
		}
		if (deduced_type->is_function_pointer() || deduced_type->has_function_signature()) {
			lambda_info.return_value_mode |= ReturnValueMode::FunctionPointer;
		}
		int deduced_size = getTypeSpecSizeBits(*deduced_type);
		lambda_info.return_size = lambda_info.returnsReference() ? 64 : deduced_size;
	}

	SemanticContext lambda_ctx;
	if (!isPlaceholderAutoType(lambda_info.return_type_index.category())) {
		TypeSpecifierNode lambda_return_type(
			lambda_info.return_type_index.withCategory(lambda_info.returnType()),
			lambda_info.return_size,
			lambda_info.lambda_token,
			CVQualifier::None,
			ReferenceQualifier::None);
		if (lambda_info.returnsReference()) {
			lambda_return_type.set_reference_qualifier(lambda_info.return_ref_qualifier);
			lambda_return_type.set_size_in_bits(64);
		}
		lambda_ctx.current_function_return_type_id = canonicalizeType(lambda_return_type);
	}
	if (!body_already_normalized) {
		normalizeStatement(lambda_info.lambda_body, lambda_ctx);
	}
	const Token& lambda_owner_token = lambda_info.lambda_token;
	const NrvoReturnShape lambda_return_shape{lambda_info.return_type_index, lambda_info.returnType(),
		static_cast<uint8_t>(lambda_info.return_ref_qualifier == ReferenceQualifier::RValueReference ? 2 : (lambda_info.returnsReference() ? 1 : 0))};
	publishNrvoFact(lambda_info.lambda_body, NrvoFactKey{
		lambda_owner_token.file_index(), lambda_owner_token.line(), lambda_owner_token.column(),
		lambda_info.return_type_index.index()}, lambda_return_shape);
	if (lambda_info.is_generic) {
		normalized_ast_nodes_.insert(lambda_info.lambda_body.raw_pointer());
	}
	lambda_info.normalized_deduced_auto_types_generation = lambda_info.deduced_auto_types_generation;
}

ASTNode SemanticAnalysis::normalizeRangedForLoopDecl(const VariableDeclarationNode& original_var_decl,
													 const TypeSpecifierNode& deduced_type) const {
	return resolveRangedForLoopDeclNode(original_var_decl, deduced_type);
}

ASTNode SemanticAnalysis::normalizeRangedForLoopDecl(const VariableDeclarationNode& original_var_decl,
													 const TypeSpecifierNode& range_type,
													 const TypeSpecifierNode& begin_return_type,
													 const FunctionDeclarationNode* dereference_func) const {
	if (!isPlaceholderAutoType(original_var_decl.declaration().type_specifier_node().type())) {
		return original_var_decl.declaration_node();
	}

	if (begin_return_type.runtime_pointer_depth() > 0) {
		TypeSpecifierNode deduced_loop_type = begin_return_type;
		deduced_loop_type.remove_pointer_level();
		return resolveRangedForLoopDeclNode(original_var_decl, deduced_loop_type);
	}

	if (dereference_func) {
		TypeSpecifierNode deduced_loop_type = dereference_func->decl_node().type_specifier_node();
		deduced_loop_type.set_reference_qualifier(ReferenceQualifier::None);
		return resolveRangedForLoopDeclNode(original_var_decl, deduced_loop_type);
	}

	throw InternalError(std::string(StringBuilder()
										.append("Could not deduce range-for element type from iterator type '")
										.append(begin_return_type.getReadableString())
										.append("' for range type '")
										.append(range_type.getReadableString())
										.append("'")
										.commit()));
}

ASTNode SemanticAnalysis::normalizeRangedForLoopDecl(const RangedForStatementNode& stmt) {
	auto& mutable_stmt = const_cast<RangedForStatementNode&>(stmt);
	mutable_stmt.set_resolved_range_type(std::nullopt);
	mutable_stmt.set_resolved_dereference_function(nullptr);
	mutable_stmt.set_resolved_member_begin_function(nullptr);
	mutable_stmt.set_resolved_member_end_function(nullptr);
	mutable_stmt.set_resolved_begin_is_const(false);
	mutable_stmt.set_resolved_adl_begin_function(nullptr);
	mutable_stmt.set_resolved_adl_end_function(nullptr);
	mutable_stmt.set_resolved_comparison_target({}, false);
	auto prepare_comparison = [&](const FunctionDeclarationNode& begin_decl, const FunctionDeclarationNode& end_decl) {
		auto iterator_object_type = [](const TypeSpecifierNode& return_type) {
			TypeSpecifierNode object = return_type;
			if (object.runtime_pointer_depth() == 0) {
				object.set_cv_qualifier(CVQualifier::None);
			}
			object.set_reference_qualifier(ReferenceQualifier::LValueReference);
			return object;
		};
		const TypeSpecifierNode begin_object_type = iterator_object_type(begin_decl.decl_node().type_specifier_node());
		const TypeSpecifierNode end_object_type = iterator_object_type(end_decl.decl_node().type_specifier_node());
		Token comparison_token(Token::Type::Operator, "!="sv, stmt.for_token().line(), stmt.for_token().column(), stmt.for_token().file_index());
		BinaryOperatorNode comparison(comparison_token, ASTNode{}, ASTNode{});
		OperatorOverloadResult overload = findBinaryOperatorOverloadWithFreeFunction(
			begin_object_type, end_object_type, OverloadableOperator::NotEqual, gSymbolTable, nullptr, nullptr);
		bool negate_equality = false;
		if (!overload.has_match && !overload.is_ambiguous) {
			overload = findBinaryOperatorOverloadWithFreeFunction(
				begin_object_type, end_object_type, OverloadableOperator::Equal, gSymbolTable, nullptr, nullptr);
			negate_equality = overload.has_match && !overload.is_ambiguous;
		}
		if (overload.is_ambiguous) {
			throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::AmbiguousOperatorOverload, DiagnosticSeverity::Error,
				SourceLocation::fromToken(stmt.for_token()), "ambiguous range-for iterator comparison", {});
		}
		if (!overload.has_match) {
			return;
		}
		if (overload.is_free_function) {
			comparison.set_resolved_free_function_operator_overload(overload.free_function_overload);
		} else {
			comparison.set_resolved_member_operator_overload(overload.member_overload, overload.declaring_type);
			markResolvedOperatorOverloadOdrUsed(*overload.member_overload);
		}
		comparison.set_recorded_equality_rewrite_negate(negate_equality);
		(void)ensureBinaryOperatorCallTarget(comparison);
		mutable_stmt.set_resolved_comparison_target(comparison.resolved_operator_call_target(), negate_equality);
	};

	const ASTNode loop_var_decl = stmt.get_loop_variable_decl();
	if (!loop_var_decl.is<VariableDeclarationNode>()) {
		return loop_var_decl;
	}

	const VariableDeclarationNode& original_var_decl = loop_var_decl.as<VariableDeclarationNode>();
	const ASTNode range_expr = stmt.get_range_expression();
	std::optional<TypeSpecifierNode> range_type;
	if (range_expr.is<ExpressionNode>() &&
		std::holds_alternative<IdentifierNode>(range_expr.as<ExpressionNode>())) {
		const auto& range_ident = std::get<IdentifierNode>(range_expr.as<ExpressionNode>());
		const std::optional<ASTNode> range_symbol = symbols_.lookup(range_ident.name());
		if (range_symbol.has_value()) {
			if (const DeclarationNode* range_decl_ptr = get_decl_from_symbol(*range_symbol)) {
				range_type = range_decl_ptr->type_specifier_node();
			}
		}
	}
	if (!range_type.has_value()) {
		const CanonicalTypeId range_type_id = inferExpressionType(range_expr);
		if (!range_type_id) {
			return original_var_decl.declaration_node();
		}
		range_type = materializeTypeSpecifier(type_context_.get(range_type_id));
	}
	mutable_stmt.set_resolved_range_type(range_type);

	if (range_type->is_array()) {
		return resolveRangedForLoopDeclNode(original_var_decl, *range_type);
	}
	{
		TypeSpecifierNode element_type;
		size_t element_count = 0;
		if (tryGetOrderedArrayObjectElement(*range_type, element_type, element_count) && element_count > 0) {
			const int element_size_bits = getTypeSpecSizeBits(element_type);
			if (element_size_bits > 0) {
				element_type.set_size_in_bits(element_size_bits);
			}
			return resolveRangedForLoopDeclNode(original_var_decl, element_type);
		}
	}

	if (range_type->category() != TypeCategory::Struct) {
		return original_var_decl.declaration_node();
	}

	const TypeInfo* range_type_info = tryGetTypeInfo(range_type->type_index());
	const StructTypeInfo* struct_info = range_type_info ? range_type_info->getStructInfo() : nullptr;
	if (!struct_info) {
		return original_var_decl.declaration_node();
	}

	const StructMemberFunction* begin_func = struct_info->findMemberFunction("begin"sv);
	const StructMemberFunction* end_func = struct_info->findMemberFunction("end"sv);
	bool has_member_begin = begin_func && begin_func->function_decl.is<FunctionDeclarationNode>();
	bool has_member_end = end_func && end_func->function_decl.is<FunctionDeclarationNode>();
	if (!has_member_begin && !has_member_end) {
		std::vector<TypeSpecifierNode> adl_arg_types;
		TypeSpecifierNode range_arg = *range_type;
		range_arg.set_reference_qualifier(ReferenceQualifier::LValueReference);
		adl_arg_types.push_back(range_arg);
		auto adl_begin = symbols_.lookup_adl("begin", adl_arg_types);
		auto adl_end = symbols_.lookup_adl("end", adl_arg_types);
		if (!adl_begin.empty() && !adl_end.empty()) {
			auto begin_res =
				resolve_overload_with_argument_nodes(adl_begin, adl_arg_types, std::span<const ASTNode>{});
			auto end_res =
				resolve_overload_with_argument_nodes(adl_end, adl_arg_types, std::span<const ASTNode>{});
			if (begin_res.has_match && !begin_res.is_ambiguous &&
				end_res.has_match && !end_res.is_ambiguous &&
				begin_res.selected_overload->is<FunctionDeclarationNode>() &&
				end_res.selected_overload->is<FunctionDeclarationNode>()) {
				const auto& adl_begin_decl = begin_res.selected_overload->as<FunctionDeclarationNode>();
				const auto& adl_end_decl = end_res.selected_overload->as<FunctionDeclarationNode>();
				prepare_comparison(adl_begin_decl, adl_end_decl);
				mutable_stmt.set_resolved_adl_begin_function(&adl_begin_decl);
				mutable_stmt.set_resolved_adl_end_function(&adl_end_decl);
				const TypeSpecifierNode& begin_return_type = adl_begin_decl.decl_node().type_specifier_node();
				const FunctionDeclarationNode* dereference_func = nullptr;
				if (begin_return_type.runtime_pointer_depth() == 0) {
					// C++20 [stmt.ranged] materializes the iterator as
					// `auto __begin = begin-expr;`, so top-level cv/ref from the
					// begin-expression does not make the iterator object const.
					dereference_func = getRangeIteratorDereferenceFunctionForSema(begin_return_type, false);
				}
				mutable_stmt.set_resolved_dereference_function(dereference_func);
				return normalizeRangedForLoopDecl(original_var_decl, *range_type, begin_return_type, dereference_func);
			}
		}
		throw makeStructuredCompileError(
			context_.diagnostics(),
			DiagnosticId::RangeForBeginEndRequired,
			DiagnosticSeverity::Error,
			SourceLocation(),
			"range-based for loop requires type to either provide member begin()/end() methods or be used with free functions begin()/end() found via argument-dependent lookup",
			{});
	}

	if (!has_member_begin || !has_member_end) {
		throw makeStructuredCompileError(
			context_.diagnostics(),
			DiagnosticId::RangeForBeginEndRequired,
			DiagnosticSeverity::Error,
			SourceLocation(),
			!has_member_begin
				? "range-based for loop requires type to have a begin() method when member range access is selected"
				: "range-based for loop requires type to have an end() method when member range access is selected",
			{});
	}

	const auto& begin_func_decl = begin_func->function_decl.as<FunctionDeclarationNode>();
	const auto& end_func_decl = end_func->function_decl.as<FunctionDeclarationNode>();
	prepare_comparison(begin_func_decl, end_func_decl);
	mutable_stmt.set_resolved_member_begin_function(&begin_func_decl);
	mutable_stmt.set_resolved_member_end_function(&end_func_decl);
	mutable_stmt.set_resolved_begin_is_const(begin_func->is_const());

	// Phase 5 Slice G item #4 prep: range-for member begin/end calls are
	// lowered by codegen without flowing through
	// tryAnnotateCallArgConversionsImpl, so no sema site marks these lazy
	// members ODR-used. When the range is a concrete template instantiation,
	// pass-1 drain over the instantiated root is what currently materialises
	// them; once that pass-1 skip lands, we must emit the ODR-use marker
	// here. Mark both the selected const variant and the opposite variant
	// the registry actually holds (resolver may return pattern-const info).
	if (range_type_info->isTemplateInstantiation()) {
		auto& lazy_registry = LazyMemberInstantiationRegistry::getInstance();
		StringHandle owner_name = range_type_info->name();
		markLazyMemberOdrUsedForMatchingConstness(
			lazy_registry,
			owner_name,
			begin_func_decl);
		markLazyMemberOdrUsedForMatchingConstness(
			lazy_registry,
			owner_name,
			end_func_decl);
	}

	const TypeSpecifierNode& begin_return_type = begin_func_decl.decl_node().type_specifier_node();
	const FunctionDeclarationNode* dereference_func = nullptr;
	if (begin_return_type.runtime_pointer_depth() == 0) {
		// C++20 [stmt.ranged] lowers to `auto __begin = range.begin();`, so the
		// iterator object used for `*__begin` is not made const by a const range
		// object or const-qualified begin() member function.
		dereference_func = getRangeIteratorDereferenceFunctionForSema(begin_return_type, false);
	}
	mutable_stmt.set_resolved_dereference_function(dereference_func);
	return normalizeRangedForLoopDecl(original_var_decl, *range_type, begin_return_type, dereference_func);
}

void SemanticAnalysis::resolveRemainingAutoReturns() {
	auto& nodes = const_cast<std::vector<ASTNode>&>(parser().get_nodes());
	for (auto& node : nodes) {
		resolveRemainingAutoReturnsInNode(node);
	}
}

void SemanticAnalysis::resolvePendingCopyInitAnnotations() {
	// pending_copy_init_annotations_ was populated during normalization for
	// VariableDeclarationNodes whose init-expression type was not yet known
	// (typically: a call to an auto-return function that was a lazy stub).
	// Now that lazy members have been materialized and auto-return types are
	// resolved, retry the annotation so codegen finds the sema-selected constructor.
	std::vector<PendingCopyInitAnnotation> pending = std::move(pending_copy_init_annotations_);
	for (const auto& entry : pending) {
		if (!entry.target_type_id || !entry.init_expr.has_value())
			continue;
		// Skip if already annotated by a previous step.
		if (getPublishedCastInfo(entry.init_expr).has_value()) {
			continue;
		}
		tryAnnotateVariableInitializationConversion(
			entry.init_expr,
			entry.target_type_id,
			" in variable initialization (deferred)",
			false);
	}
}

void SemanticAnalysis::queuePendingReceiverCallAnnotation(
	const CallExprNode& call) {
	if (std::ranges::any_of(
			pending_receiver_call_annotations_,
			[&](const PendingReceiverCallAnnotation& pending) {
				return pending.call == &call;
			})) {
		return;
	}
	pending_receiver_call_annotations_.push_back({
		&call,
		current_function_stack_.empty()
			? nullptr
			: current_function_stack_.back()});
}

size_t SemanticAnalysis::resolvePendingReceiverCallAnnotations() {
	std::vector<PendingReceiverCallAnnotation> pending =
		std::move(pending_receiver_call_annotations_);
	pending_receiver_call_annotations_.clear();

	size_t resolved_count = 0;
	for (const PendingReceiverCallAnnotation& pending_call : pending) {
		const CallExprNode* call = pending_call.call;
		if (call == nullptr) {
			continue;
		}
		resolved_direct_call_table_.erase(call);
		analyzed_direct_call_queries_.erase(call);
		journalPointerCacheWrite(call);
		tryAnnotateCallArgConversions(*call);
		if (const ResolvedFunctionQueryResult resolved =
				getResolvedDirectCallQuery(call);
			resolved.hasValue() &&
			!resolved.function->parent_struct_name().empty()) {
			const TypeSpecifierNode& resolved_return_type =
				resolved.function->decl_node().type_specifier_node();
			const bool call_is_direct_return_expression =
				pending_call.owning_function != nullptr &&
				pending_call.owning_function->get_definition().has_value() &&
				AstTraversal::visitASTUntil(
					*pending_call.owning_function->get_definition(),
					[&](const ASTNode& current) {
						if (!current.is<ReturnStatementNode>()) {
							return false;
						}
						const std::optional<ASTNode>& expression =
							current.as<ReturnStatementNode>().expression();
						if (!expression.has_value() ||
							!expression->is<ExpressionNode>()) {
							return false;
						}
						const ExpressionNode& return_expression =
							expression->as<ExpressionNode>();
						const CallExprNode* returned_call =
							std::get_if<CallExprNode>(&return_expression);
						return returned_call == call;
					});
			if (pending_call.owning_function != nullptr &&
				pending_call.owning_function->has_trailing_return_type_position() &&
				call_is_direct_return_expression) {
				FunctionDeclarationNode& owning_function =
					*const_cast<FunctionDeclarationNode*>(
						pending_call.owning_function);
				owning_function.decl_node().set_type_node(resolved_return_type);
				parser().compute_and_set_mangled_name(owning_function, true);
			}
			const void* call_handle = static_cast<const void*>(call);
			SemanticSlot call_slot = getSlotBySyntaxHandle(call_handle).value_or(SemanticSlot{});
			call_slot.type_id = canonicalizeType(resolved_return_type);
			call_slot.cast_info_index = {};
			call_slot.value_category = inferExpressionValueCategory(
				ASTNode(call));
			setSlotBySyntaxHandle(call_handle, call_slot);
			++resolved_count;
		}
	}
	return resolved_count;
}

void SemanticAnalysis::resolveRemainingAutoReturnsInNode(ASTNode& node) {
	if (!node.has_value()) {
		return;
	}

	if (FunctionDeclarationNode* func_ptr = get_function_decl_node_mut(node)) {
		FunctionDeclarationNode& func = *func_ptr;
		const ASTNode type_node = func.decl_node().type_node();
		if (type_node.is<TypeSpecifierNode>()) {
			const TypeSpecifierNode& return_type = type_node.as<TypeSpecifierNode>();
			const bool is_placeholder = isPlaceholderAutoType(return_type.type());
			const ASTNode body = func.get_definition().value_or(ASTNode{});
			const bool was_placeholder =
				isPlaceholderAutoType(func.deduced_placeholder_return_type());
			const bool should_rededuce =
				is_placeholder ||
				was_placeholder ||
				(func.is_materialized() &&
				 AstTraversal::visitASTUntil(body, [](const ASTNode& current) {
					return current.is<IfStatementNode>() &&
						current.as<IfStatementNode>().is_constexpr();
				 }));
			if (should_rededuce) {
				pushScope();
				auto cleanup = ScopeGuard([this]() { popScope(); });
				registerOuterTemplateBindingsInScope(func);
				for (const auto& param_node : func.parameter_nodes()) {
					if (!param_node.is<DeclarationNode>()) {
						continue;
					}
					const auto& param_decl = param_node.as<DeclarationNode>();
					const ASTNode param_type_node = param_decl.type_node();
					if (!param_type_node.is<TypeSpecifierNode>()) {
						continue;
					}
					TypeSpecifierNode param_type = param_type_node.as<TypeSpecifierNode>();
					applyDeclarationArrayBoundsToTypeSpec(param_decl, param_type, *this);
					const CanonicalTypeId tid = canonicalizeType(param_type);
					const StringHandle name = param_decl.identifier_token().handle();
					if (name.isValid()) {
						addLocalType(name, tid);
					}
				}
				const TypeCategory placeholder_type =
					is_placeholder ? return_type.type() :
					(was_placeholder ? func.deduced_placeholder_return_type() : TypeCategory::Auto);
				if (auto deduced_type = deducePlaceholderReturnType(body, placeholder_type, nullptr);
					deduced_type.has_value()) {
					func.decl_node().set_type_node(*deduced_type);
					parser().compute_and_set_mangled_name(func, true);
				}
			}
		}
		return;
	}

	if (node.is<StructDeclarationNode>()) {
		for (auto& member_func : node.as<StructDeclarationNode>().member_functions()) {
			resolveRemainingAutoReturnsInNode(member_func.function_declaration);
		}
		return;
	}

	if (node.is<NamespaceDeclarationNode>()) {
		std::span<ASTNode> declarations = node.as<NamespaceDeclarationNode>().declarations();
		for (auto& decl : declarations) {
			resolveRemainingAutoReturnsInNode(decl);
		}
		return;
	}

	if (node.is<BlockNode>()) {
		for (const auto& stmt : node.as<BlockNode>().get_statements()) {
			ASTNode& mutable_stmt = const_cast<ASTNode&>(stmt);
			resolveRemainingAutoReturnsInNode(mutable_stmt);
		}
	}
}

std::optional<TypeSpecifierNode> SemanticAnalysis::resolveCallableReturnType(const FunctionDeclarationNode& callable) {
	if (std::optional<TypeSpecifierNode> concrete_return_type =
			FlashCpp::ParserFunctionTypeHelpers::
				tryGetConcreteReturnTypeFromFunctionDeclaration(
					callable,
					callable.decl_node().identifier_token());
		concrete_return_type.has_value() &&
		concrete_return_type->category() != TypeCategory::Invalid &&
		concrete_return_type->category() != TypeCategory::Template &&
		!isPlaceholderAutoType(concrete_return_type->type())) {
		return concrete_return_type;
	}

	ASTNode resolved_return_type = callable.decl_node().type_node();
	if (!resolved_return_type.has_value() || !resolved_return_type.is<TypeSpecifierNode>()) {
		return std::nullopt;
	}

	TypeSpecifierNode return_type = resolved_return_type.as<TypeSpecifierNode>();
	if (!isPlaceholderAutoType(return_type.type()) &&
		return_type.category() != TypeCategory::Template) {
		return return_type;
	}

	if (!resolving_auto_return_functions_.insert(&callable).second) {
		return std::nullopt;
	}
	journalPointerCacheWrite(&callable);
	auto guard = ScopeGuard([this, &callable]() {
		journalPointerCacheWrite(&callable);
		resolving_auto_return_functions_.erase(&callable);
	});

	FunctionDeclarationNode& mutable_callable = const_cast<FunctionDeclarationNode&>(callable);
	ASTNode mutable_callable_node(&mutable_callable);
	resolveRemainingAutoReturnsInNode(mutable_callable_node);
	resolved_return_type = callable.decl_node().type_node();
	if (!resolved_return_type.has_value() || !resolved_return_type.is<TypeSpecifierNode>()) {
		return std::nullopt;
	}

	return_type = resolved_return_type.as<TypeSpecifierNode>();
	if (isPlaceholderAutoType(return_type.type())) {
		return std::nullopt;
	}
	if (callable.has_outer_template_bindings() &&
		callable.parent_struct_name().empty() &&
		callable.is_materialized()) {
		// Function-template specializations whose parser-time return deduction
		// stayed unresolved were not eligible for late-root registration then.
		// Once sema has supplied the concrete signature, register the existing
		// specialization so normal semantic draining and codegen can emit it.
		parser().registerLateMaterializedTopLevelNode(mutable_callable_node);
	}
	return return_type;
}

std::optional<TypeSpecifierNode> SemanticAnalysis::resolveCallReturnType(
	const FunctionDeclarationNode& callable,
	const CallExprNode& call_expr) {
	auto return_type = resolveCallableReturnType(callable);
	if (!return_type.has_value()) {
		return std::nullopt;
	}

	auto resolveSelfReturn = [&](TypeIndex object_type_index) {
		if (object_type_index.is_valid()) {
			*return_type = resolveTypeSpecifierForSelfReference(*return_type, object_type_index);
		}
	};
	if (call_expr.has_receiver()) {
		if (const CanonicalTypeId receiver_type_id = inferExpressionType(call_expr.receiver())) {
			const CanonicalTypeDesc& receiver_desc = type_context_.get(receiver_type_id);
			resolveSelfReturn(receiver_desc.type_index);
		}
	} else if (callable.is_member_function()) {
		if (const MemberContext* member_context = getCurrentMemberContext()) {
			resolveSelfReturn(member_context->type_index);
		}
	}

	*return_type = FlashCpp::ParserFunctionTypeHelpers::projectProjectablePointeeArrayReturnType(std::move(*return_type));
	return return_type;
}

std::optional<TypeSpecifierNode> SemanticAnalysis::deducePlaceholderReturnType(const ASTNode& body, TypeCategory placeholder_type,
	std::unordered_map<const IfStatementNode*, bool>* if_constexpr_decisions) {
	if (!body.has_value()) {
		return std::nullopt;
	}

	std::optional<TypeSpecifierNode> deduced_type;
	bool has_unresolved_return_expression = false;
	std::unordered_map<std::string_view, ConstExpr::EvalResult> constexpr_locals;

	auto make_eval_ctx = [&]() {
		return makePlaceholderReturnEvalContext(*this, symbols_, &constexpr_locals);
	};

	auto get_expression_type_for_return = [&](const ASTNode& expr_node) -> std::optional<TypeSpecifierNode> {
		// Prefer semantic inference so callable-object return deduction uses the
		// sema-resolved operator() target when available.
		const CanonicalTypeId inferred_type_id = inferExpressionType(expr_node);
		if (inferred_type_id) {
			TypeSpecifierNode inferred_type =
				materializeTypeSpecifier(type_context_.get(inferred_type_id));
			if (placeholder_type == TypeCategory::DeclTypeAuto) {
				inferred_type = applyDecltypeAutoReturnValueCategory(
					expr_node,
					std::move(inferred_type));
			}
			return inferred_type;
		}
		// Function and lambda callers seed parameter and outer-template bindings
		// before auto-return deduction, so this path now relies on sema-owned
		// inference only.
		return std::nullopt;
	};

	std::function<bool(const ASTNode&)> visit_returns = [&](const ASTNode& node) -> bool {
		if (!node.has_value()) {
			return true;
		}

		if (node.is<ReturnStatementNode>()) {
			const ReturnStatementNode& ret = node.as<ReturnStatementNode>();
			TypeSpecifierNode current_type(TypeCategory::Void, TypeQualifier::None, 0, ret.return_token(), CVQualifier::None);
			if (ret.expression().has_value()) {
				auto expr_type = get_expression_type_for_return(*ret.expression());
				if (!expr_type.has_value()) {
					// Keep scanning: mixed return sets can still yield a concrete
					// deduced type from other returns even when one branch is not yet
					// inferable in the current context.
					has_unresolved_return_expression = true;
					return true;
				}
				current_type = isPlaceholderAutoType(placeholder_type)
					? finalizePlaceholderDeduction(placeholder_type, *expr_type)
					: *expr_type;
			}

			if (!deduced_type.has_value()) {
				deduced_type = current_type;
				return true;
			}

			return placeholderReturnTypesMatch(*deduced_type, current_type);
		}

		if (node.is<BlockNode>()) {
			pushScope();
			auto guard = ScopeGuard([this]() { popScope(); });
			auto saved_constexpr_locals = constexpr_locals;
			auto restore_locals = ScopeGuard([&]() { constexpr_locals = std::move(saved_constexpr_locals); });
			for (const auto& stmt : node.as<BlockNode>().get_statements()) {
				if (stmt.is<VariableDeclarationNode>()) {
					const auto& var = stmt.as<VariableDeclarationNode>();
					{
						TypeSpecifierNode var_type = var.declaration().type_specifier_node();
						applyDeclarationArrayBoundsToTypeSpec(var.declaration(), var_type, *this);
						const CanonicalTypeId tid = canonicalizeType(var_type);
						const StringHandle name = var.declaration().identifier_token().handle();
						if (name.isValid()) {
							addLocalType(name, tid);
						}
					}
					if (var.is_constexpr() && var.initializer().has_value()) {
						ConstExpr::EvaluationContext eval_ctx = make_eval_ctx();
						ConstExpr::EvalResult init_result =
							ConstExpr::Evaluator::evaluate(*var.initializer(), eval_ctx);
						if (init_result.success()) {
							constexpr_locals[var.declaration().identifier_token().value()] =
								std::move(init_result);
						} else {
							FLASH_LOG(General, Debug, "SemanticAnalysis: constexpr local '",
									  var.declaration().identifier_token().value(),
									  "' initializer not constant during auto-return deduction: ",
									  init_result.error_message);
						}
					}
				}
				if (!visit_returns(stmt)) {
					return false;
				}
			}
			return true;
		}

		if (node.is<IfStatementNode>()) {
			const auto& stmt = node.as<IfStatementNode>();
			pushScope();
			auto guard = ScopeGuard([this]() { popScope(); });
			if (stmt.has_init() && !visit_returns(stmt.get_init_statement().value())) {
				return false;
			}
			ConstExpr::EvaluationContext eval_ctx = make_eval_ctx();
			if (const std::optional<bool> taken = tryEvaluateIfConstexprCondition(stmt, eval_ctx)) {
				if (if_constexpr_decisions != nullptr) {
					(*if_constexpr_decisions)[&stmt] = *taken;
				} else {
					stmt.set_constexpr_condition_value(*taken);
				}
				if (*taken) {
					return visit_returns(stmt.get_then_statement());
				}
				if (stmt.has_else()) {
					return visit_returns(stmt.get_else_statement().value());
				}
				return true;
			}
			FLASH_LOG(General, Debug, "SemanticAnalysis: if constexpr condition not constant during auto-return deduction");
			return visit_returns(stmt.get_then_statement()) &&
				   (!stmt.has_else() || visit_returns(stmt.get_else_statement().value()));
		}

		if (node.is<ForStatementNode>()) {
			const auto& stmt = node.as<ForStatementNode>();
			pushScope();
			auto guard = ScopeGuard([this]() { popScope(); });
			if (stmt.has_init() && !visit_returns(stmt.get_init_statement().value())) {
				return false;
			}
			return visit_returns(stmt.get_body_statement());
		}

		if (node.is<WhileStatementNode>()) {
			return visit_returns(node.as<WhileStatementNode>().get_body_statement());
		}

		if (node.is<DoWhileStatementNode>()) {
			return visit_returns(node.as<DoWhileStatementNode>().get_body_statement());
		}

		if (node.is<RangedForStatementNode>()) {
			const auto& stmt = node.as<RangedForStatementNode>();
			pushScope();
			auto guard = ScopeGuard([this]() { popScope(); });
			if (stmt.has_init_statement() && !visit_returns(*stmt.get_init_statement())) {
				return false;
			}
			ASTNode loop_decl_node = normalizeRangedForLoopDecl(stmt);
			if (loop_decl_node.is<DeclarationNode>()) {
				const auto& loop_decl = loop_decl_node.as<DeclarationNode>();
				{
					TypeSpecifierNode loop_type = loop_decl.type_specifier_node();
					applyDeclarationArrayBoundsToTypeSpec(loop_decl, loop_type, *this);
					const CanonicalTypeId tid = canonicalizeType(loop_type);
					const StringHandle name = loop_decl.identifier_token().handle();
					if (name.isValid()) {
						addLocalType(name, tid);
					}
				}
			}
			return visit_returns(stmt.get_body_statement());
		}

		if (node.is<SwitchStatementNode>()) {
			return visit_returns(node.as<SwitchStatementNode>().get_body());
		}

		if (node.is<CaseLabelNode>()) {
			const auto& case_node = node.as<CaseLabelNode>();
			return !case_node.has_statement() || visit_returns(*case_node.get_statement());
		}

		if (node.is<DefaultLabelNode>()) {
			const auto& default_node = node.as<DefaultLabelNode>();
			return !default_node.has_statement() || visit_returns(*default_node.get_statement());
		}

		if (node.is<TryStatementNode>()) {
			const auto& try_node = node.as<TryStatementNode>();
			if (!visit_returns(try_node.try_block())) {
				return false;
			}
			for (const auto& handler : try_node.catch_clauses()) {
				if (handler.is<CatchClauseNode>()) {
					pushScope();
					auto guard = ScopeGuard([this]() { popScope(); });
					const auto& catch_clause = handler.as<CatchClauseNode>();
					if (catch_clause.exception_declaration().has_value() &&
						catch_clause.exception_declaration()->is<DeclarationNode>()) {
						const auto& catch_decl = catch_clause.exception_declaration()->as<DeclarationNode>();
						{
							TypeSpecifierNode catch_type = catch_decl.type_specifier_node();
							applyDeclarationArrayBoundsToTypeSpec(catch_decl, catch_type, *this);
							const CanonicalTypeId tid = canonicalizeType(catch_type);
							const StringHandle name = catch_decl.identifier_token().handle();
							if (name.isValid()) {
								addLocalType(name, tid);
							}
						}
					}
					if (!visit_returns(catch_clause.body())) {
						return false;
					}
				}
			}
			return true;
		}

		return true;
	};

	if (!visit_returns(body)) {
		return std::nullopt;
	}

	if (has_unresolved_return_expression && !deduced_type.has_value()) {
		return std::nullopt;
	}

	return deduced_type.value_or(TypeSpecifierNode(
		TypeCategory::Void,
		TypeQualifier::None,
		get_type_size_bits(TypeCategory::Void),
		Token{},
		CVQualifier::None));
}

TypeSpecifierNode SemanticAnalysis::applyDecltypeAutoReturnValueCategory(
	const ASTNode& expression_node,
	TypeSpecifierNode type) {
	if (type.reference_qualifier() != ReferenceQualifier::None ||
		!expression_node.is<ExpressionNode>()) {
		return type;
	}

	const ExpressionNode& expression = expression_node.as<ExpressionNode>();
	if (std::holds_alternative<IdentifierNode>(expression) ||
		std::holds_alternative<QualifiedIdentifierNode>(expression) ||
		std::holds_alternative<MemberAccessNode>(expression)) {
		return type;
	}

	switch (inferExpressionValueCategory(expression_node)) {
	case ValueCategory::LValue:
		type.set_reference_qualifier(ReferenceQualifier::LValueReference);
		break;
	case ValueCategory::XValue:
		type.set_reference_qualifier(ReferenceQualifier::RValueReference);
		break;
	case ValueCategory::PRValue:
		break;
	default:
		throw InternalError(
			"Unexpected expression value category during decltype(auto) return deduction");
	}
	return type;
}

TypeSpecifierNode SemanticAnalysis::finalizePlaceholderDeduction(TypeCategory placeholder_type, const TypeSpecifierNode& deduced_type) const {
	return finalizePlaceholderTypeDeduction(placeholder_type, deduced_type);
}

// --- Top-level dispatch ---

bool SemanticAnalysis::aggregateElementAppertainsWhole(
	const AggregateElements::Element& element,
	const ASTNode& clause) {
	const std::optional<TypeSpecifierNode> source_type = getExpressionType(clause);
	return source_type.has_value() && AggregateInitialization::acceptsWholeExpression(element, *source_type, clause);
}

void SemanticAnalysis::validateAggregateInitializerAppertainment(
	const StructTypeInfo& struct_info,
	const InitializerListNode& init_list,
	Token diagnostic_token) {
	const AggregateInitialization::BasePartition partition = AggregateInitialization::partitionBases(
		struct_info,
		init_list,
		[this](const AggregateElements::Element& element, const ASTNode& clause) {
			return aggregateElementAppertainsWhole(element, clause);
		});
	if (partition.empty_element_clause.has_value()) {
		throw makeStructuredCompileError(
			context_.diagnostics(),
			DiagnosticId::AggregateInitializerForEmptyElementRequiresBraces,
			DiagnosticSeverity::Error,
			SourceLocation::fromToken(diagnostic_token),
			"Initializer for aggregate with no elements requires explicit braces",
			{});
	}

	if (init_list.size() == 1 && struct_info.own_type_index_.has_value()) {
		const ASTNode& only_clause = init_list.initializers().front();
		const std::optional<TypeSpecifierNode> only_type = only_clause.is<ExpressionNode>() ? getExpressionType(only_clause) : std::nullopt;
		if (only_type.has_value() && isLogicallySameStructType(only_type->type_index(), *struct_info.own_type_index_)) {
			return;
		}
	}

	auto diagnose_explicit_element_conversion = [&](const AggregateInitialization::ElementAssignment& assignment,
											 const TypeSpecifierNode& target_type) {
		if (assignment.range.empty()) {
			return;
		}
		const ASTNode& clause = init_list.initializers()[assignment.range.begin];
		if (!clause.is<ExpressionNode>()) {
			return;
		}
		const std::optional<TypeSpecifierNode> source_type = getExpressionType(clause);
		if (!source_type.has_value()) {
			return;
		}
		const auto implicit_selection = trySelectUserDefinedConversionOperator(*source_type, target_type, false, inferExpressionValueCategory(clause));
		if (implicit_selection.has_value() && implicit_selection->function != nullptr &&
			!implicit_selection->function->is_explicit()) {
			return;
		}
		if (hasImplicitConvertingConstructorForArgument(target_type, *source_type, &clause)) {
			return;
		}
		const auto explicit_selection = trySelectUserDefinedConversionOperator(*source_type, target_type, true, inferExpressionValueCategory(clause));
		if (!explicit_selection.has_value() || explicit_selection->function == nullptr ||
			!explicit_selection->function->is_explicit()) {
			return;
		}
		const Token source_token = FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(clause).value_or(Token{});
		const StringHandle conversion_name = explicit_selection->function->decl_node().identifier_token().handle();
		throw makeStructuredCompileError(
			context_.diagnostics(),
			DiagnosticId::ExplicitConversionFunctionCopyInitialization,
			DiagnosticSeverity::Error,
			SourceLocation::fromToken(source_token),
			"conversion function '" + std::string(StringTable::getStringView(conversion_name)) +
				"' is explicit and cannot be used for copy-initialization",
			{});
	};

	for (size_t base_index = 0; base_index < struct_info.base_classes.size(); ++base_index) {
		const BaseClassSpecifier& base = struct_info.base_classes[base_index];
		const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
		if (base_type_info == nullptr) {
			continue;
		}
		const TypeSpecifierNode target_type(
			base.type_index,
			static_cast<int>(base_type_info->sizeInBits().value),
			Token(),
			CVQualifier::None,
			ReferenceQualifier::None);
		diagnose_explicit_element_conversion(partition.base_elements[base_index], target_type);
	}
	for (size_t member_index = 0; member_index < struct_info.members.size(); ++member_index) {
		diagnose_explicit_element_conversion(
			partition.member_elements[member_index],
			typeSpecifierFromStructMemberProjection(struct_info.members[member_index]));
	}

	for (size_t base_index = 0; base_index < struct_info.base_classes.size(); ++base_index) {
		if (partition.base_elements[base_index].form != AggregateInitialization::InitializationForm::WholeExpression) {
			continue;
		}
		const AggregateInitialization::ClauseRange range = partition.base_elements[base_index].range;
		if (range.empty() || range.end - range.begin != 1) {
			continue;
		}
		const ASTNode& clause = init_list.initializers()[range.begin];
		if (!clause.is<ExpressionNode>()) {
			continue;
		}
		const BaseClassSpecifier& base = struct_info.base_classes[base_index];
		const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
		if (base_type_info == nullptr) {
			continue;
		}
		const TypeSpecifierNode target_type(
			base.type_index,
			static_cast<int>(base_type_info->sizeInBits().value),
			Token(),
			CVQualifier::None,
			ReferenceQualifier::None);
		const std::optional<TypeSpecifierNode> source_type = getExpressionType(clause);
		if (!source_type.has_value()) {
			continue;
		}
		const ConversionPlan plan = buildConversionPlan(*source_type, target_type, &clause);
		if (!plan.is_valid || plan.kind != StandardConversionKind::UserDefined) {
			continue;
		}
		const CanonicalTypeId target_type_id = canonicalizeTypeForImplicitConversion(target_type);
		const CanonicalTypeId source_type_id = inferExpressionType(clause);
		if (target_type_id && source_type_id) {
			tryAnnotateConversionByTypeId(clause, target_type_id, source_type_id);
		}
	}

	for (size_t member_index = 0; member_index < struct_info.members.size(); ++member_index) {
		if (partition.member_elements[member_index].form != AggregateInitialization::InitializationForm::WholeExpression) {
			continue;
		}
		const AggregateInitialization::ClauseRange range = partition.member_elements[member_index].range;
		if (range.empty() || range.end - range.begin != 1) {
			continue;
		}
		const ASTNode& clause = init_list.initializers()[range.begin];
		if (!clause.is<ExpressionNode>()) {
			continue;
		}
		const TypeSpecifierNode target_type = typeSpecifierFromStructMemberProjection(struct_info.members[member_index]);
		const std::optional<TypeSpecifierNode> source_type = getExpressionType(clause);
		if (!source_type.has_value()) {
			continue;
		}
		const ConversionPlan plan = buildConversionPlan(*source_type, target_type, &clause);
		if (!plan.is_valid || plan.kind != StandardConversionKind::UserDefined) {
			continue;
		}
		const CanonicalTypeId target_type_id = canonicalizeTypeForImplicitConversion(target_type);
		const CanonicalTypeId source_type_id = inferExpressionType(clause);
		if (target_type_id && source_type_id) {
			tryAnnotateConversionByTypeId(clause, target_type_id, source_type_id);
		}
	}

	AggregateElements::ClauseCursor cursor(struct_info);
	for (size_t clause_index = 0; clause_index < init_list.size(); ++clause_index) {
		if (init_list.is_designated(clause_index)) {
			continue;
		}
		const ASTNode& clause = init_list.initializers()[clause_index];
		const bool is_braced = clause.is<InitializerListNode>();
		auto clause_appertains = [&](const AggregateElements::Element& element) {
			return aggregateElementAppertainsWhole(element, clause);
		};
		const AggregateInitialization::ClauseSettlement settlement =
			AggregateInitialization::settleClause(cursor, is_braced, clause_appertains);
		if (!settlement.element.has_value() || settlement.empty_element_requires_braces || is_braced) {
			continue;
		}
		const AggregateElements::Element& element = *settlement.element;
		if (element.is_root_element) {
			continue;
		}
		const CanonicalTypeId target_type_id =
			canonicalizeTypeForImplicitConversion(AggregateElements::makeTypeSpecifier(element));
		if (target_type_id) {
			tryAnnotateVariableInitializationConversion(clause, target_type_id, " in aggregate initializer", false);
		}
	}
}

void SemanticAnalysis::normalizeTopLevelNode(const ASTNode& node) {
	if (!node.has_value())
		return;
	stats_.roots_visited++;

	if (node.is<FunctionDeclarationNode>()) {
		normalizeFunctionDeclaration(node.as<FunctionDeclarationNode>());
	} else if (node.is<StructDeclarationNode>()) {
		normalizeStructDeclaration(node.as<StructDeclarationNode>());
	} else if (node.is<TemplateClassDeclarationNode>()) {
		normalizeStructDeclaration(
			node.as<TemplateClassDeclarationNode>().class_decl_node());
	} else if (node.is<NamespaceDeclarationNode>()) {
		normalizeNamespace(node.as<NamespaceDeclarationNode>());
	} else if (node.is<ConstructorDeclarationNode>()) {
		normalizeConstructorDeclaration(node.as<ConstructorDeclarationNode>());
	} else if (node.is<DestructorDeclarationNode>()) {
		normalizeDestructorDeclaration(node.as<DestructorDeclarationNode>());
	} else if (node.is<BlockNode>()) {
		// File/namespace-scope extern linkage blocks are represented as declaration
		// lists. Normalize each contained declaration as a top-level root so their
		// callable lifecycle transitions complete before IR.
		for (const ASTNode& declaration : node.as<BlockNode>().get_statements()) {
			normalizeTopLevelNode(declaration);
		}
	} else if (node.is<VariableDeclarationNode>()) {
		auto& var = node.as<VariableDeclarationNode>();
		const auto& init = var.initializer();
		if (var.storage_class() != StorageClass::Extern || init.has_value()) {
			markOdrUsedObjectDestructor(var.declaration().type_specifier_node());
		}
		if (init.has_value()) {
			SemanticContext ctx;
			pushScope();
			registerOuterTemplateBindingsInScope(var);
			normalizeExpression(*init, ctx);
			popScope();
			// Namespace-scope initializers do not pass through normalizeStatement,
			// so the pointer-to-member address-of check would otherwise be skipped
			// and a signature mismatch accepted silently.
			const auto& decl = var.declaration();
			const ASTNode vtype = decl.type_node();
			if (init->is<InitializerListNode>() && vtype.has_value() && vtype.is<TypeSpecifierNode>()) {
				const TypeInfo* type_info = tryGetTypeInfo(vtype.as<TypeSpecifierNode>().type_index());
				const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr;
				if (struct_info != nullptr && struct_info->isAggregate()) {
					validateAggregateInitializerAppertainment(
						*struct_info,
						init->as<InitializerListNode>(),
						decl.identifier_token());
				}
			}
			if (vtype.has_value() && vtype.is<TypeSpecifierNode>()) {
				TypeSpecifierNode declared_type = vtype.as<TypeSpecifierNode>();
				applyDeclarationArrayBoundsToTypeSpec(decl, declared_type, *this);
				const CanonicalTypeId decl_type_id = canonicalizeType(declared_type);
				if (decl_type_id && isMemberFunctionPointerType(decl_type_id)) {
					checkMemberFunctionAddressAccessForTarget(*init, decl_type_id);
				}
				// Namespace-scope reference initializers do not pass through
				// normalizeStatement either, so validate the conversion from a class
				// initializer without leaving the reference uninitialized.
				if (decl_type_id && (declared_type.is_reference() || declared_type.is_rvalue_reference())) {
					tryAnnotateVariableInitializationConversion(*init, decl_type_id, " in reference initialization", true);
				}
			}
		}
	}

	bool parser_owned_root = false;
	if (node.is<FunctionDeclarationNode>()) {
		const auto phase = node.as<FunctionDeclarationNode>().ownership_phase();
		parser_owned_root = phase == AstOwnershipPhase::ParserPattern ||
			phase == AstOwnershipPhase::ParserDeferredBody;
	} else if (node.is<ConstructorDeclarationNode>()) {
		const auto phase = node.as<ConstructorDeclarationNode>().ownership_phase();
		parser_owned_root = phase == AstOwnershipPhase::ParserPattern ||
			phase == AstOwnershipPhase::ParserDeferredBody;
	} else if (node.is<DestructorDeclarationNode>()) {
		const auto phase = node.as<DestructorDeclarationNode>().ownership_phase();
		parser_owned_root = phase == AstOwnershipPhase::ParserPattern ||
			phase == AstOwnershipPhase::ParserDeferredBody;
	} else if (node.is<StructDeclarationNode>()) {
		const auto phase = node.as<StructDeclarationNode>().ownership_phase();
		parser_owned_root = phase == AstOwnershipPhase::ParserPattern ||
			phase == AstOwnershipPhase::ParserDeferredBody;
	}
	if (!parser_owned_root) {
		normalized_root_nodes_.insert(node.raw_pointer());
	}
	// Template declarations, forward declarations, typedefs, using directives,
	// enums, concepts - no semantic normalization needed in Phase 1
}

// --- Declaration handlers ---

void SemanticAnalysis::registerParametersInScope(std::span<const ASTNode> parameter_nodes) {
	for (const auto& param_node : parameter_nodes) {
		if (param_node.is<DeclarationNode>()) {
			const auto& decl = param_node.as<DeclarationNode>();
			const ASTNode ptype = decl.type_node();
			if (ptype.has_value() && ptype.is<TypeSpecifierNode>()) {
				TypeSpecifierNode param_type = ptype.as<TypeSpecifierNode>();
				applyDeclarationArrayBoundsToTypeSpec(decl, param_type, *this);
				const CanonicalTypeId tid = canonicalizeType(param_type);
				const StringHandle pname = decl.identifier_token().handle();
				if (pname.isValid())
					addLocalType(pname, tid);
			}
		}
	}
}

void SemanticAnalysis::normalizeParameterExpressionsInScope(
	std::span<const ASTNode> parameter_nodes, const SemanticContext& ctx) {
	for (const auto& param : parameter_nodes) {
		if (!param.is<DeclarationNode>()) {
			continue;
		}
		const auto& param_decl = param.as<DeclarationNode>();
		for (const auto& dim : param_decl.array_dimensions()) {
			normalizeExpression(dim, ctx);
		}
		if (param_decl.has_default_value()) {
			normalizeExpression(param_decl.default_value(), ctx);
		}
	}
}

void SemanticAnalysis::checkAccessControlInTemplatePattern(
	const FunctionDeclarationNode& function) {
	const auto& definition = function.get_definition();
	if (!definition.has_value() || function.template_pattern_access_checked()) {
		return;
	}
	function.markTemplatePatternAccessChecked();

	const TypeIndex access_type_index = function.access_owner_type_index();
	if (function.is_member_function() && !access_type_index.is_valid()) {
		throw InternalError(
			"Member-function template pattern has no semantic owner type identity");
	}
	SemanticContext context;
	pushScope();
	const size_t parameter_scope_index = scope_stack_.size() - 1;
	function_parameter_scope_stack_.push_back(parameter_scope_index);
	registerOuterTemplateBindingsInScope(function);
	setupNormalizedParameterScope(function, context);
	if (access_type_index.is_valid()) {
		member_context_stack_.push_back(
			MemberContext{access_type_index, !function.is_static(), CVQualifier::None});
	}
	current_function_stack_.push_back(&function);
	private_access_context_stack_.push_back(access_type_index);
	const bool saved_pattern_context = access_check_in_template_pattern_;
	access_check_in_template_pattern_ = true;
	auto cleanup = ScopeGuard([this, access_type_index, saved_pattern_context]() {
		access_check_in_template_pattern_ = saved_pattern_context;
		private_access_context_stack_.pop_back();
		current_function_stack_.pop_back();
		if (access_type_index.is_valid()) {
			member_context_stack_.pop_back();
		}
		function_parameter_scope_stack_.pop_back();
		popScope();
	});

	AstTraversal::visitAST(*definition, [this](const ASTNode& current) {
		if (current.is<MemberAccessNode>()) {
			const MemberAccessNode& member_access = current.as<MemberAccessNode>();
			const auto object_info = resolveMemberAccessObjectInfo(member_access);
			TypeIndex object_type_index{};
			const StructTypeInfo* object_struct = nullptr;
			if (object_info.has_value()) {
				object_type_index = object_info->object_desc.type_index;
				object_struct = object_info->object_type_info->getStructInfo();
			}
			const StructTypeInfo* owner_struct = nullptr;
			const StructMember* member = nullptr;
			if (resolveOrGetMemberAccess(member_access, owner_struct, member) &&
				owner_struct != nullptr && member != nullptr) {
				checkMemberAccess(
					*member,
					*owner_struct,
					member_access.member_token(),
					object_type_index,
					TypeIndex{});
			} else if (object_struct != nullptr) {
				auto [static_member, static_owner] =
					object_struct->findStaticMemberRecursive(
						member_access.member_token().handle());
				if (static_member != nullptr && static_owner != nullptr) {
					checkMemberAccess(
						*static_member,
						*static_owner,
						member_access.member_token());
				}
			}
		} else if (current.is<IdentifierNode>()) {
			const IdentifierNode& identifier = current.as<IdentifierNode>();
			if (auto member = tryResolveIdentifierMember(identifier);
				member.has_value() && member->owner_struct != nullptr) {
				checkMemberAccess(
					*member->member,
					*member->owner_struct,
					identifier.identifier_token(),
					getCurrentAccessingTypeIndex(),
					TypeIndex{});
			}
		} else if (current.is<QualifiedIdentifierNode>()) {
			const QualifiedIdentifierNode& qualified =
				current.as<QualifiedIdentifierNode>();
			if (auto resolved = tryResolveQualifiedIdentifier(qualified, QualifiedDataMemberPolicy::Reject);
				resolved.has_value() &&
				resolved->kind ==
					ResolvedQualifiedIdentifierInfo::Kind::StaticMember) {
				const StructTypeInfo* owner_struct =
					tryGetStructTypeInfo(resolved->member_owner_type_index);
				if (owner_struct == nullptr) {
					throw InternalError(
						"Resolved static member lacks its semantic owner class");
				}
				auto [static_member, static_owner] =
					owner_struct->findStaticMemberRecursive(qualified.nameHandle());
				if (static_member == nullptr || static_owner == nullptr) {
					throw InternalError(
						"Resolved static member metadata has no declaration");
				}
				checkMemberAccess(
					*static_member,
					*static_owner,
					qualified.identifier_token());
			}
		} else if (current.is<UnaryOperatorNode>()) {
			const UnaryOperatorNode& unary = current.as<UnaryOperatorNode>();
			if (unary.op() == "&" &&
				unary.get_operand().is<ExpressionNode>()) {
				const ExpressionNode& operand =
					unary.get_operand().as<ExpressionNode>();
				if (const auto* qualified =
						std::get_if<QualifiedIdentifierNode>(&operand)) {
					auto resolved = tryResolveQualifiedIdentifier(*qualified, QualifiedDataMemberPolicy::Allow);
					if (resolved.has_value() &&
						resolved->kind ==
							ResolvedQualifiedIdentifierInfo::Kind::NonStaticDataMember) {
						const auto member = FlashCpp::gLazyMemberResolver.resolve(
							resolved->member_owner_type_index,
							qualified->nameHandle());
						if (!member || member.owner_struct == nullptr) {
							throw InternalError(
								"Resolved pointer-to-member lacks its owning member declaration");
						}
						checkMemberAccess(
							*member.member,
							*member.owner_struct,
							qualified->identifier_token(),
							TypeIndex{},
							resolved->member_owner_type_index);
					} else if (resolved.has_value() &&
						resolved->kind ==
							ResolvedQualifiedIdentifierInfo::Kind::MemberFunction &&
						resolved->member_function != nullptr) {
						checkMemberFunctionAddressAccess(
							*resolved,
							qualified->identifier_token());
					}
				}
			}
		} else if (current.is<CallExprNode>()) {
			const CallExprNode& call = current.as<CallExprNode>();
			if ((call.callee().is_member() || call.callee().is_static_member()) &&
				call.callee().function_declaration_or_null() != nullptr) {
				checkMemberFunctionAccess(call);
			}
		}
	});
}

namespace {

// Flat scope/binding arenas for the NRVO analysis. Bindings keep a link to the
// previous binding in the same scope, so a scope frame stays two words and a
// lookup walks only the active scope chain instead of copying maps per block.
constexpr size_t kNoNrvoBinding = ~size_t{0};

struct NrvoScanScope {
	size_t parent = kNoNrvoBinding;
	size_t last_binding = kNoNrvoBinding;
};

struct NrvoScanBinding {
	StringHandle name;
	NrvoCandidateKey declaration{};
	bool is_candidate = false;
	size_t previous = kNoNrvoBinding;
};

struct NrvoScanCandidate {
	NrvoCandidateKey key{};
	SourceLocation location{};
	size_t order = 0;
};

struct NrvoScanReturn {
	size_t order = 0;
	ExprId expr_id{};
	NrvoCandidateKey resolved{};
	bool resolves_to_candidate = false;
	bool has_invalid_token = false;
};

struct NrvoScanItem {
	ASTNode node;
	size_t scope = 0;
};

bool nrvoIsSeparateFunctionBody(const ASTNode& node) {
	return node.is<LambdaExpressionNode>() || node.is<StructDeclarationNode>() ||
		   node.is<FunctionDeclarationNode>() || node.is<ConstructorDeclarationNode>() ||
		   node.is<DestructorDeclarationNode>();
}

// Returns in a local class or lambda belong to that body, not this one, so the
// worklist never enters those nodes. Expressions carry no NRVO-relevant
// declaration or return, so only statements and blocks are scanned.
void pushNrvoScanChildren(const ASTNode& node, size_t child_scope, std::vector<NrvoScanItem>& worklist) {
	auto push = [&worklist, child_scope](const ASTNode& child) {
		if (child.has_value()) {
			worklist.push_back({child, child_scope});
		}
	};
	// The worklist is a stack: push children in reverse so a depth-first walk
	// sees declarations and returns in source order without native recursion.
	auto pushReversed = [&](const auto& statements) {
		for (size_t index = statements.size(); index > 0; --index) {
			push(statements[index - 1]);
		}
	};
	if (node.is<BlockNode>()) {
		pushReversed(node.as<BlockNode>().get_statements());
	} else if (node.is<IfStatementNode>()) {
		const auto& stmt = node.as<IfStatementNode>();
		if (stmt.has_else()) {
			push(*stmt.get_else_statement());
		}
		push(stmt.get_then_statement());
		if (stmt.has_init()) {
			push(*stmt.get_init_statement());
		}
		push(stmt.get_condition());
	} else if (node.is<ForStatementNode>()) {
		const auto& stmt = node.as<ForStatementNode>();
		push(stmt.get_body_statement());
		if (stmt.has_update()) {
			push(*stmt.get_update_expression());
		}
		if (stmt.has_condition()) {
			push(*stmt.get_condition());
		}
		if (stmt.has_init()) {
			push(*stmt.get_init_statement());
		}
	} else if (node.is<WhileStatementNode>()) {
		push(node.as<WhileStatementNode>().get_body_statement());
		push(node.as<WhileStatementNode>().get_condition());
	} else if (node.is<DoWhileStatementNode>()) {
		push(node.as<DoWhileStatementNode>().get_condition());
		push(node.as<DoWhileStatementNode>().get_body_statement());
	} else if (node.is<RangedForStatementNode>()) {
		const auto& stmt = node.as<RangedForStatementNode>();
		push(stmt.get_body_statement());
		push(stmt.get_range_expression());
		push(stmt.get_loop_variable_decl());
		if (stmt.has_init_statement()) {
			push(*stmt.get_init_statement());
		}
	} else if (node.is<SwitchStatementNode>()) {
		push(node.as<SwitchStatementNode>().get_body());
		push(node.as<SwitchStatementNode>().get_condition());
	} else if (node.is<CaseLabelNode>()) {
		const auto& label = node.as<CaseLabelNode>();
		if (label.has_statement()) {
			push(*label.get_statement());
		}
	} else if (node.is<DefaultLabelNode>()) {
		const auto& label = node.as<DefaultLabelNode>();
		if (label.has_statement()) {
			push(*label.get_statement());
		}
	} else if (node.is<TryStatementNode>()) {
		const auto& stmt = node.as<TryStatementNode>();
		for (auto it = stmt.catch_clauses().rbegin(); it != stmt.catch_clauses().rend(); ++it) {
			push(*it);
		}
		push(stmt.try_block());
	} else if (node.is<CatchClauseNode>()) {
		push(node.as<CatchClauseNode>().body());
	} else if (node.is<SehTryExceptStatementNode>()) {
		const auto& stmt = node.as<SehTryExceptStatementNode>();
		push(stmt.except_clause());
		push(stmt.try_block());
	} else if (node.is<SehTryFinallyStatementNode>()) {
		const auto& stmt = node.as<SehTryFinallyStatementNode>();
		push(stmt.finally_clause());
		push(stmt.try_block());
	} else if (node.is<SehExceptClauseNode>()) {
		push(node.as<SehExceptClauseNode>().body());
	} else if (node.is<SehFinallyClauseNode>()) {
		push(node.as<SehFinallyClauseNode>().body());
	}
}

} // namespace

const SemanticNrvoFact* SemanticAnalysis::findNrvoFact(const NrvoFactKey& key) const {
	return requireFrontendContext().nrvoFacts().find(key);
}

bool SemanticAnalysis::isPublishedNrvoExit(const SemanticNrvoFact* fact, const ASTNode& return_expression) const {
	if (fact == nullptr || !hasFlag(fact->flags, NrvoFactFlags::Elidable) || !return_expression.is<ExpressionNode>()) {
		return false;
	}
	const std::optional<SemanticSlot> slot = getSlot(return_expression);
	if (!slot.has_value() || !slot->expression_result_id) {
		return false;
	}
	const auto& exits = requireFrontendContext().nrvoExitExprIds();
	const uint64_t start = fact->exit_start;
	const uint64_t end = start + fact->exit_count;
	if (end > exits.size()) {
		throw InternalError("NRVO exit range exceeds published arena");
	}
	for (uint64_t index = start; index < end; ++index) {
		if (exits[static_cast<size_t>(index)] == slot->expression_result_id) {
			return true;
		}
	}
	return false;
}

bool SemanticAnalysis::isNrvoCandidateVariable(const VariableDeclarationNode& variable, TypeIndex return_type_index) const {
	const StorageClass storage = variable.storage_class();
	if (storage == StorageClass::Static || storage == StorageClass::Extern || variable.is_thread_local() ||
		variable.is_constexpr() || variable.is_constinit()) {
		return false;
	}
	const TypeSpecifierNode& local_type = variable.declaration().type_specifier_node();
	if (local_type.is_reference() || local_type.is_rvalue_reference() || local_type.category() != TypeCategory::Struct ||
		!local_type.type_index().is_valid() || !return_type_index.is_valid()) {
		return false;
	}
	if (local_type.type_index() != return_type_index &&
		!isLogicallySameStructType(local_type.type_index(), return_type_index)) {
		return false;
	}
	if (const std::optional<ASTNode>& initializer = variable.initializer(); initializer.has_value()) {
		return initializer->is<InitializerListNode>() ||
			   (initializer->is<ExpressionNode>() &&
				std::holds_alternative<ConstructorCallNode>(initializer->as<ExpressionNode>()));
	}
	return true;
}

void SemanticAnalysis::publishNrvoFact(const ASTNode& body, const NrvoFactKey& key, const NrvoReturnShape& return_shape) {
	FrontendContext& context = requireFrontendContext();
	const TypeInfo* return_type_info = return_shape.type_index.is_valid() ? tryGetTypeInfo(return_shape.type_index) : nullptr;
	const StructTypeInfo* return_struct_info = return_type_info != nullptr ? return_type_info->getStructInfo() : nullptr;
	const bool return_type_supported = return_shape.category == TypeCategory::Struct && return_shape.reference_flags == 0 &&
		return_struct_info != nullptr && return_struct_info->hasUserDefinedConstructor() &&
		return_struct_info->sizeInBits().value >= 64;
	if (!return_type_supported || !body.is<BlockNode>()) {
		return;
	}

	// Heap-backed arenas: a single block can push an unbounded number of
	// statements, and nesting depth comes from source code rather than this
	// frame. Nothing here is mapped onto the native call stack.
	std::vector<NrvoScanScope> scopes{{kNoNrvoBinding, kNoNrvoBinding}};
	std::vector<NrvoScanBinding> bindings;
	std::vector<NrvoScanCandidate> candidates;
	std::vector<NrvoScanReturn> returns;
	std::vector<NrvoScanItem> worklist;

	auto addBinding = [&](size_t scope, StringHandle name, const NrvoCandidateKey& declaration, bool is_candidate) {
		if (!name.isValid()) {
			return;
		}
		NrvoScanBinding binding;
		binding.name = name;
		binding.declaration = declaration;
		binding.is_candidate = is_candidate;
		binding.previous = scopes[scope].last_binding;
		bindings.push_back(binding);
		scopes[scope].last_binding = bindings.size() - 1;
	};
	auto resolveBinding = [&](size_t scope, StringHandle name) -> const NrvoScanBinding* {
		for (size_t current = scope; current != kNoNrvoBinding; current = scopes[current].parent) {
			for (size_t index = scopes[current].last_binding; index != kNoNrvoBinding; index = bindings[index].previous) {
				if (bindings[index].name == name) {
					return &bindings[index];
				}
			}
		}
		return nullptr;
	};

	worklist.push_back({body, 0});
	size_t declaration_order = 0;
	while (!worklist.empty()) {
		const NrvoScanItem item = worklist.back();
		worklist.pop_back();
		if (nrvoIsSeparateFunctionBody(item.node)) {
			continue;
		}
		size_t child_scope = item.scope;
		if (item.node.is<BlockNode>() ||
			item.node.is<IfStatementNode>() || item.node.is<ForStatementNode>() ||
			item.node.is<WhileStatementNode>() || item.node.is<DoWhileStatementNode>() ||
			item.node.is<RangedForStatementNode>() || item.node.is<SwitchStatementNode>() ||
			item.node.is<CatchClauseNode>() || item.node.is<SehExceptClauseNode>() ||
			item.node.is<SehFinallyClauseNode>()) {
			scopes.push_back({item.scope, kNoNrvoBinding});
			child_scope = scopes.size() - 1;
		}
		pushNrvoScanChildren(item.node, child_scope, worklist);

		if (item.node.is<VariableDeclarationNode>()) {
			const auto& variable = item.node.as<VariableDeclarationNode>();
			const Token& token = variable.declaration().identifier_token();
			const bool is_candidate = token.line() != 0 && isNrvoCandidateVariable(variable, return_shape.type_index);
			const NrvoCandidateKey candidate_key{token.file_index(), token.line(), token.column()};
			addBinding(item.scope, token.handle(), candidate_key, is_candidate);
			if (is_candidate) {
				candidates.push_back({candidate_key, SourceLocation::fromToken(token), declaration_order++});
			}
		} else if (item.node.is<CatchClauseNode>()) {
			// [except.handle]: the handler parameter denotes a distinct object. Register
			// it in the handler scope as a non-candidate so a return naming it resolves
			// away from a same-spelled candidate in an enclosing scope and cannot make
			// that candidate elidable.
			const auto& clause = item.node.as<CatchClauseNode>();
			if (clause.exception_declaration().has_value() && clause.exception_declaration()->is<DeclarationNode>()) {
				const Token& token = clause.exception_declaration()->as<DeclarationNode>().identifier_token();
				if (token.line() != 0) {
					const NrvoCandidateKey declaration{token.file_index(), token.line(), token.column()};
					addBinding(child_scope, token.handle(), declaration, false);
				}
			}
		} else if (item.node.is<ReturnStatementNode>()) {
			const auto& statement = item.node.as<ReturnStatementNode>();
			NrvoScanReturn result;
			result.order = declaration_order++;
			result.has_invalid_token = statement.return_token().line() == 0;
			if (statement.expression().has_value() && statement.expression()->is<ExpressionNode>()) {
				const auto* identifier = std::get_if<IdentifierNode>(&statement.expression()->as<ExpressionNode>());
				if (identifier != nullptr) {
					const StringHandle name = identifier->getOrInternNameHandle();
					if (const NrvoScanBinding* binding = resolveBinding(item.scope, name); binding != nullptr) {
						result.resolved = binding->declaration;
						result.resolves_to_candidate = binding->is_candidate;
					}
					const std::optional<SemanticSlot> slot = getSlot(*statement.expression());
					if (slot.has_value()) {
						result.expr_id = slot->expression_result_id;
					}
				}
			}
			result.has_invalid_token = result.has_invalid_token || !result.expr_id;
			returns.push_back(result);
		}
	}
	if (candidates.empty()) {
		return;
	}

	size_t chosen = candidates.size();
	size_t returned_candidates = 0;
	for (size_t index = 0; index < candidates.size(); ++index) {
		bool is_returned = false;
		for (const NrvoScanReturn& result : returns) {
			if (result.order > candidates[index].order && result.resolves_to_candidate && result.resolved == candidates[index].key) {
				is_returned = true;
				break;
			}
		}
		if (is_returned) {
			++returned_candidates;
			if (chosen == candidates.size()) {
				chosen = index;
			}
		}
	}
	if (chosen == candidates.size()) {
		return;
	}

	NrvoFactFlags flags = NrvoFactFlags::HasCandidate;
	if (returned_candidates > 1) {
		flags = flags | NrvoFactFlags::MultipleCandidates;
	}
	const uint32_t exit_start = static_cast<uint32_t>(context.nrvoExitExprIds().size());
	uint32_t exit_count = 0;
	for (const NrvoScanReturn& result : returns) {
		if (result.order <= candidates[chosen].order) {
			continue;
		}
		if (result.has_invalid_token) {
			flags = flags | NrvoFactFlags::InvalidExitToken;
			continue;
		}
		if (result.resolves_to_candidate && result.resolved == candidates[chosen].key) {
			context.nrvoExitExprIds().push_back(result.expr_id);
			++exit_count;
		} else {
			flags = flags | NrvoFactFlags::ConflictingExit;
		}
	}
	if (exit_count == 0) {
		flags = flags | NrvoFactFlags::NoExit;
	}
	if (flags == NrvoFactFlags::HasCandidate) {
		flags = flags | NrvoFactFlags::Elidable;
	}

	SemanticNrvoFact fact;
	fact.key = key;
	fact.candidate = candidates[chosen].key;
	fact.source_location = candidates[chosen].location;
	fact.exit_start = exit_start;
	fact.exit_count = exit_count;
	fact.flags = flags;
	context.nrvoFacts().publish(fact);
	FLASH_LOG_FORMAT(General, Debug,
					 "NRVO fact for {}:{}:{} candidate {}:{}:{} flags={} exits={}",
					 key.file_index, key.line, key.column, fact.candidate.file_index, fact.candidate.line,
					 fact.candidate.column, static_cast<uint32_t>(flags), exit_count);
}

void SemanticAnalysis::normalizeFunctionDeclaration(const FunctionDeclarationNode& func) {
	if (func.ownership_phase() == AstOwnershipPhase::ParserPattern ||
		func.ownership_phase() == AstOwnershipPhase::ParserDeferredBody) {
		checkAccessControlInTemplatePattern(func);
		return;
	}
	const auto& def = func.get_definition();
	if (!def.has_value())
		return; // Forward declaration only

	// Hidden friends can also be queued as top-level declarations. Normalize each
	// concrete body at most once so the enclosing-struct walk can own it without
	// later duplicating sema work from the queued top-level copy.
	if (!normalized_bodies_.insert(static_cast<const void*>(&(*def))).second) {
		return;
	}

	SemanticContext ctx;
	const NamespaceHandle saved_definition_namespace = current_definition_namespace_;
	current_definition_namespace_ = func.namespace_handle().isValid()
		? func.namespace_handle()
		: NamespaceRegistry::GLOBAL_NAMESPACE;
	auto definition_namespace_cleanup = ScopeGuard([this, saved_definition_namespace]() {
		current_definition_namespace_ = saved_definition_namespace;
	});

	std::optional<MemberContext> member_context;
	const std::string_view semantic_owner_name = func.semantic_owner_name().isValid()
		? func.semantic_owner_name().view()
		: func.parent_struct_name();
	if (!semantic_owner_name.empty()) {
		const StringHandle parent_name =
			StringTable::getOrInternStringHandle(semantic_owner_name);
		auto owner_type = getTypesByNameMap().find(parent_name);
		if (owner_type == getTypesByNameMap().end()) {
			const StringHandle qualified_parent_name =
				gNamespaceRegistry.buildQualifiedIdentifier(
					func.namespace_handle(), parent_name);
			owner_type = getTypesByNameMap().find(qualified_parent_name);
		}
		const TypeInfo* type_info = owner_type != getTypesByNameMap().end()
			? owner_type->second
			: findStructTypeInfoByNameFragment(semantic_owner_name);
		if (type_info && type_info->getStructInfo()) {
			member_context = MemberContext{type_info->type_index_, !func.is_static(), CVQualifier::None};
			if (func.is_const_member_function()) {
				member_context->this_base_cv |= CVQualifier::Const;
			}
			if (func.is_volatile_member_function()) {
				member_context->this_base_cv |= CVQualifier::Volatile;
			}
			member_context_stack_.push_back(*member_context);
		}
	}
	auto member_context_cleanup = ScopeGuard([this, &member_context]() {
		if (member_context.has_value()) {
			member_context_stack_.pop_back();
		}
	});

	// Track return type for return-statement conversion annotation.  Do this
	// after establishing the member context so injected-class-name return types
	// in class template specializations canonicalize to the current
	// specialization.
	ASTNode type_node = func.decl_node().type_node();
	if (type_node.has_value() && type_node.is<TypeSpecifierNode>()) {
		ctx.current_function_return_type_id = canonicalizeType(type_node.as<TypeSpecifierNode>());
	}

	// Push a scope for this function's parameters
	pushScope();
	function_parameter_scope_stack_.push_back(scope_stack_.size() - 1);
	setupNormalizedParameterScope(func, ctx);
	current_function_stack_.push_back(&func);
	auto current_function_cleanup = ScopeGuard([this]() {
		current_function_stack_.pop_back();
		function_parameter_scope_stack_.pop_back();
	});

	normalizeStatement(*def, ctx);
	const ASTNode return_type_node = func.decl_node().type_node();
	if (return_type_node.is<TypeSpecifierNode>()) {
		const TypeSpecifierNode& return_type = return_type_node.as<TypeSpecifierNode>();
		const Token& owner_token = func.decl_node().identifier_token();
		const NrvoReturnShape return_shape{return_type.type_index(), return_type.category(),
			static_cast<uint8_t>(return_type.is_rvalue_reference() ? 2 : (return_type.is_reference() ? 1 : 0))};
		publishNrvoFact(*def, NrvoFactKey{owner_token.file_index(), owner_token.line(), owner_token.column(), return_type.type_index().index()}, return_shape);
	}
	func.markSemaNormalized();
	popScope();
}

void SemanticAnalysis::normalizeConstructorDeclaration(const ConstructorDeclarationNode& ctor) {
	if (ctor.ownership_phase() == AstOwnershipPhase::ParserPattern ||
		ctor.ownership_phase() == AstOwnershipPhase::ParserDeferredBody) {
		return;
	}
	const auto& def = ctor.get_definition();
	if (!def.has_value())
		return;
	if (ctor.struct_name().view().find(kTemplatePatternStructMarker) != std::string_view::npos)
		return;

	if (!normalized_bodies_.insert(static_cast<const void*>(&(*def))).second) {
		return;
	}

	SemanticContext ctx;

	std::optional<MemberContext> member_context;
	const TypeInfo* declared_owner_type_info = ctor.owning_type_index().is_valid() ? tryGetTypeInfo(ctor.owning_type_index()) : nullptr;
	if (!declared_owner_type_info) {
		declared_owner_type_info = findStructTypeInfoByNameFragment(ctor.struct_name().view());
	}
	if (const TypeInfo* type_info = declared_owner_type_info; type_info && type_info->getStructInfo()) {
		member_context = MemberContext{type_info->type_index_, true, CVQualifier::None};
		member_context_stack_.push_back(*member_context);
	}
	auto member_context_cleanup = ScopeGuard([this, &member_context]() {
		if (member_context.has_value()) {
			member_context_stack_.pop_back();
		}
	});

	// Push a scope for this constructor's parameters.
	pushScope();
	function_parameter_scope_stack_.push_back(scope_stack_.size() - 1);
	setupNormalizedParameterScope(ctor, ctx);
	const TypeInfo* owner_type_info = member_context.has_value() ? tryGetTypeInfo(member_context->type_index) : nullptr;
	const StructTypeInfo* owner_struct_info = owner_type_info ? owner_type_info->getStructInfo() : nullptr;
	CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
	auto import_class_type = [&canonical_types](const TypeInfo* type_info) {
		if (!type_info) {
			return TypeId{};
		}
		const CanonicalTypeImport imported = importCanonicalClassTypeInfo(canonical_types, *type_info);
		return imported.status == CanonicalTypeImportStatus::Supported ? imported.type : TypeId{};
	};
	const TypeId owner_type = import_class_type(owner_type_info);
	auto base_type_at = [&canonical_types, &import_class_type](TypeId owner, const BaseClassSpecifier& base, size_t index) {
		if (owner && canonical_types.hasClassBaseSchema(owner) && index < canonical_types.classBaseCount(owner)) {
			return canonical_types.classBaseAt(owner, index).type;
		}
		return import_class_type(tryGetTypeInfo(base.type_index));
	};

	// C++20 [class.base.init]: normalize member initializer expressions so
	// they receive sema annotations (e.g. integral promotions in `result(x + 1)`).
	for (const auto& mi : ctor.member_initializers()) {
		normalizeExpression(mi.initializer_expr, ctx);
		if (!owner_struct_info) {
			continue;
		}
		const StringHandle member_name = StringTable::getOrInternStringHandle(mi.member_name);
		const auto member_it = std::find_if(owner_struct_info->members.begin(), owner_struct_info->members.end(),
			[member_name](const StructMember& member) { return member.getName() == member_name; });
		if (member_it == owner_struct_info->members.end() || member_it->is_reference() || member_it->is_array) {
			continue;
		}
		const TypeInfo* member_type_info = tryGetTypeInfo(member_it->type_index);
		TypeId member_type_id{};
		const size_t member_index = static_cast<size_t>(member_it - owner_struct_info->members.begin());
		if (owner_type && canonical_types.hasRecordSubobjectTypes(owner_type) &&
			member_index < canonical_types.recordSubobjectMemberCount(owner_type)) {
			member_type_id = stripCanonicalTopCv(canonical_types, canonical_types.recordSubobjectMemberAt(owner_type, member_index)).first;
		} else {
			member_type_id = import_class_type(member_type_info);
		}
		if (member_type_id) {
			member_type_info = tryFindCanonicalOverloadClassTypeInfo(canonical_types, member_type_id);
		}
		const StructTypeInfo* member_struct_info = member_type_info ? member_type_info->getStructInfo() : nullptr;
		if (!member_struct_info || !member_struct_info->hasUserDefinedConstructor()) {
			continue;
		}
		if (mi.initializer_expr.is<InitializerListNode>()) {
			TypeSpecifierNode member_type(member_type_info->registeredTypeIndex(), member_type_info->sizeInBits(), ctor.name_token(),
				member_it->member_cv_qualifier, ReferenceQualifier::None);
			tryAnnotateInitListConstructorArgs(mi.initializer_expr.as<InitializerListNode>(), *member_struct_info, member_type, ctor.name_token());
		} else {
			const std::span<const ASTNode> arguments(&mi.initializer_expr, 1);
			const ConstructorDeclarationNode* selected_ctor = tryAnnotateConstructorArgReferenceBindings(
				member_type_id, *member_struct_info, arguments, &mi, " in member initializer argument", false);
			if (selected_ctor == nullptr && mi.initializer_expr.is<ExpressionNode>()) {
				std::optional<TypeSpecifierNode> arg_type = buildOverloadResolutionArgType(mi.initializer_expr, nullptr);
				if (arg_type.has_value() && !hasIncompleteConstructorArgumentTypes(std::span<const TypeSpecifierNode>(&*arg_type, 1)) &&
					hasCanonicalRejectedCtorTemplate(*member_struct_info, std::span<const TypeSpecifierNode>(&*arg_type, 1))) {
					const std::string message = std::string(StringBuilder()
						.append("No matching constructor for member initializer '")
						.append(mi.member_name)
						.append("' of '")
						.append(StringTable::getStringView(member_struct_info->getName()))
						.append("' with 1 argument(s)")
						.commit());
					throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::NoMatchingConstructor, DiagnosticSeverity::Error,
						SourceLocation::fromToken(FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(mi.initializer_expr).value_or(ctor.name_token())),
						message, {});
				}
			}
		}
	}
	// Normalize base class initializer arguments as well.
	auto has_only_implicit_constructors = [](const StructTypeInfo& struct_info) {
		for (const auto& member_func : struct_info.member_functions) {
			if (member_func.is_constructor && member_func.function_decl.is<ConstructorDeclarationNode>() &&
				!member_func.function_decl.as<ConstructorDeclarationNode>().is_implicit()) {
				return false;
			}
		}
		return true;
	};
	for (const auto& bi : ctor.base_initializers()) {
		for (const auto& arg : bi.arguments) {
			normalizeExpression(arg, ctx);
		}
		if (!owner_struct_info) {
			continue;
		}
		auto try_bind_base_initializer = [&](const BaseClassSpecifier& base, TypeId base_type) {
			const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
			const StringHandle base_name = StringTable::getOrInternStringHandle(base.name);
			const bool matches_base_name = bi.getBaseClassName() == base_name;
			const bool matches_base_template = base_type_info && base_type_info->isTemplateInstantiation() &&
				bi.getBaseClassName() == base_type_info->baseTemplateName();
			if (!matches_base_name && !matches_base_template) {
				return false;
			}
			if (base_type) {
				base_type_info = tryFindCanonicalOverloadClassTypeInfo(canonical_types, base_type);
			}
			const StructTypeInfo* base_struct_info = base_type_info ? base_type_info->getStructInfo() : nullptr;
			if (base_struct_info) {
				const auto arguments = std::span<const ASTNode>{bi.arguments};
				const ConstructorDeclarationNode* selected_ctor = tryAnnotateConstructorArgReferenceBindings(
					base_type, *base_struct_info, arguments, &bi, " in base initializer argument", false);
				if (!selected_ctor && base_struct_info->members.empty() &&
					!base_struct_info->base_classes.empty() && !bi.arguments.empty() &&
					has_only_implicit_constructors(*base_struct_info)) {
					for (size_t inner_index = 0; inner_index < base_struct_info->base_classes.size(); ++inner_index) {
						const auto& inner_base = base_struct_info->base_classes[inner_index];
						const TypeId inner_type = base_type_at(base_type, inner_base, inner_index);
						const TypeInfo* inner_type_info = inner_type ? tryFindCanonicalOverloadClassTypeInfo(canonical_types, inner_type)
							: tryGetTypeInfo(inner_base.type_index);
						const StructTypeInfo* inner_struct_info = inner_type_info ? inner_type_info->getStructInfo() : nullptr;
						if (inner_struct_info && tryAnnotateConstructorArgReferenceBindings(
							inner_type, *inner_struct_info, arguments, &bi, " in base initializer argument", false)) {
							break;
						}
					}
				}
			}
			return true;
		};
		bool matched_base = false;
		for (size_t base_index = 0; base_index < owner_struct_info->base_classes.size(); ++base_index) {
			const auto& base = owner_struct_info->base_classes[base_index];
			if (try_bind_base_initializer(base, base_type_at(owner_type, base, base_index))) {
				matched_base = true;
				break;
			}
		}
		if (!matched_base) {
			for (const auto& base : owner_struct_info->virtual_bases) {
				if (try_bind_base_initializer(base, import_class_type(tryGetTypeInfo(base.type_index)))) {
					break;
				}
			}
		}
	}
	// Normalize delegating constructor arguments if present.
	if (ctor.delegating_initializer().has_value()) {
		const auto& delegating_initializer = *ctor.delegating_initializer();
		for (const auto& arg : delegating_initializer.arguments) {
			normalizeExpression(arg, ctx);
		}
		if (owner_struct_info) {
			tryAnnotateConstructorArgReferenceBindings(owner_type, *owner_struct_info, std::span<const ASTNode>{delegating_initializer.arguments},
				&delegating_initializer, " in delegating constructor argument", false);
		}
	}

	normalizeStatement(*def, ctx);
	ctor.markSemaNormalized();
	function_parameter_scope_stack_.pop_back();
	popScope();
}

void SemanticAnalysis::normalizeDestructorDeclaration(const DestructorDeclarationNode& dtor) {
	if (dtor.ownership_phase() == AstOwnershipPhase::ParserPattern ||
		dtor.ownership_phase() == AstOwnershipPhase::ParserDeferredBody) {
		return;
	}
	const auto& def = dtor.get_definition();
	if (!def.has_value())
		return;

	if (!normalized_bodies_.insert(static_cast<const void*>(&(*def))).second) {
		return;
	}

	SemanticContext ctx;

	std::optional<MemberContext> member_context;
	if (const TypeInfo* type_info = findStructTypeInfoByNameFragment(dtor.struct_name().view());
		type_info && type_info->getStructInfo()) {
		member_context = MemberContext{type_info->type_index_, true, CVQualifier::None};
		member_context_stack_.push_back(*member_context);
	}
	auto member_context_cleanup = ScopeGuard([this, &member_context]() {
		if (member_context.has_value()) {
			member_context_stack_.pop_back();
		}
	});

	// Destructors cannot have parameters; push/pop a scope for consistency
	// with the function normalization pattern.
	pushScope();
	registerOuterTemplateBindingsInScope(dtor);
	normalizeStatement(*def, ctx);
	dtor.markSemaNormalized();
	popScope();
}

void SemanticAnalysis::normalizeStructDeclaration(const StructDeclarationNode& decl) {
	if (decl.ownership_phase() == AstOwnershipPhase::ParserPattern ||
		decl.ownership_phase() == AstOwnershipPhase::ParserDeferredBody) {
		for (const StructMemberFunctionDecl& member : decl.member_functions()) {
			if (member.function_declaration.is<FunctionDeclarationNode>()) {
				normalizeFunctionDeclaration(
					member.function_declaration.as<FunctionDeclarationNode>());
			}
		}
		for (const ASTNode& friend_node : decl.friend_declarations()) {
			if (!friend_node.is<FriendDeclarationNode>()) {
				continue;
			}
			const auto& friend_declaration =
				friend_node.as<FriendDeclarationNode>();
			if (friend_declaration.function_declaration().has_value()) {
				if (const FunctionDeclarationNode* friend_function =
						get_function_decl_node(
							friend_declaration.function_declaration())) {
					normalizeFunctionDeclaration(*friend_function);
				}
			}
		}
		return;
	}
	SemanticContext ctx;
	pushScope();
	registerOuterTemplateBindingsInScope(decl);
	TypeInfo* struct_type_info = findStructTypeInfoForDeclaration(decl);
	const bool decl_is_template_pattern =
		struct_type_info != nullptr && struct_type_info->getStructInfo() != nullptr &&
		struct_type_info->getStructInfo()->entity_participation ==
			StructEntityParticipation::TemplatePattern;
	const bool saved_pattern_access_context = access_check_in_template_pattern_;
	if (decl_is_template_pattern) {
		access_check_in_template_pattern_ = true;
	}
	auto cleanup = ScopeGuard([this, saved_pattern_access_context]() {
		access_check_in_template_pattern_ = saved_pattern_access_context;
		popScope();
	});

	{
		std::optional<MemberContext> member_default_init_context;
		if (struct_type_info && struct_type_info->getStructInfo()) {
			member_default_init_context = MemberContext{
				struct_type_info->type_index_, true, CVQualifier::None};
			member_context_stack_.push_back(*member_default_init_context);
		}
		private_access_context_stack_.push_back(
			member_default_init_context.has_value()
				? member_default_init_context->type_index
				: TypeIndex{});
		auto member_default_cleanup = ScopeGuard([this, &member_default_init_context]() {
			private_access_context_stack_.pop_back();
			if (member_default_init_context.has_value()) {
				member_context_stack_.pop_back();
			}
		});

		for (const auto& member : decl.members()) {
			if (member.declaration.is<DeclarationNode>()) {
				const auto& member_decl = member.declaration.as<DeclarationNode>();
				for (const auto& dim : member_decl.array_dimensions()) {
					normalizeExpression(dim, ctx);
				}
				if (member_decl.has_default_value()) {
					normalizeExpression(member_decl.default_value(), ctx);
				}
			}

			if (member.default_initializer.has_value()) {
				normalizeExpression(*member.default_initializer, ctx);
			}
			if (member.bitfield_width_expr.has_value()) {
				normalizeExpression(*member.bitfield_width_expr, ctx);
			}
		}
	}

	{
		std::optional<MemberContext> static_member_context;
		if (struct_type_info && struct_type_info->getStructInfo()) {
			static_member_context = MemberContext{
				struct_type_info->type_index_, false, CVQualifier::None};
			member_context_stack_.push_back(*static_member_context);
		}
		private_access_context_stack_.push_back(
			static_member_context.has_value()
				? static_member_context->type_index
				: TypeIndex{});
		auto static_member_context_cleanup = ScopeGuard([this, &static_member_context]() {
			private_access_context_stack_.pop_back();
			if (static_member_context.has_value()) {
				member_context_stack_.pop_back();
			}
		});

		for (const auto& static_member : decl.static_members()) {
			if (static_member.initializer.has_value()) {
				normalizeExpression(*static_member.initializer, ctx);
			}
		}
	}

	// Walk member function bodies (includes constructors and destructors)
	for (const auto& member_func : decl.member_functions()) {
		const auto& func_node = member_func.function_declaration;
		if (!func_node.has_value())
			continue;

		private_access_context_stack_.push_back(
			struct_type_info && struct_type_info->getStructInfo()
				? struct_type_info->type_index_
				: TypeIndex{});
		auto private_access_context_cleanup = ScopeGuard([this]() {
			private_access_context_stack_.pop_back();
		});

		if (member_func.is_constructor && func_node.is<ConstructorDeclarationNode>()) {
			normalizeConstructorDeclaration(func_node.as<ConstructorDeclarationNode>());
		} else if (member_func.is_destructor && func_node.is<DestructorDeclarationNode>()) {
			normalizeDestructorDeclaration(func_node.as<DestructorDeclarationNode>());
		} else if (func_node.is<FunctionDeclarationNode>()) {
			normalizeFunctionDeclaration(func_node.as<FunctionDeclarationNode>());
		}
	}

	for (const auto& friend_decl_node : decl.friend_declarations()) {
		if (!friend_decl_node.is<FriendDeclarationNode>()) {
			continue;
		}

		const auto& friend_decl = friend_decl_node.as<FriendDeclarationNode>();
		if (!friend_decl.function_declaration().has_value()) {
			continue;
		}

		const ASTNode& friend_function = *friend_decl.function_declaration();
		if (friend_function.is<FunctionDeclarationNode>()) {
			private_access_context_stack_.push_back(TypeIndex{});
			auto private_access_context_cleanup = ScopeGuard([this]() {
				private_access_context_stack_.pop_back();
			});
			normalizeFunctionDeclaration(friend_function.as<FunctionDeclarationNode>());
		}
	}

	for (const auto& nested_class_node : decl.nested_classes()) {
		if (nested_class_node.is<StructDeclarationNode>()) {
			normalizeStructDeclaration(nested_class_node.as<StructDeclarationNode>());
		}
	}

	decl.markSemaNormalized();
	normalized_root_nodes_.insert(static_cast<const void*>(&decl));
	if (!struct_type_info || !struct_type_info->getStructInfo()) {
		return;
	}
	StructTypeInfo& struct_info = *struct_type_info->getStructInfo();
	if (struct_info.entity_participation == StructEntityParticipation::Unclassified) {
		struct_info.classifyParticipation(
			decl.is_nested()
				? StructEntityParticipation::NestedProgramEntity
				: StructEntityParticipation::ProgramEntity);
	}
	if (struct_info.isProgramEntity()) {
		struct_info.markSemaReady();
		if (codegen_ready_type_keys_.insert(&struct_info).second) {
			codegen_ready_types_.push_back(&struct_info);
		}
	}
}

static const TypeInfo* tryResolveCanonicalTypeInfo(
	TypeIndex type_index,
	const TypeInfo* context_type_info,
	int remaining_depth) {
	if (remaining_depth <= 0 || !type_index.is_valid()) {
		return nullptr;
	}
	const TypeInfo* type_info = tryGetTypeInfo(type_index);
	if (!type_info) {
		return nullptr;
	}
	if (type_info->isDependentPlaceholder()) {
		const TypeIndex parameter_type_index = type_info->registeredTypeIndex();
		for (const TypeInfo::InstantiationContext* context =
				 context_type_info ? context_type_info->instantiationContext() : nullptr;
			 context;
			 context = context->parent) {
			for (const TypeInfo::InstantiationContext::Binding& binding : context->bindings) {
				if (binding.parameter_type_index != parameter_type_index ||
					binding.args.size() != 1 ||
					binding.args[0].is_value) {
					continue;
				}
				return tryResolveCanonicalTypeInfo(
					binding.args[0].type_index,
					context_type_info,
					remaining_depth - 1);
			}
		}
		return nullptr;
	}
	if (type_info->getStructInfo()) {
		return type_info;
	}
	if (type_info->isTypeAlias()) {
		const ResolvedAliasTypeInfo resolved = resolveAliasTypeInfo(type_index);
		if (!resolved.type_index.is_valid() || resolved.type_index == type_index) {
			return nullptr;
		}
		return tryResolveCanonicalTypeInfo(
			resolved.type_index,
			context_type_info,
			remaining_depth - 1);
	}
	return type_info->is_incomplete_instantiation_ ? nullptr : type_info;
}

static const StructTypeInfo* tryGetCanonicalStructTypeInfo(
	TypeIndex type_index,
	const TypeInfo* context_type_info) {
	if (!type_index.is_valid()) {
		return nullptr;
	}
	const TypeInfo* type_info = tryResolveCanonicalTypeInfo(
		type_index,
		context_type_info,
		8);
	return type_info ? type_info->getStructInfo() : nullptr;
}

void SemanticAnalysis::finalizeCodegenReadyTypes() {
	std::unordered_set<const TypeInfo*> visited_types;
	std::vector<StructTypeInfo*> worklist;
	std::unordered_set<StructTypeInfo*> queued_types;
	auto admitProgramEntity = [&](StructTypeInfo* struct_info) {
		if (!struct_info || !struct_info->isProgramEntity()) {
			return;
		}
		if (codegen_ready_type_keys_.insert(struct_info).second) {
			codegen_ready_types_.push_back(struct_info);
		}
		if (queued_types.insert(struct_info).second) {
			worklist.push_back(struct_info);
		}
	};
	for (const auto& [_, type_info] : getTypesByNameMap()) {
		if (!type_info || !visited_types.insert(type_info).second) {
			continue;
		}
		StructTypeInfo* struct_info = type_info->getStructInfo();
		if (type_info->is_incomplete_instantiation_) {
			continue;
		}
		admitProgramEntity(struct_info);
	}

	for (size_t index = 0; index < worklist.size(); ++index) {
		StructTypeInfo* struct_info = worklist[index];
		if (!struct_info->own_type_index_.has_value()) {
			throw InternalError("Program class entity has no owning TypeIndex at the sema/codegen boundary");
		}
		const TypeInfo* type_info = tryGetTypeInfo(*struct_info->own_type_index_);
		if (!type_info || type_info->is_incomplete_instantiation_) {
			throw InternalError("Program class entity reached the sema/codegen boundary before finalization");
		}
		struct_info->markSemaReady();

		auto admitReachableDependency = [&](StructTypeInfo* dependency) {
			if (!dependency) {
				return;
			}
			if (dependency->entity_participation == StructEntityParticipation::TemplatePattern) {
				return;
			}
			if (dependency->own_type_index_.has_value()) {
				const TypeInfo* dependency_type = tryGetTypeInfo(*dependency->own_type_index_);
				if (dependency_type && dependency_type->getStructInfo()) {
					dependency = const_cast<StructTypeInfo*>(dependency_type->getStructInfo());
				}
			}
			if (!dependency->isProgramEntity()) {
				dependency->classifyParticipation(
					dependency->enclosing_class_ != nullptr
						? StructEntityParticipation::NestedProgramEntity
						: StructEntityParticipation::ProgramEntity);
			}
			admitProgramEntity(dependency);
		};
		for (const BaseClassSpecifier& base : struct_info->base_classes) {
			StructTypeInfo* base_info = const_cast<StructTypeInfo*>(
				tryGetCanonicalStructTypeInfo(base.type_index, type_info));
			admitReachableDependency(base_info);
		}
		for (const StructMember& member : struct_info->members) {
			if (!struct_info->isPotentiallyConstructedByDefaultConstructor(member)) {
				continue;
			}
			admitReachableDependency(const_cast<StructTypeInfo*>(
				tryGetStructTypeInfo(member.type_index)));
		}
		for (StructTypeInfo* nested_class : struct_info->nested_classes_) {
			admitReachableDependency(nested_class);
		}
	}
}

void SemanticAnalysis::finalizeImplicitDefaultConstructors() {
	// Establish existence/deletion for every admitted type before deriving any
	// cross-type initialization plan. This makes the second pass independent of
	// codegen-ready collection order.
	for (const StructTypeInfo* const_struct_info : codegen_ready_types_) {
		StructTypeInfo& struct_info = *const_cast<StructTypeInfo*>(const_struct_info);
		auto& record = struct_info.implicit_default_constructor;
		record = {};

		const StructMemberFunction* declared_default = struct_info.findDefaultConstructor();
		bool has_implicit_ast_declaration = false;
		if (declared_default && declared_default->function_decl.is<ConstructorDeclarationNode>()) {
			const ConstructorDeclarationNode& declaration =
				declared_default->function_decl.as<ConstructorDeclarationNode>();
			has_implicit_ast_declaration = declaration.is_implicit();
		}

		// C++20 [class.default.ctor]: an implicit default constructor exists when
		// there is no user-declared constructor. Parser-generated copy/move
		// declarations must not suppress it.
		record.exists = has_implicit_ast_declaration ||
			(declared_default == nullptr && !struct_info.hasUserDeclaredConstructor());
	record.is_deleted = record.exists && struct_info.isDefaultConstructorDeleted();
	record.requires_synthetic_ir = record.exists && declared_default == nullptr;
		record.is_finalized = true;
	}

	auto hasUsableDefaultConstructor = [](const StructTypeInfo& struct_info) {
		if (const StructMemberFunction* declared_default = struct_info.findDefaultConstructor()) {
			if (!declared_default->function_decl.is<ConstructorDeclarationNode>()) {
				throw InternalError("Default constructor metadata has a non-constructor AST node");
			}
			return !struct_info.isDefaultConstructorDeleted();
		}
		const auto& record = struct_info.implicit_default_constructor;
		return record.is_finalized && record.exists && !record.is_deleted;
	};

	for (const StructTypeInfo* const_struct_info : codegen_ready_types_) {
		StructTypeInfo& struct_info = *const_cast<StructTypeInfo*>(const_struct_info);
		auto& record = struct_info.implicit_default_constructor;
		if (!record.exists) {
			continue;
		}
		const TypeInfo* owner_type_info = struct_info.own_type_index_.has_value()
			? tryGetTypeInfo(*struct_info.own_type_index_)
			: nullptr;

		auto appendBaseInitialization = [&](const BaseClassSpecifier& base, auto& initializers) {
			const StructTypeInfo* base_info =
				tryGetCanonicalStructTypeInfo(base.type_index, owner_type_info);
			if (!base_info) {
				const TypeInfo* unresolved_type = tryGetTypeInfo(base.type_index);
				FLASH_LOG(Types, Debug,
					"Unresolved implicit default-constructor base identity: owner=",
					StringTable::getStringView(struct_info.name),
					", base=", base.name,
					", type_index=", base.type_index.index(),
					", dependent=", unresolved_type && unresolved_type->isDependentPlaceholder(),
					", incomplete=", unresolved_type && unresolved_type->is_incomplete_instantiation_,
					", has_struct=", unresolved_type && unresolved_type->getStructInfo(),
					", alias=", unresolved_type && unresolved_type->isTypeAlias());
				record.has_unresolved_base_initialization = true;
				return;
			}
			if (!hasUsableDefaultConstructor(*base_info)) {
				record.is_deleted = true;
				return;
			}
			if (!base_info->own_type_index_.has_value()) {
				throw InternalError("Implicit default-constructor base plan has no TypeIndex");
			}
			initializers.push_back({
				*base_info->own_type_index_,
				base.offset});
		};

		for (const BaseClassSpecifier& virtual_base : struct_info.virtual_bases) {
			appendBaseInitialization(
				virtual_base,
				record.complete_object_virtual_base_initializers);
		}
		for (const BaseClassSpecifier& direct_base : struct_info.base_classes) {
			if (!direct_base.is_virtual) {
				appendBaseInitialization(
					direct_base,
					record.base_object_direct_base_initializers);
			}
		}

		for (size_t member_index = 0; member_index < struct_info.members.size(); ++member_index) {
			const StructMember& member = struct_info.members[member_index];
			if (!struct_info.isPotentiallyConstructedByDefaultConstructor(member)) {
				continue;
			}
			size_t element_count = 1;
			if (member.is_array) {
				for (size_t dimension : member.array_dimensions) {
					element_count *= dimension;
				}
			}
			if (element_count == 0 || member.size % element_count != 0) {
				throw InternalError("Implicit default-constructor member array has invalid layout metadata");
			}
			const size_t element_stride = member.size / element_count;
			if (member.default_initializer.has_value()) {
				const ASTNode& initializer = *member.default_initializer;
				if (member.type_index.category() == TypeCategory::Struct &&
					member.pointer_depth == 0 && initializer.is<InitializerListNode>() &&
					initializer.as<InitializerListNode>().initializers().empty()) {
					const StructTypeInfo* member_info = tryGetStructTypeInfo(member.type_index);
					if (!member_info || !hasUsableDefaultConstructor(*member_info)) {
						record.is_deleted = true;
						continue;
					}
					record.member_initializers.push_back({
						member_index,
						ImplicitDefaultMemberInitializationKind::DefaultConstructor,
						element_count,
						element_stride});
					continue;
				}
				record.member_initializers.push_back({
					member_index,
					ImplicitDefaultMemberInitializationKind::DefaultMemberInitializer,
					element_count,
					element_stride});
				continue;
			}
			if (member.is_reference()) {
				record.is_deleted = true;
				continue;
			}
			// C++20 [class.default.ctor]: a const-qualified non-class member
			// object (including a pointer object or array element) needs a DMI.
			if (hasCVQualifier(member.member_cv_qualifier, CVQualifier::Const) &&
				(member.type_index.category() != TypeCategory::Struct || member.pointer_depth > 0)) {
				record.is_deleted = true;
				continue;
			}
			if (member.type_index.category() != TypeCategory::Struct || member.pointer_depth != 0) {
				continue;
			}

			const StructTypeInfo* member_info = tryGetStructTypeInfo(member.type_index);
			if (!member_info || !hasUsableDefaultConstructor(*member_info)) {
				record.is_deleted = true;
				continue;
			}
			record.member_initializers.push_back({
				member_index,
				ImplicitDefaultMemberInitializationKind::DefaultConstructor,
				element_count,
				element_stride});
		}
	}
}

void SemanticAnalysis::normalizeNamespace(const NamespaceDeclarationNode& ns) {
	for (auto& decl : ns.declarations()) {
		normalizeTopLevelNode(decl);
	}
}

// --- Statement handler ---

void SemanticAnalysis::normalizeStatement(const ASTNode& node, const SemanticContext& ctx) {
	if (!node.has_value())
		return;
	stats_.statements_visited++;

	auto normalizeCondition = [&](const ASTNode& condition_node, bool needs_contextual_bool) {
		if (condition_node.is<VariableDeclarationNode>()) {
			normalizeStatement(condition_node, ctx);
			return;
		}
		if (needs_contextual_bool) {
			tryAnnotateContextualBool(condition_node);
		}
		normalizeExpression(condition_node, ctx);
	};

	if (node.is<BlockNode>()) {
		const auto& block = node.as<BlockNode>();
		if (block.is_synthetic_decl_list()) {
			// Comma-separated declarations ("int x = 3, y = 4;") — no new scope.
			for (const auto& stmt : block.get_statements()) {
				normalizeStatement(stmt, ctx);
			}
		} else {
			normalizeBlock(block, ctx);
		}
	} else if (node.is<StructDeclarationNode>()) {
		normalizeStructDeclaration(node.as<StructDeclarationNode>());
	} else if (node.is<ExpressionNode>()) {
		normalizeExpression(node, ctx);
	} else if (node.is<ReturnStatementNode>()) {
		const auto& ret = node.as<ReturnStatementNode>();
		const auto& expr = ret.expression();
		if (expr.has_value()) {
			normalizeExpression(*expr, ctx);
			// Annotate the return conversion after expression normalization so
			// expression kind-specific semantic state (e.g. resolved operator[]
			// target for ArraySubscriptNode) is available to inferExpressionType.
			if (ctx.current_function_return_type_id) {
				tryAnnotateReturnConversion(*expr, ctx);
			}
		}
	} else if (node.is<VariableDeclarationNode>()) {
		const auto& var = node.as<VariableDeclarationNode>();
		registerOuterTemplateBindingsInScope(var);
		// Record local variable type in the current scope for expression inference
		const auto& decl = var.declaration();
		const ASTNode vtype = decl.type_node();
		CanonicalTypeId decl_type_id{}; // default: invalid (value==0)
		if (vtype.has_value() && vtype.is<TypeSpecifierNode>()) {
			TypeSpecifierNode declared_type = vtype.as<TypeSpecifierNode>();
			applyDeclarationArrayBoundsToTypeSpec(decl, declared_type, *this);
			decl_type_id = canonicalizeType(declared_type);
			if (var.storage_class() != StorageClass::Extern || var.initializer().has_value()) {
				markOdrUsedObjectDestructor(declared_type);
			}
			const StringHandle vname = decl.identifier_token().handle();
			if (vname.isValid())
				addLocalType(vname, decl_type_id);
		}
		const auto& init = var.initializer();
		if (init.has_value()) {
			auto annotateStructInitListCtor = [&]() {
				if (!init->is<InitializerListNode>() || !vtype.has_value() || !vtype.is<TypeSpecifierNode>()) {
					return;
				}
				const TypeSpecifierNode& ts = vtype.as<TypeSpecifierNode>();
				// Array declarations list one initializer per element (or per
				// sub-object); they are not a single constructor argument list.
				if (ts.category() != TypeCategory::Struct || ts.is_array()) {
					return;
				}
				const TypeInfo* type_info = tryGetTypeInfo(ts.type_index());
				const StructTypeInfo* si = type_info ? type_info->getStructInfo() : nullptr;
				const InitializerListNode& il = init->as<InitializerListNode>();
				if (si && si->hasAnyConstructor()) {
					tryAnnotateInitListConstructorArgs(il, *si, ts, decl.identifier_token());
				} else {
					tryAnnotateParenClassTargetConversion(il, ts);
				}
			};


			// For struct types initialized via InitializerListNode (direct-init syntax
			// like `Pair p(42, 3.14)`), annotate each initializer argument with the
			// matching constructor parameter type.
			annotateStructInitListCtor();
			// Normalize the initializer expression first so that expression kind-specific
			// semantic state (e.g. resolved call return types for auto-return functions)
			// is available when inferring the initializer type for copy-init annotation.
			// This mirrors the return-statement pattern where normalizeExpression runs
			// before tryAnnotateReturnConversion.
			normalizeExpression(*init, ctx);
			// Some normalization paths rebuild direct-init initializer-list nodes or
			// materialize late template members while walking the arguments. Refresh the
			// constructor annotation afterward so the final normalized node retains the
			// selected constructor for codegen.
			annotateStructInitListCtor();
			if (init->is<InitializerListNode>() && vtype.has_value() && vtype.is<TypeSpecifierNode>()) {
				const TypeSpecifierNode& declared_type = vtype.as<TypeSpecifierNode>();
				const StructTypeInfo* struct_info = declared_type.category() == TypeCategory::Struct && !declared_type.is_array()
					? tryGetStructTypeInfo(declared_type.type_index())
					: nullptr;
				if (struct_info != nullptr && struct_info->isAggregate()) {
					validateAggregateInitializerAppertainment(
						*struct_info,
						init->as<InitializerListNode>(),
						decl.identifier_token());
				}
			}
			// Annotate the initializer with any needed implicit conversion to the declared type.
			if (decl_type_id) {
				checkMemberFunctionAddressAccessForTarget(*init, decl_type_id);
				tryAnnotateVariableInitializationConversion(
					*init,
					decl_type_id,
					" in variable initialization",
					true);
			}
			// Direct-initialization `T x(arg)` of a scalar from a class argument selects
			// a conversion operator; record it on the single argument for codegen.
			if (init->is<InitializerListNode>() && vtype.has_value() && vtype.is<TypeSpecifierNode>()) {
				const TypeSpecifierNode& declared_type = vtype.as<TypeSpecifierNode>();
				const InitializerListNode& init_list = init->as<InitializerListNode>();
				if (decl_type_id &&
					(declared_type.is_reference() || declared_type.is_rvalue_reference()) &&
					init_list.initializers().size() == 1 &&
					init_list.initializers()[0].is<ExpressionNode>()) {
					tryAnnotateVariableInitializationConversion(
						init_list.initializers()[0],
						decl_type_id,
						" in reference initialization",
						true);
				}
				if (declared_type.category() != TypeCategory::Struct && init_list.initializers().size() == 1) {
					tryAnnotateExplicitConversionByTypeId(
						init_list.initializers()[0], init_list.initializers()[0], declared_type);
				}
			}
			annotateStructInitListCtor();
		}
	} else if (node.is<StructuredBindingNode>()) {
		const auto& binding = node.as<StructuredBindingNode>();
		normalizeStructuredBinding(binding, ctx);
	} else if (node.is<ThrowStatementNode>()) {
		const auto& throw_stmt = node.as<ThrowStatementNode>();
		if (throw_stmt.expression().has_value()) {
			normalizeExpression(*throw_stmt.expression(), ctx);
			publishThrowOperandType(*throw_stmt.expression());
			// [except.throw]/3: throwing a class object copy-initializes the
			// exception object, which ODR-uses its copy or move constructor.
			const ASTNode& thrown = *throw_stmt.expression();
			if (thrown.is<ExpressionNode>()) {
				std::optional<TypeSpecifierNode> thrown_type = getExpressionType(thrown);
				// [expr.throw]/2 adjusts an array operand to a pointer to its first
				// element, so an array operand selects no constructor. A glvalue
				// operand publishes its type as `T&`; the exception object is still
				// copy-initialized from that operand as a `T`.
				const bool thrown_is_array = thrown_type.has_value() && thrown_type->is_array();
				const bool thrown_publishes_object_type = thrown_type.has_value() && !thrown_type->is_reference() &&
					!thrown_type->is_rvalue_reference() && !thrown_is_array;
				if (thrown_type.has_value()) {
					thrown_type->set_reference_qualifier(ReferenceQualifier::None);
				}
				if (thrown_type.has_value() && !thrown_type->is_array() && thrown_type->runtime_pointer_depth() == 0 &&
					thrown_type->category() == TypeCategory::Struct) {
					if (const TypeInfo* thrown_type_info = tryGetTypeInfo(thrown_type->type_index()); thrown_type_info && thrown_type_info->getStructInfo()) {
						const ValueCategory thrown_category = inferExpressionValueCategory(thrown);
						// A prvalue operand initializes the exception object directly,
						// so only a glvalue copy is diagnosed here.
						if (thrown_category != ValueCategory::PRValue) {
							diagnoseDeletedExceptionCopySameTypeConstructor(
								*thrown_type_info->getStructInfo(), thrown_category, thrown_type->cv_qualifier(), throw_stmt.throw_token());
						}
						if (thrown_publishes_object_type) {
							markOdrUsedSameTypeConstructor(*thrown_type_info->getStructInfo(), thrown_category != ValueCategory::LValue, thrown_type->cv_qualifier());
						}
					}
				}
			}
		}
	} else if (node.is<IfStatementNode>()) {
		const auto& stmt = node.as<IfStatementNode>();
		// C++17 [stmt.if]/2: variables declared in the init-statement go out of
		// scope at the end of the if statement.  Push/pop a scope to mirror this.
		pushScope();
		if (stmt.has_init()) {
			normalizeStatement(stmt.get_init_statement().value(), ctx);
		}
		normalizeCondition(stmt.get_condition(), true);
		normalizeStatement(stmt.get_then_statement(), ctx);
		if (stmt.has_else()) {
			normalizeStatement(stmt.get_else_statement().value(), ctx);
		}
		popScope();
	} else if (node.is<ForStatementNode>()) {
		const auto& stmt = node.as<ForStatementNode>();
		// C++20 [stmt.for]/1: the init-statement's scope extends to the end of
		// the for statement.  Push/pop a scope to prevent type leakage.
		pushScope();
		if (stmt.has_init()) {
			normalizeStatement(stmt.get_init_statement().value(), ctx);
		}
		if (stmt.has_condition()) {
			// `true` means the condition is contextually converted to bool.
			normalizeCondition(stmt.get_condition().value(), true);
		}
		if (stmt.has_update()) {
			normalizeExpression(stmt.get_update_expression().value(), ctx);
		}
		normalizeStatement(stmt.get_body_statement(), ctx);
		popScope();
	} else if (node.is<WhileStatementNode>()) {
		const auto& stmt = node.as<WhileStatementNode>();
		const bool has_condition_decl = stmt.get_condition().is<VariableDeclarationNode>();
		if (has_condition_decl) {
			pushScope();
		}
		normalizeCondition(stmt.get_condition(), true);
		normalizeStatement(stmt.get_body_statement(), ctx);
		if (has_condition_decl) {
			popScope();
		}
	} else if (node.is<DoWhileStatementNode>()) {
		const auto& stmt = node.as<DoWhileStatementNode>();
		normalizeStatement(stmt.get_body_statement(), ctx);
		// C++20 [stmt.do]: the condition is contextually converted to bool.
		normalizeCondition(stmt.get_condition(), true);
	} else if (node.is<SwitchStatementNode>()) {
		const auto& stmt = node.as<SwitchStatementNode>();
		const bool has_condition_decl = stmt.get_condition().is<VariableDeclarationNode>();
		if (has_condition_decl) {
			pushScope();
		}
		normalizeCondition(stmt.get_condition(), false);
		normalizeStatement(stmt.get_body(), ctx);
		if (has_condition_decl) {
			popScope();
		}
	} else if (node.is<CaseLabelNode>()) {
		const auto& case_node = node.as<CaseLabelNode>();
		if (case_node.get_case_value().is<ExpressionNode>()) {
			normalizeExpression(case_node.get_case_value(), ctx);
		}
		if (case_node.has_statement()) {
			normalizeStatement(*case_node.get_statement(), ctx);
		}
	} else if (node.is<DefaultLabelNode>()) {
		const auto& default_node = node.as<DefaultLabelNode>();
		if (default_node.has_statement()) {
			normalizeStatement(*default_node.get_statement(), ctx);
		}
	} else if (node.is<RangedForStatementNode>()) {
		const auto& stmt = node.as<RangedForStatementNode>();
		pushScope();
		if (stmt.has_init_statement()) {
			normalizeStatement(*stmt.get_init_statement(), ctx);
		}
		normalizeExpression(stmt.get_range_expression(), ctx);
		ASTNode loop_decl_node = normalizeRangedForLoopDecl(stmt);
		if (loop_decl_node.is<DeclarationNode>()) {
			const auto& loop_decl = loop_decl_node.as<DeclarationNode>();
			const ASTNode loop_type_node = loop_decl.type_node();
			if (loop_type_node.is<TypeSpecifierNode>()) {
				TypeSpecifierNode loop_type = loop_type_node.as<TypeSpecifierNode>();
				applyDeclarationArrayBoundsToTypeSpec(loop_decl, loop_type, *this);
				const CanonicalTypeId tid = canonicalizeType(loop_type);
				const StringHandle name = loop_decl.identifier_token().handle();
				if (name.isValid()) {
					addLocalType(name, tid);
				}
			}
		}
		normalizeStatement(stmt.get_body_statement(), ctx);
		popScope();
	} else if (node.is<TryStatementNode>()) {
		const auto& stmt = node.as<TryStatementNode>();
		normalizeStatement(stmt.try_block(), ctx);
		for (const auto& handler : stmt.catch_clauses()) {
			if (handler.is<CatchClauseNode>()) {
				pushScope();
				auto guard = ScopeGuard([this]() { popScope(); });
				const auto& catch_clause = handler.as<CatchClauseNode>();
				if (catch_clause.exception_declaration().has_value() &&
					catch_clause.exception_declaration()->is<DeclarationNode>()) {
					const auto& catch_decl = catch_clause.exception_declaration()->as<DeclarationNode>();
					TypeSpecifierNode catch_type = catch_decl.type_specifier_node();
					applyDeclarationArrayBoundsToTypeSpec(catch_decl, catch_type, *this);
					const CanonicalTypeId tid = canonicalizeType(catch_type);
					const StringHandle name = catch_decl.identifier_token().handle();
					if (name.isValid()) {
						addLocalType(name, tid);
					}
					// [except.handle]/15: a by-value handler parameter is copy-initialized
					// from the exception object, which ODR-uses that class's copy ctor.
					// [except.handle]/2 adjusts an array handler to a pointer, so it
					// selects no constructor.
					if (!catch_type.is_reference() && !catch_type.is_rvalue_reference() && !catch_type.is_array() &&
						catch_type.runtime_pointer_depth() == 0 && catch_type.category() == TypeCategory::Struct) {
						if (const TypeInfo* catch_type_info = tryGetTypeInfo(catch_type.type_index()); catch_type_info && catch_type_info->getStructInfo()) {
							// The exception object is an lvalue, so a by-value
							// handler parameter is copy-initialized from it.
							diagnoseDeletedExceptionCopySameTypeConstructor(*catch_type_info->getStructInfo(), ValueCategory::LValue, CVQualifier::None, catch_type.token());
							markOdrUsedSameTypeConstructor(*catch_type_info->getStructInfo(), false, CVQualifier::None);
						}
					}
				}
				normalizeStatement(catch_clause.body(), ctx);
			}
		}
	} else if (node.is<SehTryExceptStatementNode>()) {
		const auto& stmt = node.as<SehTryExceptStatementNode>();
		normalizeStatement(stmt.try_block(), ctx);
		const auto& except_clause = stmt.except_clause();
		if (except_clause.is<SehExceptClauseNode>()) {
			const auto& clause = except_clause.as<SehExceptClauseNode>();
			// Visit filter expression: unwrap SehFilterExpressionNode and annotate inner expr
			const auto& filter_expr_node = clause.filter_expression();
			if (filter_expr_node.is<SehFilterExpressionNode>()) {
				const auto& inner_expr = filter_expr_node.as<SehFilterExpressionNode>().expression();
				if (inner_expr.is<ExpressionNode>()) {
					normalizeExpression(inner_expr, ctx);
				}
			}
			// Visit except body
			normalizeStatement(clause.body(), ctx);
		}
	} else if (node.is<SehTryFinallyStatementNode>()) {
		const auto& stmt = node.as<SehTryFinallyStatementNode>();
		normalizeStatement(stmt.try_block(), ctx);
		const auto& finally_clause = stmt.finally_clause();
		if (finally_clause.is<SehFinallyClauseNode>()) {
			normalizeStatement(finally_clause.as<SehFinallyClauseNode>().body(), ctx);
		}
	}
	// BreakStatementNode, ContinueStatementNode, GotoStatementNode,
	// LabelStatementNode, ThrowStatementNode, etc. - no children to walk in Phase 1
}

void SemanticAnalysis::normalizeStructuredBinding(const StructuredBindingNode& binding, const SemanticContext& ctx) {
	normalizeExpression(binding.initializer(), ctx);
	structured_binding_plans_.erase(&binding);
	journalPointerCacheWrite(&binding);

	auto initializer_type_opt = getExpressionType(binding.initializer());
	if (!initializer_type_opt.has_value()) {
		return;
	}

	const TypeSpecifierNode& initializer_type = *initializer_type_opt;
	if (initializer_type.category() != TypeCategory::Struct || !initializer_type.type_index().is_valid()) {
		return;
	}

	const TypeInfo* init_type_info = tryGetTypeInfo(initializer_type.type_index());
	if (!init_type_info) {
		return;
	}

	TemplateTypeArg object_type_arg;
	object_type_arg.type_index = initializer_type.type_index();
	object_type_arg.setType(initializer_type.category());

	struct StructuredBindingTupleProtocolLookup {
		struct TemplateLookupSet {
			std::vector<TemplateNameLookupCandidate> candidates;
			std::vector<StringHandle> ordered_lookup_names;
		};

		explicit StructuredBindingTupleProtocolLookup(const Parser& parser_ref, NamespaceHandle owner_ns, StringHandle type_name_handle)
			: parser(parser_ref),
			  owner_namespace(owner_ns),
			  struct_type_name(type_name_handle),
			  tuple_size_name(tupleSizeNameHandle()),
			  tuple_element_name(tupleElementNameHandle()),
			  get_name(getNameHandle()),
			  type_alias_name(typeAliasNameHandle()),
			  std_name(stdNamespaceNameHandle()),
			  std_namespace(gNamespaceRegistry.getOrCreateNamespace(NamespaceRegistry::GLOBAL_NAMESPACE, std_name)) {
		}

		TemplateLookupSet resolveTemplateCandidates(
			StringHandle protocol_name,
			TemplateDeclarationKind expected_kind) const {
			TemplateLookupSet lookup_set;
			// Per [dcl.struct.bind]/3: member get takes priority over non-member get
			if (expected_kind == TemplateDeclarationKind::FunctionTemplate) {
				appendStructMemberTemplateCandidates(protocol_name, expected_kind, lookup_set);
			}
			appendNamespaceAwareLookupCandidates(protocol_name, expected_kind, lookup_set);
			return lookup_set;
		}

		// Builds "StructName::protocol_name" for member function template lookup
		void appendStructMemberTemplateCandidates(
			StringHandle protocol_name,
			TemplateDeclarationKind expected_kind,
			TemplateLookupSet& lookup_set) const {
			if (!struct_type_name.isValid()) {
				return;
			}

			TemplateNameLookupRequest member_request = parser.makeTemplateNameLookupRequest(
				protocol_name,
				TemplateNameLookupKind::Member,
				false);
			member_request.owner_name = struct_type_name;
			appendLookupResultCandidates(
				member_request,
				expected_kind,
				lookup_set);

			StringBuilder member_name_builder;
			member_name_builder.append(struct_type_name.view());
			member_name_builder.append("::");
			member_name_builder.append(protocol_name.view());
			pushUniqueName(
				lookup_set.ordered_lookup_names,
				StringTable::getOrInternStringHandle(member_name_builder.commit()));
		}

		const Parser& parser;
		NamespaceHandle owner_namespace;
		const StringHandle struct_type_name;
		const StringHandle tuple_size_name;
		const StringHandle tuple_element_name;
		const StringHandle get_name;
		const StringHandle type_alias_name;

	private:
		static StringHandle tupleSizeNameHandle() {
			static const StringHandle handle = StringTable::getOrInternStringHandle("tuple_size");
			return handle;
		}

		static StringHandle tupleElementNameHandle() {
			static const StringHandle handle = StringTable::getOrInternStringHandle("tuple_element");
			return handle;
		}

		static StringHandle getNameHandle() {
			static const StringHandle handle = StringTable::getOrInternStringHandle("get");
			return handle;
		}

		static StringHandle typeAliasNameHandle() {
			static const StringHandle handle = StringTable::getOrInternStringHandle("type");
			return handle;
		}

		static StringHandle stdNamespaceNameHandle() {
			static const StringHandle handle = StringTable::getOrInternStringHandle("std");
			return handle;
		}

		static void pushUniqueName(std::vector<StringHandle>& names, StringHandle name) {
			if (!name.isValid()) {
				return;
			}
			if (std::find(names.begin(), names.end(), name) == names.end()) {
				names.push_back(name);
			}
		}

		static void pushUniqueCandidate(
			TemplateLookupSet& lookup_set,
			const TemplateNameLookupCandidate& candidate) {
			auto matches_candidate = [&](const TemplateNameLookupCandidate& existing) {
				return existing.identity.kind == candidate.identity.kind &&
					   existing.identity.lookup_name == candidate.identity.lookup_name &&
					   existing.identity.declaration_address == candidate.identity.declaration_address;
			};
			if (std::find_if(lookup_set.candidates.begin(), lookup_set.candidates.end(), matches_candidate) ==
				lookup_set.candidates.end()) {
				lookup_set.candidates.push_back(candidate);
			}
		}

		void appendLookupResultCandidates(
			const TemplateNameLookupRequest& lookup_request,
			TemplateDeclarationKind expected_kind,
			TemplateLookupSet& lookup_set) const {
			TemplateNameLookupResult lookup_result = parser.lookupTemplateName(lookup_request);
			for (const TemplateNameLookupCandidate& candidate : lookup_result.candidates) {
				if (candidate.identity.kind != expected_kind) {
					continue;
				}
				pushUniqueCandidate(lookup_set, candidate);
				pushUniqueName(lookup_set.ordered_lookup_names, candidate.identity.lookup_name);
			}
		}

		void appendOwnerNamespaceLookupCandidates(
			StringHandle protocol_name,
			TemplateDeclarationKind expected_kind,
			TemplateLookupSet& lookup_set) const {
			NamespaceHandle current_owner = owner_namespace;
			while (current_owner.isValid() && !current_owner.isGlobal()) {
				StringHandle qualified_name = gNamespaceRegistry.buildQualifiedIdentifier(current_owner, protocol_name);
				TemplateNameLookupRequest lookup_request = parser.makeTemplateNameLookupRequest(
					qualified_name,
					TemplateNameLookupKind::Qualified,
					false);
				lookup_request.definition_namespace = current_owner;
				appendLookupResultCandidates(
					lookup_request,
					expected_kind,
					lookup_set);
				current_owner = gNamespaceRegistry.getParent(current_owner);
			}
		}

		void appendNamespaceAwareLookupCandidates(
			StringHandle protocol_name,
			TemplateDeclarationKind expected_kind,
			TemplateLookupSet& lookup_set) const {
			appendOwnerNamespaceLookupCandidates(protocol_name, expected_kind, lookup_set);
			TemplateNameLookupRequest ordinary_request = parser.makeTemplateNameLookupRequest(
				protocol_name,
				TemplateNameLookupKind::Ordinary,
				false);
			appendLookupResultCandidates(
				ordinary_request,
				expected_kind,
				lookup_set);
			if (std_namespace.isValid() && !std_namespace.isGlobal()) {
				StringHandle std_qualified_name = gNamespaceRegistry.buildQualifiedIdentifier(std_namespace, protocol_name);
				TemplateNameLookupRequest std_qualified_request = parser.makeTemplateNameLookupRequest(
					std_qualified_name,
					TemplateNameLookupKind::Qualified,
					false);
				std_qualified_request.definition_namespace = std_namespace;
				appendLookupResultCandidates(
					std_qualified_request,
					expected_kind,
					lookup_set);
			}
		}

		const StringHandle std_name;
		NamespaceHandle std_namespace;
	};

	const StructuredBindingTupleProtocolLookup protocol_lookup(parser(), init_type_info->namespaceHandle(), init_type_info->name());

	StructuredBindingTupleProtocolLookup::TemplateLookupSet tuple_size_lookup_set = protocol_lookup.resolveTemplateCandidates(
		protocol_lookup.tuple_size_name,
		TemplateDeclarationKind::ClassTemplate);
	StructuredBindingTupleProtocolLookup::TemplateLookupSet tuple_element_lookup_set = protocol_lookup.resolveTemplateCandidates(
		protocol_lookup.tuple_element_name,
		TemplateDeclarationKind::ClassTemplate);
	StructuredBindingTupleProtocolLookup::TemplateLookupSet get_lookup_set = protocol_lookup.resolveTemplateCandidates(
		protocol_lookup.get_name,
		TemplateDeclarationKind::FunctionTemplate);

	auto resolve_struct_specialization = [&](
		const StructuredBindingTupleProtocolLookup::TemplateLookupSet& lookup_set,
		std::span<const TemplateTypeArg> template_args) -> const StructDeclarationNode* {
		auto find_struct_specialization = [&](std::span<const StringHandle> template_names, bool use_exact_match) -> const StructDeclarationNode* {
			for (StringHandle template_name : template_names) {
				if (!template_name.isValid()) {
					continue;
				}
				std::optional<ASTNode> specialization = use_exact_match
					? lookupExactClassSpecializationForReader(parser(), template_name.view(), template_args)
					: gTemplateRegistry.matchSpecializationPattern(template_name.view(), template_args, parser());
				if (!specialization.has_value() || !specialization->is<StructDeclarationNode>()) {
					continue;
				}
				return &specialization->as<StructDeclarationNode>();
			}
			return nullptr;
		};

		// First pass: exact specialization matches across semantic lookup candidates.
		if (const StructDeclarationNode* exact = find_struct_specialization(lookup_set.ordered_lookup_names, true)) {
			return exact;
		}
		// Second pass: pattern matches across semantic lookup candidates.
		if (const StructDeclarationNode* pattern = find_struct_specialization(lookup_set.ordered_lookup_names, false)) {
			return pattern;
		}
		return nullptr;
	};

	auto resolve_get_specialization = [&](
		const StructuredBindingTupleProtocolLookup::TemplateLookupSet& lookup_set,
		std::span<const TemplateTypeArg> get_template_args,
		bool hidden_object_is_const) -> std::optional<ASTNode> {
		auto collect_matches = [&](std::span<const StringHandle> template_names, bool use_exact_match) {
			std::vector<ASTNode> matches;
			for (StringHandle template_name : template_names) {
				if (!template_name.isValid()) {
					continue;
				}
				std::optional<ASTNode> spec = use_exact_match
					? lookupExactClassSpecializationForReader(parser(), template_name.view(), get_template_args)
					: gTemplateRegistry.matchSpecializationPattern(template_name.view(), get_template_args, parser());
				if (spec.has_value()) {
					matches.push_back(std::move(*spec));
				}
			}
			return matches;
		};

		auto pick_best = [&](const std::vector<ASTNode>& candidates) -> std::optional<ASTNode> {
			std::optional<ASTNode> fallback;
			for (const auto& candidate : candidates) {
				const FunctionDeclarationNode* fn = get_function_decl_node(candidate);
				if (!fn) {
					if (!fallback.has_value()) {
						fallback = candidate;
					}
					continue;
				}
				if (fn->is_const_member_function() == hidden_object_is_const) {
					return candidate;
				}
				if (!fallback.has_value()) {
					fallback = candidate;
				}
			}
			if (fallback.has_value()) {
				return fallback;
			}
			return std::nullopt;
		};

		auto is_member_get = [](const ASTNode& candidate) -> bool {
			if (const FunctionDeclarationNode* fn = get_function_decl_node(candidate)) {
				return fn->is_member_function();
			}
			return false;
		};

		auto pick_best_with_member_filter = [&](const std::vector<ASTNode>& candidates, bool want_member) -> std::optional<ASTNode> {
			std::vector<ASTNode> filtered;
			filtered.reserve(candidates.size());
			for (const auto& candidate : candidates) {
				if (is_member_get(candidate) == want_member) {
					filtered.push_back(candidate);
				}
			}
			return pick_best(filtered);
		};

		auto resolve_for_member_preference = [&](bool want_member) -> std::optional<ASTNode> {
			// First pass: exact specializations across semantic lookup candidates.
			std::vector<ASTNode> exact_matches = collect_matches(lookup_set.ordered_lookup_names, true);
			if (auto best = pick_best_with_member_filter(exact_matches, want_member)) {
				return best;
			}
			// Second pass: pattern specializations across semantic lookup candidates.
			std::vector<ASTNode> pattern_matches = collect_matches(lookup_set.ordered_lookup_names, false);
			return pick_best_with_member_filter(pattern_matches, want_member);
		};

		// Per [dcl.struct.bind]/3 intent: prefer member get protocol when it is usable.
		if (auto member = resolve_for_member_preference(true)) {
			return member;
		}
		return resolve_for_member_preference(false);
	};

	auto resolve_type_info = [&](const StructDeclarationNode* struct_decl) -> const TypeInfo* {
		if (!struct_decl) {
			return nullptr;
		}
		if (const TypeInfo* type_info = findTypeByName(struct_decl->name())) {
			return type_info;
		}
		auto type_it = getTypesByNameMap().find(struct_decl->name());
		return (type_it != getTypesByNameMap().end()) ? type_it->second : nullptr;
	};

	std::vector<TemplateTypeArg> tuple_size_args = {object_type_arg};
	const StructDeclarationNode* tuple_size_decl = resolve_struct_specialization(tuple_size_lookup_set, tuple_size_args);
	if (!tuple_size_decl) {
		// Aggregate decomposition ([dcl.struct.bind]/4): the number of identifiers
		// must equal the number of non-static data members of the initializer type.
		const StructTypeInfo* aggregate_struct_info =
			(!init_type_info->is_incomplete_instantiation_ && !init_type_info->isDependentPlaceholder())
				? init_type_info->getStructInfo()
				: nullptr;
		if (aggregate_struct_info != nullptr) {
			size_t data_member_count = 0;
			for (const StructMember& member : aggregate_struct_info->members) {
				if (member.access == AccessSpecifier::Public) {
					++data_member_count;
				}
			}
			if (binding.identifiers().size() != data_member_count) {
				throw makeStructuredCompileError(
					context_.diagnostics(),
					DiagnosticId::StructuredBindingMemberCountMismatch,
					DiagnosticSeverity::Error,
					SourceLocation::fromToken(binding.bracket_token()),
					StringBuilder()
						.append("structured binding declares ")
						.append(static_cast<int64_t>(binding.identifiers().size()))
						.append(" identifier(s) but the initializer has ")
						.append(static_cast<int64_t>(data_member_count))
						.append(" non-static data member(s)")
						.commit(),
					{});
			}
		}
		return;	// aggregate decomposition path
	}

	auto rejectStructuredBindingTupleProtocol = [&](std::string_view reason) -> void {
		throw makeStructuredCompileError(
			context_.diagnostics(),
			DiagnosticId::StructuredBindingTupleLikeProtocolFailure,
			DiagnosticSeverity::Error,
			SourceLocation::fromToken(binding.bracket_token()),
			reason,
			{});
	};

	const TypeInfo* tuple_size_type_info = resolve_type_info(tuple_size_decl);
	if (!tuple_size_type_info) {
		rejectStructuredBindingTupleProtocol("structured binding tuple-like protocol failed: unable to resolve tuple_size specialization type info");
	}

	size_t tuple_size_value = 0;
	NamespaceHandle tuple_size_scope = gNamespaceRegistry.getOrCreateNamespace(
		NamespaceRegistry::GLOBAL_NAMESPACE,
		tuple_size_type_info->name());
	Token tuple_size_value_token(Token::Type::Identifier, "value"sv, 0, 0, 0);
	ASTNode tuple_size_value_expr = ASTNode::emplace_node<ExpressionNode>(
		QualifiedIdentifierNode(tuple_size_scope, tuple_size_value_token));

	ConstExpr::EvaluationContext eval_ctx(symbols_, *this);
	auto eval_result = ConstExpr::Evaluator::evaluate(tuple_size_value_expr, eval_ctx);
	if (!eval_result.success()) {
		rejectStructuredBindingTupleProtocol("structured binding tuple-like protocol failed: cannot evaluate tuple_size::value");
	}
	if (eval_result.is_uint()) {
		tuple_size_value = static_cast<size_t>(eval_result.as_uint_raw());
	} else {
		long long signed_tuple_size = eval_result.as_int();
		if (signed_tuple_size < 0) {
			rejectStructuredBindingTupleProtocol("structured binding tuple-like protocol failed: tuple_size::value is negative");
		}
		tuple_size_value = static_cast<size_t>(signed_tuple_size);
	}

	if (binding.identifiers().size() != tuple_size_value) {
		rejectStructuredBindingTupleProtocol("structured binding tuple-like protocol failed: identifier count does not match tuple_size::value");
	}

	auto make_index_arg = [](size_t index, TypeCategory index_type) -> TemplateTypeArg {
		TemplateTypeArg index_arg;
		index_arg.setType(index_type);
		index_arg.is_value = true;
		index_arg.value = static_cast<int64_t>(index);
		return index_arg;
	};

	const TypeCategory index_arg_candidates[] = {
		TypeCategory::UnsignedLong,
		TypeCategory::UnsignedLongLong,
		TypeCategory::UnsignedInt,
		TypeCategory::LongLong,
		TypeCategory::Int
	};

	StringHandle type_alias_name = protocol_lookup.type_alias_name;

	StructuredBindingPlan plan;
	plan.decomposition_kind = StructuredBindingDecompositionKind::TupleLike;
	plan.tuple_elements.reserve(tuple_size_value);

	for (size_t i = 0; i < tuple_size_value; ++i) {
		const StructDeclarationNode* tuple_element_decl = nullptr;
		TemplateTypeArg resolved_index_arg;
		for (TypeCategory index_type : index_arg_candidates) {
			TemplateTypeArg index_arg = make_index_arg(i, index_type);
			std::vector<TemplateTypeArg> tuple_element_args = {index_arg, object_type_arg};
			tuple_element_decl = resolve_struct_specialization(tuple_element_lookup_set, tuple_element_args);
			if (tuple_element_decl) {
				resolved_index_arg = index_arg;
				break;
			}
		}
		if (!tuple_element_decl) {
			rejectStructuredBindingTupleProtocol("structured binding tuple-like protocol failed: missing tuple_element specialization");
		}

		const TypeAliasDecl* type_alias = nullptr;
		for (const auto& alias : tuple_element_decl->type_aliases()) {
			if (alias.alias_name == type_alias_name) {
				type_alias = &alias;
				break;
			}
		}
		if (!type_alias) {
			rejectStructuredBindingTupleProtocol("structured binding tuple-like protocol failed: tuple_element specialization is missing alias 'type'");
		}

		const TypeSpecifierNode* element_type_spec = nullptr;
		if (type_alias->type_node.is<TypeSpecifierNode>()) {
			element_type_spec = &type_alias->type_node.as<TypeSpecifierNode>();
		} else if (type_alias->type_node.is<DeclarationNode>()) {
			element_type_spec = &type_alias->type_node.as<DeclarationNode>().type_specifier_node();
		}
		if (!element_type_spec) {
			rejectStructuredBindingTupleProtocol("structured binding tuple-like protocol failed: tuple_element::type is not a resolvable type");
		}

		std::optional<ASTNode> get_spec;
		{
			// Per [dcl.struct.bind]/3: e.get<I>() is resolved by overload resolution using
			// the hidden object's cv-qualification. Prefer a specialization whose
			// is_const_member_function() matches the binding's const-qualifier; fall back
			// to any matching specialization if no qualifier-matched overload exists.
			const bool hidden_object_is_const = binding.is_const();

			auto try_lookup_get_for_index = [&](const TemplateTypeArg& index_arg) -> std::optional<ASTNode> {
				std::vector<TemplateTypeArg> get_template_args = {index_arg};
				return resolve_get_specialization(get_lookup_set, get_template_args, hidden_object_is_const);
			};

			// First try the same canonicalized index category that matched tuple_element.
			get_spec = try_lookup_get_for_index(resolved_index_arg);

			// Fallback: explicit specialization arguments for non-type template params are
			// converted to the parameter type, so `template<unsigned long I> ... get<0>(...)`
			// may be keyed as a different integral category than the tuple_element path.
			// Probe all integral index candidates to keep tuple-like lookup robust.
			if (!get_spec.has_value()) {
				for (TypeCategory index_type : index_arg_candidates) {
					TemplateTypeArg alt_index_arg = make_index_arg(i, index_type);
					get_spec = try_lookup_get_for_index(alt_index_arg);
					if (get_spec.has_value()) {
						break;
					}
				}
			}
		}
		if (!get_spec.has_value()) {
			rejectStructuredBindingTupleProtocol("structured binding tuple-like protocol failed: missing get<I>(...) specialization");
		}

		const FunctionDeclarationNode* get_func = get_function_decl_node(*get_spec);
		if (!get_func) {
			rejectStructuredBindingTupleProtocol("structured binding tuple-like protocol failed: get<I> specialization is not a function declaration");
		}

		const DeclarationNode& decl_node = get_func->decl_node();
		const TypeSpecifierNode& return_type = decl_node.type_specifier_node();

		std::vector<TypeSpecifierNode> param_types;
		for (const auto& param : get_func->parameter_nodes()) {
			param_types.push_back(param.as<DeclarationNode>().type_specifier_node());
		}

		std::vector<int64_t> template_args = {static_cast<int64_t>(i)};
		StringHandle struct_name_for_mangle{};
		if (get_func->is_member_function()) {
			struct_name_for_mangle = StringTable::getOrInternStringHandle(get_func->parent_struct_name());
		} else if (!get_func->namespace_handle().isGlobal()) {
			struct_name_for_mangle = gNamespaceRegistry.getQualifiedNameHandle(get_func->namespace_handle());
		}
		bool is_const_method = get_func->is_const_member_function();
		auto mangled = NameMangling::generateMangledNameWithTemplateArgs(decl_node.identifier_token().value(), return_type, param_types, template_args,
			get_func->is_variadic(), struct_name_for_mangle, get_func->namespace_handle(), is_const_method, get_func->function_reference_qualifier());

		TypeCategory element_type = element_type_spec->type();
		TypeIndex element_type_index = element_type_spec->type_index();
		if (!element_type_index.is_valid()) {
			element_type_index = nativeTypeIndex(element_type).withCategory(element_type);
		}
		SizeInBits element_size{static_cast<int>(element_type_spec->size_in_bits())};
		if (!element_size.is_set()) {
			if (const TypeInfo* element_type_info = tryGetTypeInfo(element_type_index)) {
				element_size = element_type_info->sizeInBits();
			}
		}
		if (!element_size.is_set()) {
			element_size = SizeInBits{get_type_size_bits(element_type)};
		}

		plan.tuple_elements.push_back({
			StringTable::getOrInternStringHandle(mangled.view()),
			element_type,
			element_type_index,
			element_size
		});

		TypeSpecifierNode local_binding_type = *element_type_spec;
		if (!local_binding_type.type_index().is_valid() && element_type_index.is_valid()) {
			local_binding_type.set_type_index(element_type_index);
		}
		CanonicalTypeId binding_type_id = canonicalizeType(local_binding_type);
		StringHandle binding_name = binding.identifiers()[i];
		if (binding_name.isValid()) {
			addLocalType(binding_name, binding_type_id);
		}
	}

	structured_binding_plans_[&binding] = std::move(plan);
	journalPointerCacheWrite(&binding);
}

void SemanticAnalysis::normalizeBlock(const BlockNode& block, const SemanticContext& ctx) {
	pushScope();
	for (auto& stmt : block.get_statements()) {
		normalizeStatement(stmt, ctx);
	}
	popScope();
}

// --- Expression handler (Phase 2: counting + type inference for annotatable nodes) ---

void SemanticAnalysis::normalizeUnevaluatedOperand(ASTNode node, const SemanticContext& ctx) {
	SemanticContext operand_ctx = ctx;
	operand_ctx.flags = operand_ctx.flags | SemanticContextFlags::UnevaluatedOperand;
	normalizeExpression(node, operand_ctx);
}

SemanticExprInfo SemanticAnalysis::normalizeExpression(ASTNode node, const SemanticContext& ctx) {
	if (!node.has_value())
		return {};
	stats_.expressions_visited++;

	if (node.is<InitializerListNode>()) {
		for (const auto& initializer : node.as<InitializerListNode>().initializers()) {
			normalizeExpression(initializer, ctx);
		}
		return {};
	}

	// Walk children for counting; Phase 2 type annotation is done in tryAnnotateReturnConversion.

	if (node.is<ExpressionNode>()) {
		// Walk into variant-based expression nodes to count children
		auto& expr = node.as<ExpressionNode>();
		std::visit([&](auto& e) {
			using T = std::decay_t<decltype(e)>;
			if constexpr (std::is_same_v<T, BinaryOperatorNode>) {
				const std::string_view op = e.op();
				const bool is_arithmetic = tok::isArithmeticBinaryOp(op);
				// C++20 [expr.bit.and], [expr.bit.or], [expr.bit.xor]:
				// usual arithmetic conversions are performed on the operands.
				const bool is_bitwise = tok::isBitwiseBinaryOp(op);
				const bool is_comparison = tok::isComparisonOp(op);
				const bool is_logical = tok::isLogicalOp(op);
				// C++20 [expr.shift]: shift operands undergo independent integral
				// promotions, NOT usual arithmetic conversions.
				const bool is_shift = tok::isShiftOp(op) || tok::isShiftAssignmentOp(op);
				const bool is_compound_assign = isCompoundAssignmentOp(op);
				const bool is_assignment = tok::isAssignmentOp(op);
				const bool is_spaceship = op == "<=>";
				const bool needs_binary_type_inference =
					(is_arithmetic || is_bitwise || is_comparison || is_compound_assign || is_shift || is_spaceship) &&
					e.get_lhs().template is<ExpressionNode>() &&
					e.get_rhs().template is<ExpressionNode>();
				CanonicalTypeId lhs_type_id{};
				CanonicalTypeId rhs_type_id{};
				// C++20 [expr.log.and], [expr.log.or]: each operand is
				// contextually converted to bool.
				if (is_logical) {
					tryAnnotateContextualBool(e.get_lhs());
					tryAnnotateContextualBool(e.get_rhs());
				}
				CanonicalTypeId assignment_lhs_type_id{};
				if (is_assignment && e.get_lhs().template is<ExpressionNode>()) {
					assignment_lhs_type_id = inferExpressionType(e.get_lhs());
					if (assignment_lhs_type_id &&
						isCanonicalObjectConstQualified(
							type_context_.get(assignment_lhs_type_id))) {
						throw makeStructuredCompileError(
							context_.diagnostics(),
							DiagnosticId::AssignmentToConstObject,
							DiagnosticSeverity::Error,
							SourceLocation(),
							"Assignment to const-qualified expression is not allowed",
							{});
					}
				}
				// For simple assignment, annotate the RHS with the LHS type.
				if (op == "=" &&
					e.get_lhs().template is<ExpressionNode>() &&
					e.get_rhs().template is<ExpressionNode>()) {
					if (assignment_lhs_type_id) {
						const CanonicalTypeId rhs_id = inferExpressionType(e.get_rhs());
						tryAnnotateConversionByTypeId(e.get_rhs(), assignment_lhs_type_id, rhs_id);
						diagnoseScopedEnumConversion(e.get_rhs(), assignment_lhs_type_id,
													 " in assignment", rhs_id);
					}
				}
				// Phase 5 Slice G item #4: mark resolved operator overloads
				// as ODR-used so instantiated-struct member operator bodies
				// are materialized by the end-of-sema drain's ODR-use pass.
				// Free-function operator overloads are top-level (not lazy
				// members of an instantiation) so they need no marking here.
				if (e.has_resolved_member_operator_overload()) {
					if (const StructMemberFunction* member_overload =
							e.resolved_member_operator_overload()) {
						markResolvedOperatorOverloadOdrUsed(*member_overload, e.resolved_member_operator_owner());
					}
				}
				normalizeExpression(e.get_lhs(), ctx);
				normalizeExpression(e.get_rhs(), ctx);
				if (is_assignment &&
					!e.has_resolved_member_operator_overload() &&
					!e.has_resolved_free_function_operator_overload() &&
					inferExpressionValueCategory(e.get_lhs()) != ValueCategory::LValue) {
					throw makeStructuredCompileError(
						context_.diagnostics(),
						DiagnosticId::AssignmentRequiresModifiableLvalue,
						DiagnosticSeverity::Error,
						SourceLocation::fromToken(e.get_token()),
						"Assignment requires a modifiable lvalue",
						{});
				}
				if (needs_binary_type_inference) {
					lhs_type_id = inferExpressionType(e.get_lhs());
					rhs_type_id = inferExpressionType(e.get_rhs());
					// C++20: scoped enums do not participate in implicit
					// arithmetic conversions. This intentionally runs after
					// child normalization so nested expression result types are
					// settled before this binary operator selects conversions.
					diagnoseScopedEnumBinaryOperands(e, lhs_type_id, rhs_type_id);
				}
				if (e.has_resolved_operator_overload()) {
					(void)ensureBinaryOperatorCallTarget(e);
				}
				if (is_shift && needs_binary_type_inference) {
					tryAnnotateShiftOperandPromotions(e, lhs_type_id, rhs_type_id);
				} else if ((is_arithmetic || is_bitwise || is_comparison ||
							(is_compound_assign && !is_shift)) &&
						   needs_binary_type_inference) {
					tryAnnotateBinaryOperandConversions(e, lhs_type_id, rhs_type_id);
				}
			} else if constexpr (std::is_same_v<T, UnaryOperatorNode>) {
				// Resolve unary * on struct operands to operator*() before
				// normalizing children, matching the ArraySubscriptNode pattern.
				// This ensures inferExpressionType sees the resolved return type
				// when parent expressions query the type of *structExpr.
				if (e.op() == "*") {
					tryResolveUnaryDereferenceOperator(e);
				}
				// C++20 [expr.unary.op]/9: the operand of ! is contextually
				// converted to bool.
				if (e.op() == "!") {
					tryAnnotateContextualBool(e.get_operand());
				}
				// C++20 [expr.unary.op]: the operand of unary +, -, ~ undergoes
				// integral promotion (bool/char/short -> int).
				else if (e.op() == "+" || e.op() == "-" || e.op() == "~") {
					ensureUnaryArithmeticOperatorResolved(e);
					if (e.resolved_arithmetic_operator() == nullptr) {
						tryAnnotateUnaryOperandPromotion(e);
					}
				}
				normalizeExpression(e.get_operand(), ctx);
				if (e.op() == "&" && !e.is_builtin_addressof()) {
					if (e.get_operand().template is<ExpressionNode>()) {
						const ExpressionNode& operand_expression =
							e.get_operand().template as<ExpressionNode>();
						if (const auto* qualified =
								std::get_if<QualifiedIdentifierNode>(&operand_expression)) {
							const auto resolved_member =
								tryResolveQualifiedIdentifier(*qualified, QualifiedDataMemberPolicy::Allow);
							if (resolved_member.has_value() &&
								resolved_member->kind ==
									ResolvedQualifiedIdentifierInfo::Kind::NonStaticDataMember) {
								const auto member_result =
									FlashCpp::gLazyMemberResolver.resolve(
										resolved_member->member_owner_type_index,
										qualified->nameHandle());
								if (!member_result || member_result.owner_struct == nullptr) {
									throw InternalError(
										"Resolved pointer-to-member lacks its owning member declaration");
								}
								checkMemberAccess(
									*member_result.member,
									*member_result.owner_struct,
									qualified->identifier_token(),
									TypeIndex{},
									resolved_member->member_owner_type_index);
							} else if (resolved_member.has_value() &&
								   resolved_member->kind ==
									   ResolvedQualifiedIdentifierInfo::Kind::MemberFunction &&
							   resolved_member->member_function != nullptr) {
								checkMemberFunctionAddressAccess(
									*resolved_member,
									qualified->identifier_token());
							}
						}
					}
					tryResolveUnaryAddressOfOperator(e);
					if (!getResolvedUnaryAddressOfOperator(&e) &&
						inferExpressionValueCategory(e.get_operand()) != ValueCategory::LValue) {
						throw makeStructuredCompileError(
							context_.diagnostics(),
							DiagnosticId::AddressOfNonLvalue,
							DiagnosticSeverity::Error,
							SourceLocation::fromToken(e.get_token()),
							"Address-of operand must be an lvalue",
							{});
					}
				}
			} else if constexpr (std::is_same_v<T, TernaryOperatorNode>) {
				// C++20 [expr.cond]/1: the condition is contextually converted to bool.
				tryAnnotateContextualBool(e.condition());
				normalizeExpression(e.condition(), ctx);
				normalizeExpression(e.true_expr(), ctx);
				normalizeExpression(e.false_expr(), ctx);
				// C++20 [expr.cond]/7: usual arithmetic conversions on branches.
				// Normalize the branches first so sema-owned child slots/call targets
				// exist before we compute and annotate the common-type conversions.
				tryAnnotateTernaryBranchConversions(e);
				if (const CanonicalTypeId result_type_id = inferExpressionType(node)) {
					ternary_result_types_[&e] = result_type_id;
					journalPointerCacheWrite(&e);
					annotateExpressionTypeSlot(node, result_type_id, inferExpressionValueCategory(node));
				}
			} else if constexpr (std::is_same_v<T, ConstructorCallNode>) {
				if (!hasFlag(ctx.flags, SemanticContextFlags::UnevaluatedOperand)) {
					markOdrUsedObjectDestructor(e.type_node());
				}
				if (const InitializerListNode* initializer = e.aggregateInitializer()) {
					normalizeExpression(ASTNode(initializer), ctx);
					const TypeInfo* type_info = tryGetTypeInfo(e.type_node().type_index());
					const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr;
					if (struct_info != nullptr && struct_info->isAggregate()) {
						validateAggregateInitializerAppertainment(*struct_info, *initializer, e.called_from());
					}
					if (struct_info != nullptr) {
						const size_t base_count = std::min(struct_info->base_classes.size(), initializer->size());
						for (size_t base_index = 0; base_index < base_count; ++base_index) {
							if (initializer->is_designated(base_index)) {
								break;
							}
							const ASTNode& base_initializer = initializer->initializers()[base_index];
							if (!base_initializer.is<InitializerListNode>()) {
								continue;
							}
							const BaseClassSpecifier& base = struct_info->base_classes[base_index];
							const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
							const StructTypeInfo* base_struct_info = base_type_info ? base_type_info->getStructInfo() : nullptr;
							if (base_struct_info == nullptr || base_struct_info->isAggregate()) {
								continue;
							}
							TypeSpecifierNode base_type(base.type_index, base_struct_info->sizeInBits(), e.called_from(),
								CVQualifier::None, ReferenceQualifier::None);
							tryAnnotateInitListConstructorArgs(base_initializer.as<InitializerListNode>(), *base_struct_info, base_type, e.called_from());
						}
					}
				} else {
					for (const auto& arg : e.arguments()) {
						normalizeExpression(arg, ctx);
					}
				}
				tryAnnotateConstructorCallArgConversions(e);
			} else if constexpr (std::is_same_v<T, MemberAccessNode>) {
				normalizeExpression(e.object(), ctx);
				const auto object_info = resolveMemberAccessObjectInfo(e);
				TypeIndex object_type_index{};
				const StructTypeInfo* object_struct = nullptr;
				if (object_info.has_value()) {
					object_type_index = object_info->object_desc.type_index;
					object_struct = object_info->object_type_info->getStructInfo();
				}
				const StructTypeInfo* resolved_owner_struct = nullptr;
				const StructMember* resolved_member = nullptr;
				if (resolveOrGetMemberAccess(e, resolved_owner_struct, resolved_member) &&
					resolved_owner_struct != nullptr && resolved_member != nullptr) {
					checkMemberAccess(
						*resolved_member,
						*resolved_owner_struct,
						e.member_token(),
						object_type_index,
						TypeIndex{});
				} else if (object_struct != nullptr) {
					auto [static_member, static_member_owner] =
						object_struct->findStaticMemberRecursive(e.member_token().handle());
					if (static_member != nullptr && static_member_owner != nullptr) {
						checkMemberAccess(
							*static_member,
							*static_member_owner,
							e.member_token());
					}
				}
			} else if constexpr (std::is_same_v<T, PointerToMemberAccessNode>) {
				normalizeExpression(e.object(), ctx);
				normalizeExpression(e.member_pointer(), ctx);
				annotateDataMemberPointerAccess(e);
			} else if constexpr (std::is_same_v<T, CallExprNode>) {
				if (e.has_receiver()) {
					normalizeExpression(e.receiver(), ctx);
					const FunctionDeclarationNode* syntactic_callee =
						e.callee().function_declaration_or_null();
					// Member-call nodes also cover legacy indirect calls. Diagnose only
					// unresolved calls carrying the synthetic auto-return placeholder.
					bool has_auto_placeholder_return_type = false;
					if (e.callee().is_member() && syntactic_callee != nullptr) {
						const ASTNode callee_return_type =
							syntactic_callee->decl_node().type_node();
						if (callee_return_type.is<TypeSpecifierNode>()) {
							has_auto_placeholder_return_type = isPlaceholderAutoType(
								callee_return_type.as<TypeSpecifierNode>().type());
						}
					}
					if (has_auto_placeholder_return_type) {
						const CanonicalTypeId receiver_type_id =
							inferExpressionType(e.receiver());
						if (receiver_type_id) {
							const CanonicalTypeDesc& receiver_type =
								type_context_.get(receiver_type_id);
							const TypeCategory receiver_category = receiver_type.category();
							const bool receiver_has_known_non_class_type =
								is_primitive_type(receiver_category) ||
								receiver_category == TypeCategory::Enum ||
								receiver_category == TypeCategory::Nullptr ||
								receiver_category == TypeCategory::Void ||
								(!is_struct_type(receiver_category) &&
								 !receiver_type.pointer_levels.empty() &&
								 receiver_category != TypeCategory::FunctionPointer &&
								 receiver_category != TypeCategory::MemberFunctionPointer &&
								 receiver_category != TypeCategory::Function &&
								 !receiver_type.function_signature.has_value());
							if (receiver_has_known_non_class_type) {
								throw makeStructuredCompileError(
									context_.diagnostics(),
									DiagnosticId::NoViableMemberFunctionCall,
									DiagnosticSeverity::Error,
									SourceLocation::fromToken(e.called_from()),
									"Member function call requires a class-type object",
									{});
							}
						}
					}
					if (syntactic_callee != nullptr &&
						syntactic_callee->parent_struct_name().empty()) {
						queuePendingReceiverCallAnnotation(e);
					}
				}
				if ((e.callee().is_member() || e.callee().is_static_member()) &&
					e.callee().function_declaration_or_null() != nullptr) {
					checkMemberFunctionAccess(e);
				}
				for (const auto& template_arg : e.template_arguments()) {
					normalizeExpression(template_arg, ctx);
				}
				for (const auto& arg : e.arguments()) {
					normalizeExpression(arg, ctx);
				}
				tryResolveCallableOperator(e);
				tryAnnotateCallArgConversions(e);
				if (const CanonicalTypeId result_type_id = inferExpressionType(node)) {
					annotateExpressionTypeSlot(node, result_type_id, inferExpressionValueCategory(node));
				}
			} else if constexpr (std::is_same_v<T, ArraySubscriptNode>) {
				tryResolveSubscriptOperator(e);
				const ResolvedFunctionQueryResult op_subscript_query = getResolvedOpSubscriptQuery(&e);
				if (op_subscript_query.state == ResolvedFunctionQueryResult::State::NotYetAnalyzed) {
					throw InternalError("Array subscript query remained NotYetAnalyzed after tryResolveSubscriptOperator");
				}
				if (!op_subscript_query.hasValue()) {
					normalizeExpression(e.left_expr(), ctx);
					normalizeExpression(e.right_expr(), ctx);
					normalizeBuiltinSubscriptOperands(e, ctx.flags);
					if (const CanonicalTypeId element_type = inferExpressionType(node)) {
						annotateExpressionTypeSlot(node, element_type, inferExpressionValueCategory(node));
					}
				} else {
					const FunctionDeclarationNode* op = op_subscript_query.function;
					const auto& params = op->parameter_nodes();
					if (!params.empty() && params[0].is<DeclarationNode>()) {
						const ASTNode param_type_node = params[0].as<DeclarationNode>().type_node();
						if (param_type_node.has_value() && param_type_node.is<TypeSpecifierNode>()) {
							tryAnnotateSingleArgConversion(e.right_expr(), param_type_node.as<TypeSpecifierNode>(), " in subscript operator argument");
						}
					}
					normalizeExpression(e.left_expr(), ctx);
					normalizeExpression(e.right_expr(), ctx);
				}
			} else if constexpr (std::is_same_v<T, SizeofExprNode> || std::is_same_v<T, AlignofExprNode>) {
				if (!e.is_type()) {
					normalizeUnevaluatedOperand(e.type_or_expr(), ctx);
				}
			} else if constexpr (std::is_same_v<T, NewExpressionNode>) {
				if (e.size_expr().has_value()) {
					normalizeExpression(*e.size_expr(), ctx);
				}
				for (const auto& arg : e.constructor_args()) {
					normalizeExpression(arg, ctx);
				}
				for (const auto& arg : e.placement_args()) {
					normalizeExpression(arg, ctx);
				}
				tryAnnotateNewExpressionConstructorArgConversions(e);
				if (e.is_array() && !hasFlag(ctx.flags, SemanticContextFlags::UnevaluatedOperand) && e.type_node().template is<TypeSpecifierNode>()) {
					markOdrUsedObjectDestructor(e.type_node().template as<TypeSpecifierNode>());
				}
			} else if constexpr (std::is_same_v<T, DeleteExpressionNode>) {
				normalizeExpression(e.expr(), ctx);
				if (!hasFlag(ctx.flags, SemanticContextFlags::UnevaluatedOperand)) {
					if (const auto pointer = inferExpressionType(e.expr())) {
						const auto& descriptor = type_context_.get(pointer);
						if (descriptor.structural_type_id) {
							auto& types = requireFrontendContext().canonicalTypes();
							const auto pointer_node = nodeUnderQualifiersAndReferences(types, descriptor.structural_type_id);
							if (pointer_node.kind == CanonicalTypeKind::Pointer &&
								isCanonicalClassTypeKind(nodeUnderQualifiersAndReferences(types, pointer_node.child).kind)) {
								markOdrUsedClassDestructor(tryGetTypeInfo(descriptor.type_index));
							}
						}
					}
				}
			} else if constexpr (std::is_same_v<T, StaticCastNode>) {
				normalizeExpression(e.expr(), ctx);
				checkStaticCastQualificationConversion(e);
				checkMemberFunctionAddressAccessForTarget(
					e.expr(),
					canonicalizeType(e.target_type()));
				// static_cast may use a conversion operator, including an explicit
				// one; record the selection on the operand so it composes with any
				// enclosing conversion recorded on the cast expression itself.
				tryAnnotateExplicitConversionByTypeId(e.expr(), e.expr(), e.target_type());
			} else if constexpr (std::is_same_v<T, DynamicCastNode>) {
				normalizeExpression(e.expr(), ctx);
			} else if constexpr (std::is_same_v<T, ConstCastNode>) {
				normalizeExpression(e.expr(), ctx);
			} else if constexpr (std::is_same_v<T, ReinterpretCastNode>) {
				normalizeExpression(e.expr(), ctx);
			} else if constexpr (std::is_same_v<T, TypeidNode>) {
				if (!e.is_type()) {
					normalizeExpression(e.operand(), ctx);
				}
			} else if constexpr (std::is_same_v<T, LambdaExpressionNode>) {
				for (const auto& capture : e.captures()) {
					// Non-init captures are stored as identifier tokens only; the
					// initializer is the only child expression carried by the node.
					if (capture.has_initializer()) {
						normalizeExpression(*capture.initializer(), ctx);
					}
				}
				// Build a fresh SemanticContext for the lambda body so that the
				// enclosing function's return type does not leak into the lambda's
				// return-statement annotations.  If the lambda has an explicit
				// trailing return type, use it; otherwise leave the return type
				// unset so that tryAnnotateReturnConversion is a no-op (auto
				// deduction is handled by codegen).
				SemanticContext lambda_ctx;
				if (e.return_type().has_value() &&
					e.return_type()->template is<TypeSpecifierNode>()) {
					lambda_ctx.current_function_return_type_id =
						canonicalizeType(e.return_type()->template as<TypeSpecifierNode>());
				}
				// Push a scope for lambda parameters so they are visible inside
				// the body but do not leak into the enclosing scope.
				pushScope();
				function_parameter_scope_stack_.push_back(scope_stack_.size() - 1);
				registerOuterTemplateBindingsInScope(e);
				for (const auto& param : e.parameters()) {
					if (param.template is<DeclarationNode>()) {
						const auto& decl = param.template as<DeclarationNode>();
						const ASTNode ptype = decl.type_node();
						if (ptype.has_value() && ptype.template is<TypeSpecifierNode>()) {
							TypeSpecifierNode param_type = ptype.template as<TypeSpecifierNode>();
							applyDeclarationArrayBoundsToTypeSpec(decl, param_type, *this);
							const CanonicalTypeId tid = canonicalizeType(param_type);
							const StringHandle pname = decl.identifier_token().handle();
							if (pname.isValid())
								addLocalType(pname, tid);
						}
						for (const auto& dim : decl.array_dimensions()) {
							normalizeExpression(dim, lambda_ctx);
						}
						if (decl.has_default_value()) {
							normalizeExpression(decl.default_value(), lambda_ctx);
						}
					} else {
						throw InternalError("Lambda parameter must be a DeclarationNode");
					}
				}
				normalizeStatement(e.body(), lambda_ctx);
				function_parameter_scope_stack_.pop_back();
				popScope();
			} else if constexpr (std::is_same_v<T, FoldExpressionNode>) {
				// Phase 4: unreachable after pre-sema boundary check.
				throw InternalError(
					"FoldExpressionNode reached SemanticAnalysis::normalizeExpression after post-parse boundary enforcement");
			} else if constexpr (std::is_same_v<T, PackExpansionExprNode>) {
				// PackExpansionExprNode in a function body: this can occur legitimately
				// for template member functions (like emplace<_Args...>) whose own
				// variadic params haven't been resolved yet.  Leave the node as-is;
				// it will be properly handled when the function is instantiated with
				// concrete template arguments.
				(void)e;
			} else if constexpr (std::is_same_v<T, IdentifierNode>) {
				if (auto member_result = tryResolveIdentifierMember(e); member_result.has_value()) {
					resolved_identifier_member_table_[&e] = *member_result;
					journalPointerCacheWrite(&e);
					if (member_result->owner_struct == nullptr ||
						!getCurrentAccessingTypeIndex().is_valid()) {
						throw InternalError(
							"Resolved implicit member access lacks its semantic owner or context");
					}
					checkMemberAccess(
						*member_result->member,
						*member_result->owner_struct,
						e.identifier_token(),
						getCurrentAccessingTypeIndex(),
						TypeIndex{});
				} else {
					resolved_identifier_member_table_.erase(&e);
					journalPointerCacheWrite(&e);
				}
				if (e.binding() == IdentifierBinding::StaticMember) {
					const StructTypeInfo* accessing_struct =
						tryGetStructTypeInfo(getCurrentAccessingTypeIndex());
					if (accessing_struct != nullptr) {
						auto [static_member, static_member_owner] =
							accessing_struct->findStaticMemberRecursive(e.getOrInternNameHandle());
						if (static_member != nullptr && static_member_owner != nullptr) {
							checkMemberAccess(
								*static_member,
								*static_member_owner,
							e.identifier_token());
						}
					}
				}
				// Publish named storage at resolution time so a later type
				// annotation refresh cannot drop the fact. The arena record is the
				// authority; the slot only carries its ExprId.
				publishExpressionAddressability(node, inferExpressionAddressability(node));
			} else if constexpr (std::is_same_v<T, QualifiedIdentifierNode>) {
				if (auto resolved = tryResolveQualifiedIdentifier(e, QualifiedDataMemberPolicy::Reject); resolved.has_value()) {
					resolved_qualified_identifier_table_[&e] = *resolved;
					journalPointerCacheWrite(&e);
					publishQualifiedIdentifierAddressability(node, inferExpressionAddressability(node));
					if (resolved->kind == ResolvedQualifiedIdentifierInfo::Kind::StaticMember) {
						const StructTypeInfo* owner_struct =
							tryGetStructTypeInfo(resolved->member_owner_type_index);
						if (owner_struct == nullptr) {
							throw InternalError(
								"Resolved static member lacks its semantic owner class");
						}
						auto [static_member, static_member_owner] =
							owner_struct->findStaticMemberRecursive(e.nameHandle());
						if (static_member == nullptr || static_member_owner == nullptr) {
							throw InternalError(
								"Resolved static member metadata has no declaration");
						}
						checkMemberAccess(
							*static_member,
							*static_member_owner,
							e.identifier_token());
						SemanticSlot slot = getSlot(node).value_or(SemanticSlot{});
						slot.type_id = resolved->semantic_type_id;
						slot.value_category = ValueCategory::LValue;
						setSlot(node, slot);
					}
				} else {
					resolved_qualified_identifier_table_.erase(&e);
					journalPointerCacheWrite(&e);
				}
			} else if constexpr (std::is_same_v<T, NoexceptExprNode>) {
				normalizeUnevaluatedOperand(e.expr(), ctx);
			} else if constexpr (std::is_same_v<T, InitializerListConstructionNode>) {
				for (const auto& element : e.elements()) {
					normalizeExpression(element, ctx);
				}
			} else if constexpr (std::is_same_v<T, ThrowExpressionNode>) {
				if (e.expression().has_value()) {
					normalizeExpression(*e.expression(), ctx);
				}
			}
			// Leaf nodes (IdentifierNode, QualifiedIdentifierNode, StringLiteralNode,
			// NumericLiteralNode, BoolLiteralNode, SizeofPackNode, OffsetofExprNode,
			// TypeTraitExprNode, TemplateParameterReferenceNode, PseudoDestructorCallNode)
			// do not recurse into child expressions here.
		}, expr);

		const void* key = static_cast<const void*>(&expr);
		normalized_ast_nodes_.insert(key);
		auto existing_slot = getSlot(node);
		if (!existing_slot.has_value() || !existing_slot->has_type()) {
			if (const CanonicalTypeId inferred_type_id = inferExpressionType(node)) {
				SemanticSlot slot = existing_slot.value_or(SemanticSlot{});
				slot.type_id = inferred_type_id;
				slot.value_category = inferExpressionValueCategory(node);
				setSlot(node, slot);
			}
		}
		buildOverloadResolutionArgType(node, nullptr);
		SemanticExprInfo result;
		if (const auto slot = getSlot(node); slot.has_value() && slot->has_type()) {
			result.type_id = slot->type_id;
			result.value_category = slot->value_category;
			result.source_value_category = inferExpressionValueCategory(node);
			result.cast_info_index = slot->cast_info_index;
			result.addressability = inferExpressionAddressability(node);
			if (result.addressability.kind != SemanticAddressability::Kind::None) {
				result.flags = result.flags | SemanticExprFlags::IsAddressabilityPublished;
			}
			result.flags = result.flags | SemanticExprFlags::IsResultPublished;
			auto& results = requireFrontendContext().semanticExpressionResults();
			SemanticExprInfo* existing = beginExpressionRecordMutation(slot->expression_result_id);
			if (existing != nullptr) {
				// A fact published at resolution time stays authoritative when a
				// later re-normalization cannot re-infer it from syntax.
				if (result.addressability.kind == SemanticAddressability::Kind::None &&
					hasFlag(existing->flags, SemanticExprFlags::IsAddressabilityPublished)) {
					result.addressability = existing->addressability;
					result.flags = result.flags | SemanticExprFlags::IsAddressabilityPublished;
				}
				// Standalone re-normalization refreshes the same record, so facts
				// published on it remain authoritative. Only carry a fact when its
				// authority flag is set so stale payloads cannot be resurrected.
				if (hasFlag(existing->flags, SemanticExprFlags::IsThrowOperandPublished)) {
					result.throw_operand_type_id = existing->throw_operand_type_id;
					result.throw_operand_cv = existing->throw_operand_cv;
					result.flags = result.flags | SemanticExprFlags::IsThrowOperandPublished;
				}
				if (hasFlag(existing->flags, SemanticExprFlags::IsInitializerConstructorPublished)) {
					result.initializer_constructor_cast_info_index = existing->initializer_constructor_cast_info_index;
					result.flags = result.flags | SemanticExprFlags::IsInitializerConstructorPublished;
				}
				if (hasFlag(existing->flags, SemanticExprFlags::IsComparisonRewritePublished)) {
					result.flags = result.flags | SemanticExprFlags::IsComparisonRewritePublished;
				}
				const SemanticConstructorSelectionFact* prior_selection =
					requireFrontendContext().constructorSelectionFacts().find(slot->expression_result_id);
				// Re-normalization (template substitution, generic replay) can
				// change the result; refresh the published record in place and
				// re-publish the fact that was already authoritative for it.
				*existing = result;
				if (prior_selection != nullptr) {
					publishInitializerConstructor(node, detailsFromFact(*prior_selection), prior_selection->source_type_id, prior_selection->target_type_id,
						prior_selection->source_value_category, prior_selection->owner_type_id, prior_selection->use_location);
				}
			} else {
				SemanticSlot published = *slot;
				published.expression_result_id = results.publish(result);
				setSlot(node, published);
			}
		} else if (slot.has_value() && slot->expression_result_id) {
			if (SemanticExprInfo* published = beginExpressionRecordMutation(slot->expression_result_id); published != nullptr) {
				published->flags = clearFlag(published->flags, SemanticExprFlags::IsResultPublished);
			}
		}
		if (const auto* qualified_identifier = std::get_if<QualifiedIdentifierNode>(&expr)) {
			publishQualifiedStaticMemberQueryShape(node, *qualified_identifier);
		}
		if (const auto* binary_expression = std::get_if<BinaryOperatorNode>(&expr)) {
			publishBinaryOperationFacts(expr, *binary_expression);
			publishResolvedBinaryOperatorResult(expr, *binary_expression);
			publishComparisonRewriteResult(expr, *binary_expression);
		}
		if (const auto* new_expression = std::get_if<NewExpressionNode>(&expr)) {
			publishNewExpressionFacts(expr, *new_expression);
			publishNewExpressionInitializerFacts(expr, *new_expression, ctx);
		}
		if (const auto* lambda_expression = std::get_if<LambdaExpressionNode>(&expr)) {
			publishLambdaClosureConversion(node, *lambda_expression);
		}
		return result;
	}

	return {};
}

// --- Helpers ---

namespace {
CanonicalTypeNode nodeUnderQualifiersAndReferences(CanonicalTypeTable& table, TypeId type_id) {
	CanonicalTypeNode node = table.node(type_id);
	while (node.child && (node.kind == CanonicalTypeKind::Qualified || node.kind == CanonicalTypeKind::LValueReference ||
		node.kind == CanonicalTypeKind::RValueReference)) {
		node = table.node(node.child);
	}
	return node;
}

// Bind the published class identity onto one structured signature component so
// the canonical adapter imports it without the semantic type table. Returns
// whether the component gained an identity.
bool bindPublishedClassComponent(CanonicalTypeTable& table, FunctionType& type, CanonicalTypeImportContext context) {
	if (type.canonical_type_id || !type.type_index.is_valid()) {
		return false;
	}
	const TypeInfo* type_info = tryGetTypeInfo(type.type_index);
	if (type_info == nullptr) {
		return false;
	}
	const CanonicalTypeImport imported_base = importCanonicalClassTypeInfo(table, *type_info);
	if (imported_base.status != CanonicalTypeImportStatus::Supported) {
		return false;
	}
	const TypeSpecifierNode shape = typeSpecifierFromFunctionType(type);
	const CanonicalTypeImport imported_shape = importCanonicalShapedBase(table, shape, context, imported_base.type);
	if (imported_shape.status != CanonicalTypeImportStatus::Supported) {
		return false;
	}
	type.canonical_type_id = imported_shape.type;
	return true;
}

// Single place that stamps a signature's structured components with their class
// identity. Signature writers that do not publish it upstream get it here.
void bindPublishedClassComponents(CanonicalTypeTable& table, FunctionSignature& signature) {
	if (!signature.hasStructuredTypes()) {
		return;
	}
	FunctionType return_type = signature.return_type();
	bool changed = bindPublishedClassComponent(table, return_type, CanonicalTypeImportContext::Exact);
	const std::span<const FunctionType> existing_parameters = signature.parameter_types();
	OverloadVector<FunctionType, 4> parameter_types;
	parameter_types.reserve(existing_parameters.size());
	for (const FunctionType& parameter : existing_parameters) {
		FunctionType bound = parameter;
		changed |= bindPublishedClassComponent(table, bound, CanonicalTypeImportContext::FunctionParameter);
		parameter_types.push_back(std::move(bound));
	}
	if (changed) {
		signature.setReturnType(std::move(return_type));
		signature.setParameterTypes(std::move(parameter_types));
	}
}
}

CanonicalTypeId SemanticAnalysis::canonicalizeType(const TypeSpecifierNode& type) {
	CanonicalTypeDesc desc;
	desc.type_index = type.type_index();
	desc.base_cv = type.cv_qualifier();
	desc.ref_qualifier = type.reference_qualifier();
	ResolvedAliasTypeInfo resolved_alias;
	bool resolved_alias_available = false;

	// Copy pointer levels
	for (const auto& pl : type.pointer_levels()) {
		desc.pointer_levels.push_back(pl);
	}

	// Copy array dimensions
	if (type.is_array()) {
		for (auto dim : type.array_dimensions()) {
			desc.array_dimensions.push_back(dim);
		}
	} else if (type.has_pointee_array_declarator()) {
		// C++20 [dcl.ptr]/1: pointer-to-array declarators carry their bounds
		// on the pointee; the declared entity is a scalar pointer.
		desc.pointee_array_declarator = true;
		for (auto dim : type.array_dimensions()) {
			desc.array_dimensions.push_back(dim);
		}
	}
	desc.has_unsized_outer_array_dimension = type.has_unsized_outer_array_dimension();

	// Function signature. Alias-backed function pointer/reference types can
	// materialize as the underlying return category plus pointer/reference
	// modifiers, so the signature itself is the authoritative callable marker.
	if (type.has_function_signature()) {
		desc.function_signature = type.function_signature();
		bindPublishedClassComponents(requireFrontendContext().canonicalTypes(), *desc.function_signature);
		desc.flags = desc.flags | CanonicalTypeFlags::IsFunctionType;
	}
	if (type.type_index().is_valid()) {
		const ResolvedAliasTypeInfo alias_info = resolveAliasTypeInfo(type.type_index());
		resolved_alias = alias_info;
		resolved_alias_available = true;
		if (alias_info.terminal_type_info && alias_info.terminal_type_info->isTypeAlias()) {
			// Keep walking through aliases until we reach the concrete terminal type.
			desc.type_index = alias_info.terminal_type_info->type_index_;
		} else if (alias_info.terminal_type_info) {
			desc.type_index = alias_info.terminal_type_info->type_index_;
		}
		if (!type.has_ordered_declarator()) {
			desc.base_cv |= alias_info.cv_qualifier;
		}
		if (!type.has_ordered_declarator()) {
			for (size_t i = 0; i < alias_info.pointer_depth; ++i) {
				desc.pointer_levels.push_back(PointerLevel{CVQualifier::None});
			}
		}
			// C++20 [dcl.ptr]/1: pointee-bound dimensions must stay outside every
			// pointer level. An alias that itself carries indirection would place
			// pointer levels between the entity and the array bound, which the
			// flat canonical representation cannot express; diagnose instead of
			// silently misrepresenting the declared type.
		if (desc.pointee_array_declarator && alias_info.pointer_depth > 0) {
			throw CompileError(
				std::string("unsupported declarator: alias with indirection combined "
							"with a parenthesized pointer-to-array declarator"));
		}
		if (!type.has_ordered_declarator() &&
			desc.ref_qualifier == ReferenceQualifier::None &&
			alias_info.reference_qualifier != ReferenceQualifier::None) {
			desc.ref_qualifier = alias_info.reference_qualifier;
		}
		if (!type.has_ordered_declarator() &&
			desc.array_dimensions.empty() && !alias_info.array_dimensions.empty()) {
			desc.array_dimensions = alias_info.array_dimensions;
		}
		if (!type.has_ordered_declarator() &&
			!desc.function_signature.has_value() && alias_info.function_signature.has_value()) {
			desc.function_signature = alias_info.function_signature;
			desc.flags = desc.flags | CanonicalTypeFlags::IsFunctionType;
		}
	}
	if (type.has_ordered_declarator()) {
		// A free-function alias keeps its signature as the denoted type. The
		// ordered spine wraps that signature; it does not need a second
		// Function component unless the alias itself is already ordered.
		TypeSpecifierNode resolved_syntax = type;
		resolved_syntax.set_type_index(desc.type_index);
		CVQualifier pending_cv = type.cv_qualifier();
		std::vector<DeclaratorComponent> alias_components;
		TypeIndex alias_index = type.type_index();
		size_t alias_depth_limit = getTypeInfoCount();
		while (alias_index.is_valid() && alias_depth_limit-- > 0) {
			const TypeInfo* alias_type = tryGetTypeInfo(alias_index);
			if (!alias_type || !alias_type->isTypeAlias()) {
				break;
			}
			const TypeSpecifierNode* alias_spec = alias_type->aliasTypeSpecifier();
			if (alias_spec == nullptr) {
				throw InternalError("ordered declarator over unsupported alias shape");
			}
			appendOrderedAliasDeclaratorShape(alias_components, *alias_spec, pending_cv);
			alias_index = alias_spec->type_index().is_valid() ? alias_spec->type_index() : alias_type->type_index_;
		}
		const size_t alias_pointer_components = static_cast<size_t>(std::ranges::count_if(alias_components, [](const DeclaratorComponent& component) {
			return component.kind == DeclaratorComponentKind::Pointer || component.kind == DeclaratorComponentKind::MemberObjectPointer ||
				component.kind == DeclaratorComponentKind::MemberFunctionPointer;
		}));
		if (resolved_alias_available && !resolved_alias.has_ordered_declarator && alias_pointer_components != resolved_alias.pointer_depth) {
			throw InternalError("ordered declarator alias pointer levels are inconsistent");
		}
		resolved_syntax.set_cv_qualifier(pending_cv);
		std::vector<DeclaratorComponent> composed_components(type.declarator_components().begin(), type.declarator_components().end());
		composed_components.insert(composed_components.end(), alias_components.begin(), alias_components.end());
		resolved_syntax.set_ordered_declarator(std::move(composed_components));
		if (resolved_alias_available) {
			applyResolvedAliasMemberOwner(resolved_syntax, resolved_alias);
		}
		const bool alias_brings_callable = std::ranges::any_of(alias_components, [](const DeclaratorComponent& component) {
			return component.kind == DeclaratorComponentKind::Function || component.kind == DeclaratorComponentKind::MemberFunctionPointer;
		});
		if (alias_brings_callable && resolved_syntax.has_function_signature()) {
			throw InternalError("ordered declarator over a callable alias wrapper is not migrated");
		}
		if (alias_brings_callable && resolved_alias_available && resolved_alias.function_signature.has_value()) {
			resolved_syntax.set_function_signature(*resolved_alias.function_signature);
		}
		// Parser-time owner publication can precede the class declaration's
		// EntityId assignment. Refresh the bridge before importing the ordered
		// spine, then copy the published identity into its member components.
		tryBindPublishedTypeEntity(resolved_syntax);
		tryBindPublishedMemberClassEntity(resolved_syntax);
		if (resolved_syntax.has_member_class_entity() ||
			resolved_syntax.has_member_class_type_id()) {
			std::vector<DeclaratorComponent> bound_components(
				resolved_syntax.declarator_components().begin(),
				resolved_syntax.declarator_components().end());
			for (DeclaratorComponent& component : bound_components) {
				if ((component.kind == DeclaratorComponentKind::MemberObjectPointer ||
					 component.kind == DeclaratorComponentKind::MemberFunctionPointer) &&
					!component.hasMemberOwner()) {
					const bool is_function_pointer =
						component.kind == DeclaratorComponentKind::MemberFunctionPointer;
					component = resolved_syntax.has_member_class_type_id()
						? DeclaratorComponent::memberPointer(
							resolved_syntax.member_class_type_id(),
							is_function_pointer,
							component.cv_qualifier)
						: DeclaratorComponent::memberPointer(
							resolved_syntax.member_class_entity(),
							is_function_pointer,
							component.cv_qualifier);
				}
			}
			resolved_syntax.set_ordered_declarator(std::move(bound_components));
		}
		CanonicalTypeTable& canonical_types =
			requireFrontendContext().canonicalTypes();
		// A materialized descriptor cannot stamp a class-template specialization
		// base, so recover the class from the type index when the direct import
		// cannot identify it.
		const CanonicalTypeImport imported_component = importCanonicalNominalComponent(canonical_types, resolved_syntax, CanonicalTypeImportContext::Exact);
		if (imported_component.status != CanonicalTypeImportStatus::Supported) {
			throw InternalError(
				"semantic canonicalization rejected ordered declarator");
		}
		const std::optional<TypeId> imported = imported_component.type;
		const bool has_member_pointer = std::ranges::any_of(resolved_syntax.declarator_components(), [](const DeclaratorComponent& component) {
			return component.kind == DeclaratorComponentKind::MemberObjectPointer || component.kind == DeclaratorComponentKind::MemberFunctionPointer;
		});
		if (!alias_components.empty() && resolved_syntax.ordered_declarator_has_legacy_projection() && !has_member_pointer) {
			// Projectable shapes are reimported from these flat fields. The alias
			// wrappers are only in the composed spine, so the descriptor must
			// carry that projection or the publisher rebuilds the outer declarator.
			desc.pointer_levels.clear();
			for (const PointerLevel& pointer : resolved_syntax.pointer_levels()) {
				desc.pointer_levels.push_back(pointer);
			}
			desc.array_dimensions.clear();
			if (resolved_syntax.is_array() || resolved_syntax.has_pointee_array_declarator()) {
				for (const size_t extent : resolved_syntax.array_dimensions()) {
					desc.array_dimensions.push_back(extent);
				}
			}
			desc.pointee_array_declarator = resolved_syntax.has_pointee_array_declarator();
			desc.has_unsized_outer_array_dimension = resolved_syntax.has_unsized_outer_array_dimension();
			desc.ref_qualifier = resolved_syntax.reference_qualifier();
			desc.base_cv = resolved_syntax.cv_qualifier();
		} else if (!resolved_syntax.ordered_declarator_has_legacy_projection() || has_member_pointer) {
			desc.structural_type_id = *imported;
		}
		// [dcl.ptr]/1: a pointer whose immediate pointee is an array designates
		// that array object. Publish the same flat flag the projectable
		// pointer-to-array form already carries, so dereference lowering does
		// not walk the syntax spine.
		CanonicalTypeNode outer = canonical_types.node(*imported);
		if (outer.kind == CanonicalTypeKind::Qualified && outer.child) {
			outer = canonical_types.node(outer.child);
		}
		if (outer.kind == CanonicalTypeKind::Pointer && outer.child) {
			CanonicalTypeNode pointee = canonical_types.node(outer.child);
			if (pointee.kind == CanonicalTypeKind::Qualified && pointee.child) {
				pointee = canonical_types.node(pointee.child);
			}
			if (pointee.kind == CanonicalTypeKind::Array) {
				desc.pointee_array_declarator = true;
			}
		}
	}
	// A bare data-member-pointer declarator keeps the flat parser projection
	// (pointee category + one pointer level + a member class). Publish the
	// structural MemberObjectPointer node as the authoritative shape so the
	// owner travels with the canonical type instead of a parallel scalar. The
	// address-of and cast paths already spell the member-object-pointer category
	// with an explicit pointee, so accept that form too.
	const bool is_member_object_pointer_syntax =
		(type.category() == TypeCategory::MemberObjectPointer && type.has_member_object_pointee()) ||
		(type.has_member_class() && type.category() != TypeCategory::MemberFunctionPointer);
	if (!type.has_ordered_declarator() && is_member_object_pointer_syntax) {
		TypeSpecifierNode syntax = type;
		tryBindPublishedMemberClassEntity(syntax);
		CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
		if (!syntax.has_member_class_entity() && !syntax.has_member_class_type_id() && syntax.has_member_class()) {
			// A substituted parameter may retain its dependent owner spelling.
			// Resolve its type in the existing template parameter scope before
			// the flat pointer/array publisher can erase the member wrapper.
			if (const CanonicalTypeId owner_id = lookupLocalType(syntax.member_class_name())) {
				const CanonicalTypeImport owner = tryImportCanonicalTypeDesc(type_context_.get(owner_id));
				if (owner.status == CanonicalTypeImportStatus::Supported) {
					const TypeId owner_type = canonical_types.withoutTopLevelQualifiers(owner.type);
					if (isCanonicalClassTypeKind(canonical_types.node(owner_type).kind)) {
						syntax.set_member_class_type_id(owner_type);
					}
				}
			}
		}
		if (syntax.has_member_class_entity() || syntax.has_member_class_type_id()) {
			const CanonicalTypeImport imported = importCanonicalType(canonical_types, syntax);
			if (imported.status == CanonicalTypeImportStatus::Supported) {
				desc.structural_type_id = imported.type;
			}
		}
	}
	if (!type.has_ordered_declarator() && (type.is_member_function_pointer() || (type.has_member_class() && type.has_function_signature()))) {
		TypeSpecifierNode syntax = type;
		tryBindPublishedMemberClassEntity(syntax);
		if (syntax.has_member_class_entity() || syntax.has_member_class_type_id()) {
			CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
			const CanonicalTypeImport imported = importCanonicalType(canonical_types, syntax);
			// Store the imported type even when it is a reference to the member pointer. Only this block looks through
			// that reference; the data-member block stores its imported type unchanged, reference included.
			if (imported.status == CanonicalTypeImportStatus::Supported && nodeUnderQualifiersAndReferences(canonical_types, imported.type).kind ==
				CanonicalTypeKind::MemberFunctionPointer) {
				desc.structural_type_id = imported.type;
			}
		}
	}

	// C++20 [temp.local]: an injected-class-name in a class member denotes the
	// current specialization. Resolve it through declaration and specialization
	// identity; an explicitly named different specialization must keep its type.
	if (desc.type_index.is_valid()) {
		if (const MemberContext* member_context = getCurrentMemberContext();
			member_context && member_context->type_index.is_valid()) {
			desc.type_index = resolveSelfRefParamIndex(
				desc.type_index,
				member_context->type_index,
				type.injected_class_declaration());
		}
	}
	// Parser-built native types can carry a category-only TypeIndex until they
	// cross this semantic boundary. Canonical interning needs the same native
	// identity used by imported canonical declarators and static-member TypeIds.
	if (!desc.type_index.is_valid()) {
		desc.type_index = nativeTypeIndex(desc.type_index.category());
	}
	// Publish pointer/array structural identity on this local descriptor before
	// intern stores it. intern also publishes descriptors built outside this
	// function, after copying them off any get() reference.
	publishPointerArrayStructuralId(desc);
	auto id = type_context_.intern(desc);
	stats_.canonical_types_interned++;
	return id;
}

CanonicalTypeId SemanticAnalysis::canonicalizeTypeForImplicitConversion(const TypeSpecifierNode& type) {
	return canonicalizeType(type);
}

TypeId SemanticAnalysis::canonicalStructuralTypeId(const TypeSpecifierNode& type) {
	const CanonicalTypeId id = canonicalizeType(type);
	return type_context_.get(id).structural_type_id;
}

bool SemanticAnalysis::typeDenotesArrayObject(const TypeSpecifierNode& type) {
	const TypeId structural_type_id = canonicalStructuralTypeId(type);
	if (!structural_type_id) {
		return false;
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const TypeId referent = canonicalTypeWithoutReference(table, structural_type_id);
	const CanonicalTypeNode referent_node = table.node(stripCanonicalTopCv(table, referent).first);
	return referent_node.kind == CanonicalTypeKind::Array;
}

bool SemanticAnalysis::declarationDenotesArrayObject(const DeclarationNode& decl) {
	TypeSpecifierNode type = decl.type_specifier_node();
	if (decl.is_array_object()) {
		// The parser can keep array extents on the declaration instead of the
		// type specifier. Materialize them before asking canonical identity.
		applyDeclarationArrayBoundsToTypeSpec(decl, type, *this);
	}
	return typeDenotesArrayObject(type);
}

std::optional<TypeSpecifierNode> SemanticAnalysis::builtinDereferenceResultType(const TypeSpecifierNode& operand_type) {
	return builtinDereferenceResultType(canonicalizeType(operand_type));
}

std::optional<TypeSpecifierNode> SemanticAnalysis::builtinDereferenceResultType(CanonicalTypeId operand_id) {
	if (!operand_id) {
		return std::nullopt;
	}
	// Copy the descriptor off get(): indirection may intern a new descriptor and
	// invalidate a live reference into the TypeContext arena.
	const std::optional<CanonicalTypeDesc> result = canonicalBuiltinIndirection(type_context_.get(operand_id));
	if (!result.has_value()) {
		return std::nullopt;
	}
	return materializeTypeSpecifier(type_context_.get(type_context_.intern(*result)));
}

PointerToArrayShape SemanticAnalysis::pointerToArrayShape(const CanonicalTypeDesc& desc) const {
	// Every projectable pointer-to-array shape now publishes structural
	// identity, so a pointer-to-array descriptor that reached codegen without
	// one is a publication defect, not a reason to read the flat projection.
	if (!desc.structural_type_id) {
		if (desc.pointee_array_declarator) {
			throw InternalError("pointer-to-array descriptor has no published structural identity");
		}
		return {};
	}
	// Route the structural walk through the canonical declarator exporter so
	// there is one reader of pointer/array node kinds.
	const CanonicalDeclaratorExport exported = exportCanonicalDeclarator(
		requireFrontendContext().canonicalTypes(), desc.structural_type_id);
	PointerToArrayShape shape;
	if (exported.status != CanonicalTypeImportStatus::Supported) {
		return shape;
	}
	const std::span<const DeclaratorComponent> components = exported.components;
	size_t index = 0;
	while (index < components.size() &&
		(components[index].kind == DeclaratorComponentKind::LValueReference ||
		 components[index].kind == DeclaratorComponentKind::RValueReference)) {
		++index;
	}
	// A pointer whose immediate pointee is an array (T(*)[N], T(*)[][N]).
	if (index + 1 >= components.size() ||
		components[index].kind != DeclaratorComponentKind::Pointer ||
		(components[index + 1].kind != DeclaratorComponentKind::Array &&
		 components[index + 1].kind != DeclaratorComponentKind::UnknownBoundArray)) {
		return shape;
	}
	shape.is_pointer_to_array = true;
	for (size_t array_index = index + 1; array_index < components.size(); ++array_index) {
		const DeclaratorComponent& component = components[array_index];
		if (component.kind == DeclaratorComponentKind::Array) {
			shape.known_dimensions.push_back(static_cast<size_t>(component.payload));
		} else if (component.kind == DeclaratorComponentKind::UnknownBoundArray) {
			shape.has_unsized_outer_array_dimension = true;
		} else {
			break;
		}
	}
	return shape;
}

PointerToArrayShape SemanticAnalysis::memberPointerToArrayShape(const StructMember& member) {
	const CanonicalTypeId id = type_context_.intern(canonicalTypeDescFromStructMember(member, CVQualifier::None));
	return pointerToArrayShape(type_context_.get(id));
}

bool SemanticAnalysis::isMemberObjectPointerType(CanonicalTypeId type_id) const {
	if (!type_id)
		return false;
	const CanonicalTypeDesc& desc = type_context_.get(type_id);
	if (desc.category() == TypeCategory::MemberObjectPointer)
		return true;
	if (!desc.structural_type_id)
		return false;
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeNode node = table.node(desc.structural_type_id);
	while (node.kind == CanonicalTypeKind::Qualified && node.child)
		node = table.node(node.child);
	return node.kind == CanonicalTypeKind::MemberObjectPointer;
}

bool SemanticAnalysis::isMemberFunctionPointerType(CanonicalTypeId type_id) const {
	if (!type_id) {
		return false;
	}
	const CanonicalTypeDesc& desc = type_context_.get(type_id);
	if (desc.category() == TypeCategory::MemberFunctionPointer) {
		return true;
	}
	if (!desc.structural_type_id) {
		return false;
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeNode node = table.node(desc.structural_type_id);
	while (node.kind == CanonicalTypeKind::Qualified && node.child) {
		node = table.node(node.child);
	}
	return node.kind == CanonicalTypeKind::MemberFunctionPointer;
}

namespace {
std::optional<SemanticSlot> projectResultSlot(ExprId id, const SemanticExprInfo* result) {
	if (result == nullptr) {
		return std::nullopt;
	}
	SemanticSlot slot;
	slot.type_id = result->type_id;
	slot.cast_info_index = result->cast_info_index;
	slot.value_category = result->value_category;
	slot.expression_result_id = id;
	return slot;
}
} // namespace

std::optional<SemanticSlot> SemanticAnalysis::getSlotByExprId(ExprId id) const {
	return projectResultSlot(id, requireFrontendContext().semanticExpressionResults().find(id));
}

std::optional<SemanticSlot> SemanticAnalysis::getSlotBySyntaxHandle(const void* handle) const {
	if (handle == nullptr) {
		return std::nullopt;
	}
	const auto it = expression_handle_bridge_.find(handle);
	if (it == expression_handle_bridge_.end()) {
		return std::nullopt;
	}
	return getSlotByExprId(it->second);
}

std::optional<SemanticSlot> SemanticAnalysis::getSlot(const ASTNode& node) const {
	if (!node.is<ExpressionNode>()) {
		return std::nullopt;
	}
	return getSlotBySyntaxHandle(static_cast<const void*>(&node.as<ExpressionNode>()));
}

void SemanticAnalysis::rollbackCodegenReadyTypesTo(size_t count) {
	while (codegen_ready_types_.size() > count) {
		const StructTypeInfo* removed = codegen_ready_types_.back();
		codegen_ready_types_.pop_back();
		codegen_ready_type_keys_.erase(removed);
	}
}

namespace {
uint64_t odrUsedSpecialMemberKey(TypeId owner_type_id, SpecialMemberKind kind) {
	constexpr uint32_t kSpecialMemberKindKeyShift = 4;
	return (static_cast<uint64_t>(owner_type_id.value) << kSpecialMemberKindKeyShift) | static_cast<uint64_t>(kind);
}

template <typename Table>
void eraseDiscardedPointerKeys(Table& table) {
	for (auto it = table.begin(); it != table.end();) {
		const void* key = nullptr;
		if constexpr (std::is_same_v<typename Table::key_type, typename Table::value_type>) {
			key = static_cast<const void*>(*it);
		} else {
			key = static_cast<const void*>(it->first);
		}
		if (key == nullptr || !gChunkedAnyStorage.containsAddress(key)) {
			it = table.erase(it);
		} else {
			++it;
		}
	}
}
} // namespace

size_t SemanticAnalysis::pointerCacheJournalMark() const {
	return pointer_cache_write_journal_.size();
}

void SemanticAnalysis::clearPointerCacheJournal() {
	pointer_cache_write_journal_.clear();
}

// Query caches are keyed by AST addresses that rollback may truncate or reuse.
// Journal every transaction-time write so rollback invalidates the key across
// all pointer-keyed query maps and sets, including keys whose AST node survives
// the transaction. Normalization markers remain owned by the discarded-key sweep.
void SemanticAnalysis::journalPointerCacheWrite(const void* key) {
	if (key == nullptr) {
		return;
	}
	FrontendContext* context = FrontendContext::active();
	if (context == nullptr || !context->hasOpenPublicationTransaction()) {
		return;
	}
	pointer_cache_write_journal_.push_back(key);
}

void SemanticAnalysis::rollbackPointerCacheJournal(size_t mark) {
	while (pointer_cache_write_journal_.size() > mark) {
		const void* key = pointer_cache_write_journal_.back();
		pointer_cache_write_journal_.pop_back();
		if (key == nullptr) {
			continue;
		}
		op_call_table_.erase(key);
		analyzed_op_call_queries_.erase(key);
		resolved_direct_call_table_.erase(key);
		analyzed_direct_call_queries_.erase(key);
		resolved_member_access_table_.erase(key);
		analyzed_member_access_queries_.erase(key);
		overload_resolution_arg_types_.erase(key);
		analyzed_overload_resolution_arg_queries_.erase(key);
		call_ref_bindings_.erase(key);
		op_unary_deref_table_.erase(static_cast<const UnaryOperatorNode*>(key));
		op_unary_address_table_.erase(static_cast<const UnaryOperatorNode*>(key));
		analyzed_op_unary_address_queries_.erase(static_cast<const UnaryOperatorNode*>(key));
		pending_member_function_addresses_.erase(static_cast<const UnaryOperatorNode*>(key));
		member_function_pointer_address_plans_.erase(static_cast<const UnaryOperatorNode*>(key));
		data_member_pointer_access_plans_.erase(static_cast<const PointerToMemberAccessNode*>(key));
		resolved_identifier_member_table_.erase(static_cast<const IdentifierNode*>(key));
		resolved_qualified_identifier_table_.erase(static_cast<const QualifiedIdentifierNode*>(key));
		ternary_result_types_.erase(static_cast<const TernaryOperatorNode*>(key));
		structured_binding_plans_.erase(static_cast<const StructuredBindingNode*>(key));
		op_subscript_table_.erase(static_cast<const ArraySubscriptNode*>(key));
		analyzed_op_subscript_queries_.erase(static_cast<const ArraySubscriptNode*>(key));
		resolving_auto_return_functions_.erase(static_cast<const FunctionDeclarationNode*>(key));
	}
}

void SemanticAnalysis::rollbackDiscardedAstState() {
	eraseDiscardedPointerKeys(normalized_bodies_);
	eraseDiscardedPointerKeys(normalized_ast_nodes_);
	eraseDiscardedPointerKeys(normalized_root_nodes_);
	eraseDiscardedPointerKeys(op_call_table_);
	eraseDiscardedPointerKeys(analyzed_op_call_queries_);
	eraseDiscardedPointerKeys(resolved_direct_call_table_);
	eraseDiscardedPointerKeys(analyzed_direct_call_queries_);
	eraseDiscardedPointerKeys(op_unary_deref_table_);
	eraseDiscardedPointerKeys(op_unary_address_table_);
	eraseDiscardedPointerKeys(analyzed_op_unary_address_queries_);
	eraseDiscardedPointerKeys(pending_member_function_addresses_);
	eraseDiscardedPointerKeys(member_function_pointer_address_plans_);
	eraseDiscardedPointerKeys(op_subscript_table_);
	eraseDiscardedPointerKeys(analyzed_op_subscript_queries_);
	eraseDiscardedPointerKeys(resolved_member_access_table_);
	eraseDiscardedPointerKeys(data_member_pointer_access_plans_);
	eraseDiscardedPointerKeys(analyzed_member_access_queries_);
	eraseDiscardedPointerKeys(resolved_identifier_member_table_);
	eraseDiscardedPointerKeys(resolved_qualified_identifier_table_);
	eraseDiscardedPointerKeys(overload_resolution_arg_types_);
	eraseDiscardedPointerKeys(analyzed_overload_resolution_arg_queries_);
	eraseDiscardedPointerKeys(call_ref_bindings_);
	eraseDiscardedPointerKeys(ternary_result_types_);
	eraseDiscardedPointerKeys(structured_binding_plans_);
	eraseDiscardedPointerKeys(resolving_auto_return_functions_);
	auto& copy_init_entries = pending_copy_init_annotations_;
	const size_t write_index = static_cast<size_t>(
		std::remove_if(copy_init_entries.begin(), copy_init_entries.end(), [](const PendingCopyInitAnnotation& annotation) {
			const void* key = annotation.init_expr.raw_pointer();
			return key == nullptr || !gChunkedAnyStorage.containsAddress(key);
		}) - copy_init_entries.begin());
	copy_init_entries.resize(write_index);
	auto& receiver_entries = pending_receiver_call_annotations_;
	const size_t receiver_write_index = static_cast<size_t>(
		std::remove_if(receiver_entries.begin(), receiver_entries.end(), [](const PendingReceiverCallAnnotation& annotation) {
			const bool call_discarded = annotation.call == nullptr || !gChunkedAnyStorage.containsAddress(annotation.call);
			const bool owner_discarded = annotation.owning_function != nullptr && !gChunkedAnyStorage.containsAddress(annotation.owning_function);
			return call_discarded || owner_discarded;
		}) - receiver_entries.begin());
	receiver_entries.resize(receiver_write_index);
}

size_t SemanticAnalysis::beginPendingReceiverCallAnnotationSnapshot() {
	const size_t mark = pending_receiver_call_annotation_snapshots_.size();
	pending_receiver_call_annotation_snapshots_.push_back(pending_receiver_call_annotations_);
	return mark;
}

void SemanticAnalysis::commitPendingReceiverCallAnnotationsFrom(size_t mark) {
	if (pending_receiver_call_annotation_snapshots_.size() > mark) {
		pending_receiver_call_annotation_snapshots_.resize(mark);
	}
}

void SemanticAnalysis::rollbackPendingReceiverCallAnnotationsTo(size_t mark) {
	if (mark < pending_receiver_call_annotation_snapshots_.size()) {
		pending_receiver_call_annotations_ = std::move(pending_receiver_call_annotation_snapshots_[mark]);
		pending_receiver_call_annotation_snapshots_.resize(mark);
	}
}

size_t SemanticAnalysis::beginPendingCopyInitAnnotationSnapshot() {
	const size_t mark = pending_copy_init_annotation_snapshots_.size();
	pending_copy_init_annotation_snapshots_.push_back(pending_copy_init_annotations_);
	return mark;
}

void SemanticAnalysis::commitPendingCopyInitAnnotationsFrom(size_t mark) {
	if (pending_copy_init_annotation_snapshots_.size() > mark) {
		pending_copy_init_annotation_snapshots_.resize(mark);
	}
}

void SemanticAnalysis::rollbackPendingCopyInitAnnotationsTo(size_t mark) {
	if (mark < pending_copy_init_annotation_snapshots_.size()) {
		pending_copy_init_annotations_ = std::move(pending_copy_init_annotation_snapshots_[mark]);
		pending_copy_init_annotation_snapshots_.resize(mark);
	}
}

size_t SemanticAnalysis::odrUsedSpecialMemberCount() const {
	return odr_used_special_members_.size();
}

void SemanticAnalysis::rollbackOdrUsedSpecialMembersTo(size_t count) {
	while (odr_used_special_members_.size() > count) {
		const OdrUsedSpecialMember& entry = odr_used_special_members_.back();
		odr_used_special_member_keys_.erase(odrUsedSpecialMemberKey(entry.owner_type_id, entry.kind));
		odr_used_special_members_.pop_back();
	}
}

size_t SemanticAnalysis::castInfoTableCount() const {
	return cast_info_table_.size();
}

void SemanticAnalysis::rollbackCastInfoTableTo(size_t count) {
	if (cast_info_table_.size() > count) {
		cast_info_table_.resize(count);
	}
	stats_.cast_infos_allocated = cast_info_table_.size();
}

size_t SemanticAnalysis::expressionSlotJournalMark() const {
	return expression_slot_journal_.size();
}

size_t SemanticAnalysis::beginExpressionSlotJournalSegment() {
	const size_t previous_segment_start = expression_slot_journal_segment_start_;
	expression_slot_journal_segment_start_ = expression_slot_journal_.size();
	return previous_segment_start;
}

void SemanticAnalysis::restoreExpressionSlotJournalSegment(size_t segment_start) {
	expression_slot_journal_segment_start_ = segment_start;
}

void SemanticAnalysis::rollbackExpressionSlotJournal(size_t mark) {
	auto& results = requireFrontendContext().semanticExpressionResults();
	while (expression_slot_journal_.size() > mark) {
		const ExpressionSlotJournalEntry entry = expression_slot_journal_.back();
		expression_slot_journal_.pop_back();
		if (entry.kind == ExpressionSlotJournalEntry::Kind::Handle) {
			if (entry.had_previous) {
				expression_handle_bridge_[entry.handle] = entry.previous_id;
			} else {
				expression_handle_bridge_.erase(entry.handle);
			}
		} else if (SemanticExprInfo* record = results.findMutable(entry.record_id); record != nullptr) {
			*record = entry.previous_info;
		}
	}
}

void SemanticAnalysis::clearExpressionSlotJournal() {
	expression_slot_journal_.clear();
	expression_slot_journal_segment_start_ = 0;
}

bool SemanticAnalysis::expressionRecordJournaledInCurrentSegment(ExprId id) const {
	for (size_t index = expression_slot_journal_segment_start_; index < expression_slot_journal_.size(); ++index) {
		const ExpressionSlotJournalEntry& entry = expression_slot_journal_[index];
		if (entry.kind == ExpressionSlotJournalEntry::Kind::Record && entry.record_id == id) {
			return true;
		}
	}
	return false;
}

void SemanticAnalysis::journalExpressionRecordMutation(ExprId id, const SemanticExprInfo& previous_info) {
	if (requireFrontendContext().hasOpenPublicationTransaction() && expressionRecordJournaledInCurrentSegment(id)) {
		return;
	}
	ExpressionSlotJournalEntry entry;
	entry.kind = ExpressionSlotJournalEntry::Kind::Record;
	entry.record_id = id;
	entry.previous_info = previous_info;
	expression_slot_journal_.push_back(entry);
}

SemanticExprInfo* SemanticAnalysis::beginExpressionRecordMutation(ExprId id) {
	if (!id) {
		return nullptr;
	}
	FrontendContext& context = requireFrontendContext();
	SemanticExprInfo* record = context.semanticExpressionResults().findMutable(id);
	if (record == nullptr) {
		return nullptr;
	}
	if (context.hasOpenPublicationTransaction()) {
		journalExpressionRecordMutation(id, *record);
	}
	return record;
}

	void SemanticAnalysis::ensureCallArgConversionsAnnotated(
	const CallExprNode& call_node) {
	tryAnnotateCallArgConversions(call_node);
	const FunctionDeclarationNode* parser_target =
		getParserStoredDirectCallTarget(call_node);
	if (parser_target == nullptr ||
		call_node.has_receiver() ||
		call_node.callee().is_indirect()) {
		return;
	}
	const bool has_definition_bound_metadata =
		call_node.has_definition_lookup_record();
	const bool is_static_member_direct_call =
		!parser_target->parent_struct_name().empty() &&
		parser_target->is_static();
	if (!has_definition_bound_metadata &&
		!is_static_member_direct_call) {
		return;
	}
	annotateResolvedCallResultType(ASTNode(&call_node), *parser_target);
	annotateResolvedCallArgConversions(
		&call_node,
		call_node.arguments(),
		*parser_target,
		" in call argument");
	ensureResolvedCallArgConversionsComplete(
		&call_node,
		call_node.arguments(),
		*parser_target,
		" in call argument");
}

const FunctionDeclarationNode* SemanticAnalysis::resolveSharedDirectCallTarget(
	const CallInfo& call_info,
	const void* call_key,
	TypeIndex fallback_owner_type_index) {
	return resolveCallArgAnnotationTarget(
		call_info,
		call_key,
		fallback_owner_type_index);
}

namespace {
const void* getExpressionKey(const ASTNode& node) {
	return static_cast<const void*>(&node.as<ExpressionNode>());
}

}

CanonicalTypeId SemanticAnalysis::structPointerConversionElementType(CanonicalTypeId return_type_id) {
	const CanonicalTypeDesc& return_desc = type_context_.get(return_type_id);
	if (!isStructPointerConversionResult(return_desc)) {
		return {};
	}
	// [expr.sub]: E1[E2] is an lvalue of the pointer's pointee, so a pointer to
	// an array selects that array rather than its scalar element. Adopt the
	// published structural pointee; a shape with only a flat pointer keeps the
	// legacy one-level peel and no structural child.
	if (return_desc.structural_type_id) {
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		const CanonicalTypeNode pointer_node = nodeUnderQualifiersAndReferences(table, return_desc.structural_type_id);
		if (pointer_node.kind == CanonicalTypeKind::Pointer && pointer_node.child) {
			return type_context_.intern(adoptPublishedStructuralType(return_desc, pointer_node.child));
		}
	}
	TypeSpecifierNode element_type = materializeTypeSpecifierWithMaxPointerDepth(return_desc, return_desc.pointer_levels.size() - 1);
	return canonicalizeTypeForImplicitConversion(element_type);
}

std::optional<TypeSpecifierNode> SemanticAnalysis::getExpressionType(const ASTNode& node) const {
	TypeSpecifierQueryResult query = getExpressionTypeQuery(node);
	return query.hasValue() ? query.type : std::nullopt;
}

namespace {

TypeIndex findDataMemberReceiverLayout(CanonicalTypeTable& table, TypeId type, TypeIndex hint) {
	if (const TypeInfo* info = hint.is_valid() ? tryGetTypeInfo(hint) : nullptr) {
		const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, *info);
		if (imported.status == CanonicalTypeImportStatus::Supported && imported.type == type) {
			return hint.withCategory(TypeCategory::Struct);
		}
	}
	const TypeInfo* exact = tryFindCanonicalOverloadClassTypeInfo(table, type);
	return exact != nullptr ? exact->registeredTypeIndex().withCategory(TypeCategory::Struct) : TypeIndex{};
}

struct VirtualDataMemberPath {
	TypeId anchor;
	uint32_t table_index;
	int64_t fixed_offset_bytes;
};

// The canonical base graph has already selected a unique subobject. The last
// virtual edge on that path is represented in the receiver's virtual-base table.
std::optional<VirtualDataMemberPath> findVirtualDataMemberPath(const CanonicalTypeTable& table, TypeId receiver, TypeId owner) {
	if (const auto index = table.findVirtualBaseIndex(receiver, owner)) {
		return VirtualDataMemberPath{owner, *index, 0};
	}
	const size_t count = table.virtualBaseCount(receiver);
	for (size_t index = 0; index < count; ++index) {
		const TypeId anchor = table.virtualBaseAt(receiver, index).type;
		if (const auto offset = findCanonicalNonVirtualBaseOffset(table, anchor, owner, BaseSubobjectAccess::IgnoreAccess)) {
			return VirtualDataMemberPath{anchor, static_cast<uint32_t>(index), *offset};
		}
	}
	return std::nullopt;
}

} // namespace

void SemanticAnalysis::annotateDataMemberPointerAccess(const PointerToMemberAccessNode& access) {
	data_member_pointer_access_plans_.erase(&access);
	journalPointerCacheWrite(&access);
	auto report = [this, &access](DiagnosticId id, std::string_view message) {
		throw makeStructuredCompileError(context_.diagnostics(), id, DiagnosticSeverity::Error, SourceLocation::fromToken(access.operator_token()), message, {});
	};
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const TypeId operand_type = getExpressionStructuralTypeId(access.member_pointer());
	TypeId member_pointer{};
	if (operand_type) {
		member_pointer = table.withoutTopLevelQualifiers(canonicalTypeWithoutReference(table, operand_type));
		if (table.hasDependentTypeComponents(member_pointer)) {
			return;
		}
	}
	const std::optional<TypeSpecifierNode> operand_syntax = getExpressionType(access.member_pointer());
	// The flat declarator projection can still identify a member pointer whose
	// canonical identity is not published yet (auto-deduced and dependent
	// forms). A publication gap must not become a wrong rejection.
	const bool flat_syntax_is_member_pointer = operand_syntax.has_value() && (operand_syntax->is_member_object_pointer_type() ||
		operand_syntax->is_member_function_pointer() || operand_syntax->has_member_class());
	// A plain pointer operand can still be a member pointer whose member identity
	// was dropped by dependent return-type substitution or an auto-deduced
	// local, and the legacy lowering peels that pointer back to the member.
	// Defer those forms. A parameter whose declared type is a plain pointer, or
	// an expression such as address-of, is unambiguous.
	auto parameter_declares_plain_pointer = [&]() {
		if (!access.member_pointer().is<ExpressionNode>() || current_function_stack_.empty()) {
			return false;
		}
		const auto* identifier = std::get_if<IdentifierNode>(&access.member_pointer().as<ExpressionNode>());
		if (identifier == nullptr) {
			return false;
		}
		for (const ASTNode& parameter_node : current_function_stack_.back()->parameter_nodes()) {
			if (!parameter_node.is<DeclarationNode>()) {
				continue;
			}
			const DeclarationNode& parameter = parameter_node.as<DeclarationNode>();
			if (parameter.identifier_token().value() != identifier->name()) {
				continue;
			}
			const TypeSpecifierNode& parameter_type = parameter.type_specifier_node();
			return !parameter_type.is_member_object_pointer_type() && !parameter_type.is_member_function_pointer() && !parameter_type.has_member_class() &&
				parameter_type.runtime_pointer_depth() > 0;
		}
		return false;
	};
	auto ambiguous_pointer_operand = [&]() {
		if (!access.member_pointer().is<ExpressionNode>()) {
			return false;
		}
		const ExpressionNode& expression = access.member_pointer().as<ExpressionNode>();
		if (std::holds_alternative<CallExprNode>(expression)) {
			return true;
		}
		const auto* identifier = std::get_if<IdentifierNode>(&expression);
		if (identifier == nullptr) {
			return false;
		}
		if (parameter_declares_plain_pointer()) {
			return false;
		}
		if (symbols_.lookup(identifier->getOrInternNameHandle()).has_value()) {
			return false;
		}
		// Function locals are not in the parser symbol table. The semantic scope
		// stack carries their canonical declared type, which is authoritative
		// unless the type is still dependent.
		const CanonicalTypeId local_type = lookupLocalType(identifier->getOrInternNameHandle());
		if (local_type.value != 0) {
			const CanonicalTypeImport local_import = tryImportCanonicalTypeDesc(type_context_.get(local_type));
			if (local_import.status == CanonicalTypeImportStatus::Supported) {
				return table.hasDependentTypeComponents(local_import.type);
			}
			return true;
		}
		return true;
	};
	const bool operand_pointer_is_ambiguous = ambiguous_pointer_operand();
	if (member_pointer) {
		const CanonicalTypeKind member_pointer_kind = table.node(member_pointer).kind;
		if (member_pointer_kind == CanonicalTypeKind::MemberFunctionPointer) {
			// A member-function pointer access is a call operand; the call path
			// owns its operand and signature diagnostics.
			return;
		}
		if (member_pointer_kind != CanonicalTypeKind::MemberObjectPointer) {
			if (flat_syntax_is_member_pointer) {
				return;
			}
			if (operand_pointer_is_ambiguous && operand_syntax.has_value() && operand_syntax->runtime_pointer_depth() > 0) {
				return;
			}
			report(DiagnosticId::InvalidDataMemberPointerOperand, "Pointer-to-member access requires a pointer-to-member right operand");
		}
	} else {
		// A concrete builtin operand has no structural identity of its own. The
		// flat expression type is still conclusive when it cannot name a
		// pointer-to-member; defer anything dependent or unresolved.
		if (!operand_syntax.has_value() || flat_syntax_is_member_pointer) {
			return;
		}
		const TypeSpecifierNode& syntax = *operand_syntax;
		const TypeCategory resolved = syntax.type_index().is_valid() ? resolve_type_alias(syntax.type_index()) : syntax.category();
		if (resolved == TypeCategory::MemberObjectPointer || resolved == TypeCategory::MemberFunctionPointer) {
			return;
		}
		const bool concrete_non_pointer = is_primitive_type(resolved) || resolved == TypeCategory::Enum || resolved == TypeCategory::Struct ||
			resolved == TypeCategory::FunctionPointer;
		const bool concrete_pointer = syntax.runtime_pointer_depth() > 0 && !operand_pointer_is_ambiguous;
		if (!concrete_non_pointer && !concrete_pointer) {
			return;
		}
		report(DiagnosticId::InvalidDataMemberPointerOperand, "Pointer-to-member access requires a pointer-to-member right operand");
	}
	const CanonicalTypeId receiver_id = inferExpressionType(access.object());
	if (!receiver_id) {
		return;
	}
	const CanonicalTypeDesc& receiver_desc = type_context_.get(receiver_id);
	const CanonicalTypeImport imported_receiver = tryImportCanonicalTypeDesc(receiver_desc);
	if (imported_receiver.status != CanonicalTypeImportStatus::Supported || table.hasDependentTypeComponents(imported_receiver.type)) {
		return;
	}

	TypeId receiver = table.withoutTopLevelQualifiers(canonicalTypeWithoutReference(table, imported_receiver.type));
	bool decay_array_receiver = false;
	if (access.is_arrow()) {
		const CanonicalTypeNode pointer = table.node(receiver);
		// An array receiver decays once to a pointer to its first element.
		decay_array_receiver = pointer.kind == CanonicalTypeKind::Array;
		receiver = (pointer.kind == CanonicalTypeKind::Pointer || decay_array_receiver) ? table.withoutTopLevelQualifiers(pointer.child) : TypeId{};
	}
	if (!receiver || !isCanonicalClassTypeKind(table.node(receiver).kind)) {
		report(DiagnosticId::InvalidDataMemberPointerReceiver, "Data-member pointer access requires a class object or a pointer to a class object for ->*");
	}
	const TypeId owner = table.memberPointerOwner(member_pointer);
	DataMemberPointerAccessPlan plan{
		.receiver_class = receiver,
		.member_owner = owner,
		.member_pointee = table.memberPointerPointee(member_pointer),
		.decay_array_receiver = decay_array_receiver,
		.virtual_base = std::nullopt};

	if (receiver != owner) {
		auto relation = classifyCanonicalDerivedBaseConversion(table, receiver, owner);
		if (!relation) {
			// Some declaration families have yet to publish a class-base schema.
			return;
		}
		if (relation == DerivedBaseConversionKind::Inaccessible) {
			if (!context_.isAccessControlDisabled() && !receiverBaseIsAccessible(findDataMemberReceiverLayout(table, receiver, receiver_desc.type_index),
					findDataMemberReceiverLayout(table, owner, TypeIndex{}))) {
				report(DiagnosticId::InaccessibleDerivedToBaseConversion, "Cannot convert to an inaccessible base class");
			}
			relation = classifyCanonicalDerivedBaseConversion(table, receiver, owner, BaseSubobjectAccess::IgnoreAccess);
		}
		if (relation == DerivedBaseConversionKind::Ambiguous) {
			report(DiagnosticId::AmbiguousDerivedToBaseConversion, "Ambiguous derived-to-base conversion");
		}
		if (relation == DerivedBaseConversionKind::PublicVirtual) {
			const auto path = findVirtualDataMemberPath(table, receiver, owner);
			if (!path) {
				throw InternalError("Data-member pointer receiver is missing its virtual-base layout");
			}
			const TypeIndex receiver_layout = findDataMemberReceiverLayout(table, receiver, receiver_desc.type_index);
			const TypeIndex anchor_layout = findDataMemberReceiverLayout(table, path->anchor, TypeIndex{});
			if (!receiver_layout.is_valid() || !anchor_layout.is_valid()) {
				throw InternalError("Data-member pointer receiver is missing a virtual-base layout projection");
			}
			plan.virtual_base = DataMemberPointerAccessPlan::VirtualBase{receiver_layout, anchor_layout, path->table_index};
			plan.fixed_offset_bytes = path->fixed_offset_bytes;
		} else if (relation == DerivedBaseConversionKind::UniquePublicNonVirtual) {
			const auto offset = findCanonicalNonVirtualBaseOffset(table, receiver, owner, BaseSubobjectAccess::IgnoreAccess);
			if (!offset) {
				throw InternalError("Data-member pointer receiver is missing its base offset");
			}
			plan.fixed_offset_bytes = *offset;
		} else {
			report(DiagnosticId::InvalidDataMemberPointerReceiver, "Data-member pointer owner is not a base of the receiver class");
		}
	}
	data_member_pointer_access_plans_.insert_or_assign(&access, plan);
	journalPointerCacheWrite(&access);
}

const DataMemberPointerAccessPlan* SemanticAnalysis::getDataMemberPointerAccessPlan(const PointerToMemberAccessNode& access) const {
	const auto it = data_member_pointer_access_plans_.find(&access);
	return it != data_member_pointer_access_plans_.end() ? &it->second : nullptr;
}

std::optional<TypeSpecifierNode> SemanticAnalysis::projectDataMemberPointerPointee(TypeId pointee) const {
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const CanonicalDeclaratorExport exported = exportCanonicalDeclarator(table, pointee);
	if (exported.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}
	TypeSpecifierNode syntax;
	applyCanonicalDeclaratorBase(syntax, table, exported.base);
	syntax.set_ordered_declarator(exported.components);
	setMaterializedTypeSpecifierSize(syntax);
	return syntax;
}

std::optional<TypeSpecifierNode> SemanticAnalysis::getMemberPointerPointeeType(const ASTNode& member_pointer_expression) {
	const CanonicalTypeId type_id = inferExpressionType(member_pointer_expression);
	if (type_id) {
		const CanonicalTypeDesc& desc = type_context_.get(type_id);
		if (desc.structural_type_id) {
			CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
			const TypeId member_pointer = table.withoutTopLevelQualifiers(canonicalTypeWithoutReference(table, desc.structural_type_id));
			if (table.node(member_pointer).kind == CanonicalTypeKind::MemberObjectPointer) {
				const TypeId pointee = table.memberPointerPointee(member_pointer);
				return pointee ? projectDataMemberPointerPointee(pointee) : std::nullopt;
			}
		}
	}
	// Transitional guard: dependent, substituted, and ternary member-pointer
	// expressions may not have published structural identity yet. The access
	// operator already establishes that the operand is a member pointer, so peel
	// one flat level as the pointee until identity publication covers the form.
	const std::optional<TypeSpecifierNode> syntax = getExpressionType(member_pointer_expression);
	if (!syntax.has_value()) {
		return std::nullopt;
	}
	TypeSpecifierNode pointee = *syntax;
	pointee.set_reference_qualifier(ReferenceQualifier::None);
	if (pointee.has_member_object_pointee()) {
		return pointee.member_object_pointee();
	}
	pointee.clear_member_class_identity();
	pointee.clear_injected_class_declaration();
	if (pointee.has_ordered_declarator() && !pointee.declarator_components().empty()) {
		while (!pointee.declarator_components().empty()) {
			const DeclaratorComponentKind outer = pointee.declarator_components().front().kind;
			if (outer != DeclaratorComponentKind::LValueReference && outer != DeclaratorComponentKind::RValueReference) {
				break;
			}
			pointee.remove_outermost_ordered_declarator_component();
		}
		if (!pointee.declarator_components().empty()) {
			const DeclaratorComponentKind outer = pointee.declarator_components().front().kind;
			if (outer == DeclaratorComponentKind::Pointer || outer == DeclaratorComponentKind::MemberObjectPointer ||
				outer == DeclaratorComponentKind::MemberFunctionPointer) {
				pointee.remove_outermost_ordered_declarator_component();
			}
		}
	} else if (!pointee.pointer_levels().empty()) {
		pointee.remove_pointer_level();
	} else {
		return std::nullopt;
	}
	setMaterializedTypeSpecifierSize(pointee);
	return pointee;
}

std::optional<TypeId> SemanticAnalysis::getMemberPointerOwnerType(const ASTNode& member_pointer_expression) {
	if (member_pointer_expression.is<ExpressionNode>()) {
		const ExpressionNode& expression = member_pointer_expression.as<ExpressionNode>();
		if (const auto* unary = std::get_if<UnaryOperatorNode>(&expression);
			unary != nullptr && unary->op() == "&" && unary->get_operand().is<ExpressionNode>()) {
			const ExpressionNode& operand = unary->get_operand().as<ExpressionNode>();
			if (const auto* qualified = std::get_if<QualifiedIdentifierNode>(&operand)) {
				const auto resolved = tryResolveQualifiedIdentifier(*qualified, QualifiedDataMemberPolicy::Allow);
				if (resolved.has_value() && resolved->kind == ResolvedQualifiedIdentifierInfo::Kind::NonStaticDataMember &&
					resolved->member_owner_type_index.is_valid()) {
					if (const TypeInfo* owner_info = tryGetTypeInfo(resolved->member_owner_type_index)) {
						CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
						const CanonicalTypeImport imported_owner = importCanonicalClassTypeInfo(table, *owner_info);
						if (imported_owner.status == CanonicalTypeImportStatus::Supported) {
							return imported_owner.type;
						}
					}
				}
			}
		}
	}
	const CanonicalTypeId type_id = inferExpressionType(member_pointer_expression);
	if (type_id) {
		const CanonicalTypeDesc& desc = type_context_.get(type_id);
		if (desc.structural_type_id) {
			CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
			const TypeId member_pointer = table.withoutTopLevelQualifiers(canonicalTypeWithoutReference(table, desc.structural_type_id));
			const CanonicalTypeKind kind = table.node(member_pointer).kind;
			if (kind == CanonicalTypeKind::MemberObjectPointer || kind == CanonicalTypeKind::MemberFunctionPointer) {
				const TypeId owner = table.memberPointerOwner(member_pointer);
				return owner ? std::optional<TypeId>(owner) : std::nullopt;
			}
		}
	}
	const std::optional<TypeSpecifierNode> syntax = getExpressionType(member_pointer_expression);
	if (!syntax.has_value()) {
		return std::nullopt;
	}
	TypeSpecifierNode bound_syntax = *syntax;
	bound_syntax.set_reference_qualifier(ReferenceQualifier::None);
	tryBindPublishedMemberClassEntity(bound_syntax);
	if (bound_syntax.has_member_class_type_id()) {
		return bound_syntax.member_class_type_id();
	}
	if (bound_syntax.has_member_class_entity()) {
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		const TypeId owner = table.record(bound_syntax.member_class_entity());
		return owner ? std::optional<TypeId>(owner) : std::nullopt;
	}
	return std::nullopt;
}

TypeId SemanticAnalysis::getExpressionStructuralTypeId(const ASTNode& node) {
	const CanonicalTypeId type_id = inferExpressionType(node);
	if (!type_id) {
		return {};
	}
	return type_context_.get(type_id).structural_type_id;
}

std::optional<CanonicalTypeId> SemanticAnalysis::getPublishedExpressionTypeId(const ASTNode& node) const {
	if (!node.is<ExpressionNode>()) {
		return std::nullopt;
	}
	const auto slot = getSlot(node);
	if (!slot.has_value() || !slot->expression_result_id) {
		return std::nullopt;
	}
	const SemanticExprInfo* published = findUsablePublishedResult(slot->expression_result_id, SemanticExprFlags::IsResultPublished);
	if (published == nullptr || !published->type_id || type_context_.find(published->type_id) == nullptr) {
		return std::nullopt;
	}
	return published->type_id;
}

std::optional<ImplicitCastInfo> SemanticAnalysis::getPublishedCastInfo(const ASTNode& node) const {
	if (!node.is<ExpressionNode>()) {
		return std::nullopt;
	}
	const auto slot = getSlot(node);
	if (!slot.has_value() || !slot->expression_result_id) {
		return std::nullopt;
	}
	const SemanticExprInfo* published = findUsablePublishedResult(slot->expression_result_id, SemanticExprFlags::IsResultPublished);
	if (published == nullptr || !published->cast_info_index) {
		return std::nullopt;
	}
	const uint32_t cast_index = published->cast_info_index.value;
	if (cast_index > cast_info_table_.size()) {
		return std::nullopt;
	}
	return cast_info_table_[cast_index - 1u];
}

std::optional<ValueCategory> SemanticAnalysis::getPublishedResultValueCategory(const ASTNode& node) const {
	if (!node.is<ExpressionNode>()) {
		return std::nullopt;
	}
	const auto slot = getSlot(node);
	if (!slot.has_value() || !slot->expression_result_id) {
		return std::nullopt;
	}
	const SemanticExprInfo* published = findUsablePublishedResult(slot->expression_result_id, SemanticExprFlags::IsResultPublished);
	if (published == nullptr) {
		return std::nullopt;
	}
	return published->value_category;
}

std::optional<size_t> SemanticAnalysis::getExpressionSizeBytes(const ASTNode& node) const {
	// The published expression result is the only size authority: a legacy slot
	// can hold an operand-conversion type, which would make sizeof report the
	// wrong type for comma and assignment expressions.
	const std::optional<CanonicalTypeId> type_id = getPublishedExpressionTypeId(node);
	return type_id.has_value() ? getTypeSizeBytes(*type_id) : std::nullopt;
}

std::optional<size_t> SemanticAnalysis::getTypeSizeBytes(CanonicalTypeId type_id) const {
	if (!type_id) {
		return std::nullopt;
	}
	const CanonicalTypeDesc& desc = type_context_.get(type_id);
	if (!desc.structural_type_id) {
		return std::nullopt;
	}
	return tryGetCanonicalObjectSizeBytes(requireFrontendContext().canonicalTypes(), desc.structural_type_id);
}

TypeSpecifierQueryResult SemanticAnalysis::getExpressionTypeQuery(const ASTNode& node) const {
	if (!node.is<ExpressionNode>()) {
		// Old-style literal nodes stored outside ExpressionNode have no slot or
		// ExprId, so there is no published result to answer from. Fail closed
		// instead of reconstructing a type from parser syntax.
		return {TypeSpecifierQueryResult::State::AnalyzedAbsent, std::nullopt};
	}

	const void* key = getExpressionKey(node);
	const auto slot = getSlot(node);
	if (!slot.has_value() || !slot->has_type()) {
		if (normalized_ast_nodes_.count(key) > 0) {
			return {TypeSpecifierQueryResult::State::AnalyzedAbsent, std::nullopt};
		}
		return {TypeSpecifierQueryResult::State::NotYetAnalyzed, std::nullopt};
	}

	// Every normalized expression publishes an ExprId-keyed result. The query
	// consumes only that validated authority: findUsablePublishedResult checks
	// the record, the IsResultPublished flag, and the TypeContext range before
	// the type_id is materialized. Source category and addressability are read
	// through expressionSourceValueCategory and expressionAddressability; no
	// value-category reference marker is synthesized here.
	if (slot->expression_result_id) {
		const SemanticExprInfo* published = findUsablePublishedResult(slot->expression_result_id, SemanticExprFlags::IsResultPublished);
		if (published != nullptr && published->type_id) {
			// Qualified static members publish their resolved declaration shape as
			// an ExprId-keyed fact so parser-facing queries keep reference and
			// callable-alias declarator details that canonical materialization can
			// flatten. The fact is only read when the published result is valid.
			const SemanticStaticMemberQueryFact* static_member =
				requireFrontendContext().staticMemberQueryFacts().find(slot->expression_result_id);
			if (static_member != nullptr && static_member->type.category() != TypeCategory::Invalid) {
				return {TypeSpecifierQueryResult::State::Available, static_member->type};
			}
			return {TypeSpecifierQueryResult::State::Available, materializeTypeSpecifier(type_context_.get(published->type_id))};
		}
	}
	// An unpublished or rolled-back slot has no authoritative semantic result.
	// Fail closed instead of reconstructing the type from the slot's storage.
	if (normalized_ast_nodes_.count(key) > 0) {
		return {TypeSpecifierQueryResult::State::AnalyzedAbsent, std::nullopt};
	}
	return {TypeSpecifierQueryResult::State::NotYetAnalyzed, std::nullopt};
}

std::optional<TypeSpecifierNode> SemanticAnalysis::publishKnownExpressionType(
	const ASTNode& expression,
	const TypeSpecifierNode& type,
	ValueCategory source_category) {
	if (!expression.is<ExpressionNode>()) {
		throw InternalError("Published expression is not an expression node");
	}
	const CanonicalTypeId type_id = canonicalizeType(type);
	if (!type_id) {
		throw InternalError("Published expression type could not be canonicalized");
	}
	auto& results = requireFrontendContext().semanticExpressionResults();
	SemanticSlot published = getSlot(expression).value_or(SemanticSlot{});
	published.type_id = type_id;
	published.value_category = source_category;
	if (published.expression_result_id) {
		if (SemanticExprInfo* existing = beginExpressionRecordMutation(published.expression_result_id); existing != nullptr) {
			existing->type_id = type_id;
			existing->value_category = source_category;
			existing->source_value_category = source_category;
			existing->flags = existing->flags | SemanticExprFlags::IsResultPublished;
		} else {
			throw InternalError("Published expression result arena record is missing");
		}
	} else {
		SemanticExprInfo info;
		info.type_id = type_id;
		info.value_category = source_category;
		info.source_value_category = source_category;
		info.cast_info_index = published.cast_info_index;
		info.flags = SemanticExprFlags::IsResultPublished;
		published.expression_result_id = results.publish(info);
		setSlot(expression, published);
	}
	if (const auto* qualified_identifier = std::get_if<QualifiedIdentifierNode>(&expression.as<ExpressionNode>())) {
		publishQualifiedStaticMemberQueryShape(expression, *qualified_identifier);
	}
	TypeSpecifierQueryResult query = getExpressionTypeQuery(expression);
	if (!query.hasValue()) {
		throw InternalError("Published expression type query has no type");
	}
	return query.type;
}

std::optional<TypeSpecifierNode> SemanticAnalysis::publishConstantOperandType(const ASTNode& operand) {
	// Constant-expression operands are often evaluated before their enclosing
	// expression is a pending semantic root. Sema still owns type inference;
	// publish that derived answer once in the arena so every constexpr query
	// consumes the same result. An operand sema cannot type stays unpublished.
	if (!operand.is<ExpressionNode>()) {
		return std::nullopt;
	}
	const ExpressionNode& expression = operand.as<ExpressionNode>();
	if (const auto* qualified = std::get_if<QualifiedIdentifierNode>(&expression)) {
		std::optional<ResolvedQualifiedIdentifierInfo> resolved = getResolvedQualifiedIdentifier(qualified);
		if (!resolved.has_value()) {
			resolved = tryResolveQualifiedIdentifier(*qualified, QualifiedDataMemberPolicy::Allow);
		}
		// [expr.prim.id]: an id-expression naming a non-static data member
		// without an object is valid inside unevaluated operands such as
		// sizeof. Sema resolves that member; publish its type here instead of
		// walking parser syntax for the constant-expression query.
		if (resolved.has_value() && resolved->kind == ResolvedQualifiedIdentifierInfo::Kind::NonStaticDataMember) {
			return publishKnownExpressionType(operand, resolved->type, ValueCategory::LValue);
		}
	}
	if (getPublishedExpressionTypeId(operand).has_value()) {
		TypeSpecifierQueryResult query = getExpressionTypeQuery(operand);
		return query.hasValue() ? query.type : std::nullopt;
	}
	const CanonicalTypeId operand_type_id = inferExpressionType(operand);
	if (!operand_type_id) {
		return std::nullopt;
	}
	const TypeSpecifierNode operand_type = materializeTypeSpecifier(type_context_.get(operand_type_id));
	return publishKnownExpressionType(operand, operand_type, inferExpressionValueCategory(operand));
}

TypeSpecifierQueryResult SemanticAnalysis::analyzeExpressionTypeQuery(const ASTNode& node) {
	SemanticContext ctx;
	normalizeExpression(node, ctx);
	return getExpressionTypeQuery(node);
}

std::optional<TypeSpecifierNode> SemanticAnalysis::getTernaryResultType(const TernaryOperatorNode& ternary_node) const {
	auto it = ternary_result_types_.find(&ternary_node);
	if (it == ternary_result_types_.end()) {
		return std::nullopt;
	}
	return materializeTypeSpecifier(type_context_.get(it->second));
}

std::optional<TypeSpecifierNode> SemanticAnalysis::getOverloadResolutionArgType(const ASTNode& arg) {
	if (TypeSpecifierQueryResult cached = getOverloadResolutionArgTypeQuery(arg); cached.hasValue()) {
		return cached.type;
	}
	if (arg.is<ExpressionNode>()) {
		if (std::optional<TypeSpecifierNode> overload_arg_type =
				parserSemanticServices().getExpressionTypeWithCategory(arg, expressionSemantics(arg).value_category);
			overload_arg_type.has_value()) {
			cacheOverloadResolutionArgType(arg, *overload_arg_type);
			return overload_arg_type;
		}
	}
	auto result = buildOverloadResolutionArgType(arg, nullptr);
	if (result.has_value()) {
		cacheOverloadResolutionArgType(arg, *result);
	}
	return result;
}

const void* SemanticAnalysis::getOverloadResolutionArgQueryKey(const ASTNode& arg) const {
	if (!arg.is<ExpressionNode>()) {
		return nullptr;
	}
	return getExpressionKey(arg);
}

void SemanticAnalysis::markOverloadResolutionArgQueryAnalyzed(const ASTNode& arg) {
	if (const void* key = getOverloadResolutionArgQueryKey(arg); key != nullptr) {
		analyzed_overload_resolution_arg_queries_.insert(key);
		journalPointerCacheWrite(key);
	}
}

void SemanticAnalysis::cacheOverloadResolutionArgType(const ASTNode& arg, const TypeSpecifierNode& type) {
	if (const void* key = getOverloadResolutionArgQueryKey(arg); key != nullptr) {
		overload_resolution_arg_types_[key] = type;
		journalPointerCacheWrite(key);
	}
}

void SemanticAnalysis::registerCodegenSynthesizedOverloadArgType(const ASTNode& arg, const TypeSpecifierNode& type) {
	if (!arg.is<ExpressionNode>()) {
		return;
	}
	if (const void* key = getOverloadResolutionArgQueryKey(arg); key != nullptr) {
		overload_resolution_arg_types_[key] = type;
		analyzed_overload_resolution_arg_queries_.insert(key);
		journalPointerCacheWrite(key);
	}
}

void SemanticAnalysis::markCodegenSynthesizedSubscript(const ArraySubscriptNode& subscript_node, const TypeSpecifierNode& element_type) {
	analyzed_op_subscript_queries_.insert(&subscript_node);
	op_subscript_table_.erase(&subscript_node);
	journalPointerCacheWrite(&subscript_node);
	const CanonicalTypeId element_type_id = canonicalizeType(element_type);
	if (!element_type_id) {
		return;
	}
	SemanticSlot slot = getSlotBySyntaxHandle(&subscript_node).value_or(SemanticSlot{});
	slot.type_id = element_type_id;
	slot.value_category = ValueCategory::LValue;
	setSlotBySyntaxHandle(&subscript_node, slot);
}

void SemanticAnalysis::registerCodegenSynthesizedLocalType(StringHandle name, const TypeSpecifierNode& type) {
	if (!name.isValid()) {
		return;
	}
	const CanonicalTypeId type_id = canonicalizeType(type);
	if (!type_id) {
		return;
	}
	codegen_synthesized_local_types_[name] = type_id;
}

CanonicalTypeId SemanticAnalysis::getCodegenSynthesizedLocalType(StringHandle name) const {
	if (!name.isValid()) {
		return {};
	}
	auto it = codegen_synthesized_local_types_.find(name);
	if (it == codegen_synthesized_local_types_.end()) {
		return {};
	}
	return it->second;
}

TypeSpecifierQueryResult SemanticAnalysis::getOverloadResolutionArgTypeQuery(const ASTNode& arg) const {
	if (!arg.is<ExpressionNode>()) {
		if (auto type = getExpressionType(arg); type.has_value()) {
			return {TypeSpecifierQueryResult::State::Available, type};
		}
		return {TypeSpecifierQueryResult::State::AnalyzedAbsent, std::nullopt};
	}

	const void* key = getOverloadResolutionArgQueryKey(arg);
	if (auto it = overload_resolution_arg_types_.find(key); it != overload_resolution_arg_types_.end()) {
		return {TypeSpecifierQueryResult::State::Available, it->second};
	}
	if (analyzed_overload_resolution_arg_queries_.count(key) > 0) {
		return {TypeSpecifierQueryResult::State::AnalyzedAbsent, std::nullopt};
	}
	return {TypeSpecifierQueryResult::State::NotYetAnalyzed, std::nullopt};
}

SemanticAddressability SemanticAnalysis::inferExpressionAddressability(const ASTNode& node) const {
	if (!node.is<ExpressionNode>()) {
		return {};
	}
	const ExpressionNode& expr = node.as<ExpressionNode>();
	SemanticAddressability result;
	if (const auto* identifier = std::get_if<IdentifierNode>(&expr)) {
		switch (identifier->binding()) {
			case IdentifierBinding::Global:
				result.kind = SemanticAddressability::Kind::NamespaceGlobal;
				break;
			case IdentifierBinding::StaticMember:
				result.kind = SemanticAddressability::Kind::StaticDataMember;
				break;
			case IdentifierBinding::StaticLocal:
				result.kind = SemanticAddressability::Kind::FunctionLocalStatic;
				break;
			default:
				return result;
		}
		// Unqualified globals and function-local statics have no sema-owned
		// designator yet; lowering resolves the storage symbol from the binding
		// but needs the published kind as its authority to name storage.
		result.storage_name = identifier->resolved_name();
		return result;
	}
	if (const auto* qualified = std::get_if<QualifiedIdentifierNode>(&expr)) {
		const auto resolved = getResolvedQualifiedIdentifier(qualified);
		if (!resolved.has_value() || !resolved->storage_name.isValid()) {
			return result;
		}
		if (resolved->kind == ResolvedQualifiedIdentifierInfo::Kind::StaticMember) {
			result.kind = SemanticAddressability::Kind::StaticDataMember;
		} else if (resolved->kind == ResolvedQualifiedIdentifierInfo::Kind::Symbol && resolved->is_global) {
			result.kind = SemanticAddressability::Kind::NamespaceGlobal;
		} else {
			return result;
		}
		result.storage_name = resolved->storage_name;
	}
	return result;
}

ValueCategory SemanticAnalysis::inferExpressionValueCategory(const ASTNode& node) {
	if (!node.is<ExpressionNode>()) {
		return ValueCategory::PRValue;
	}

	const ExpressionNode& expr = node.as<ExpressionNode>();
	return std::visit([this](const auto& inner) -> ValueCategory {
		using T = std::decay_t<decltype(inner)>;
		auto getReferenceQualifiedValueCategory = [](const ASTNode& type_node) -> std::optional<ValueCategory> {
			if (!type_node.is<TypeSpecifierNode>()) {
				return std::nullopt;
			}
			const TypeSpecifierNode& type = type_node.as<TypeSpecifierNode>();
			if (type.is_rvalue_reference()) {
				return ValueCategory::XValue;
			}
			if (type.is_reference()) {
				return ValueCategory::LValue;
			}
			return ValueCategory::PRValue;
		};
		if constexpr (std::is_same_v<T, IdentifierNode>) {
			if (inner.name() == "this"sv) {
				return ValueCategory::PRValue;
			}
			return inner.binding() != IdentifierBinding::EnumConstant ? ValueCategory::LValue : ValueCategory::PRValue;
		} else if constexpr (std::is_same_v<T, QualifiedIdentifierNode>) {
			if (auto resolved = getResolvedQualifiedIdentifier(&inner); resolved.has_value() &&
				resolved->kind == ResolvedQualifiedIdentifierInfo::Kind::EnumConstant) {
				return ValueCategory::PRValue;
			}
			return ValueCategory::LValue;
		} else if constexpr (std::is_same_v<T, ArraySubscriptNode>) {
			if (const auto slot = getSlotBySyntaxHandle(&inner); slot.has_value() && slot->has_type()) {
				return slot->value_category;
			}
			const CanonicalTypeId first_type_id = inferExpressionType(inner.left_expr());
			const CanonicalTypeId second_type_id = inferExpressionType(inner.right_expr());
			if (first_type_id && second_type_id) {
				CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
				const bool reversed = isCanonicalSubscriptIndex(table, type_context_.get(first_type_id));
				const auto& array_desc = type_context_.get(reversed ? second_type_id : first_type_id);
				const ASTNode& array_operand = reversed ? inner.right_expr() : inner.left_expr();
				if (array_desc.structural_type_id && nodeUnderQualifiersAndReferences(table, array_desc.structural_type_id).kind == CanonicalTypeKind::Array &&
					inferExpressionValueCategory(array_operand) != ValueCategory::LValue) {
					return ValueCategory::XValue;
				}
			}
			return ValueCategory::LValue;
		} else if constexpr (std::is_same_v<T, StringLiteralNode>) {
			return ValueCategory::LValue;
		} else if constexpr (std::is_same_v<T, PointerToMemberAccessNode>) {
			const CanonicalTypeId member_pointer_type_id =
				inferExpressionType(inner.member_pointer());
			if (member_pointer_type_id) {
				const CanonicalTypeDesc& member_pointer_desc =
					type_context_.get(member_pointer_type_id);
				if (member_pointer_desc.function_signature.has_value()) {
					return ValueCategory::PRValue;
				}
			}
			const ValueCategory object_category = inner.is_arrow()
				? ValueCategory::LValue
				: inferExpressionValueCategory(inner.object());
			switch (object_category) {
				case ValueCategory::LValue:
					return ValueCategory::LValue;
				case ValueCategory::XValue:
				case ValueCategory::PRValue:
					return ValueCategory::XValue;
				default:
					throw InternalError("Unexpected pointer-to-member object value category");
			}
		} else if constexpr (std::is_same_v<T, MemberAccessNode>) {
			// C++20 [expr.ref]/4: if the member is a reference, the result is
			// always an lvalue regardless of the object's value category.
			if (auto object_info = resolveMemberAccessObjectInfo(inner); object_info.has_value()) {
				const StructTypeInfo* si = object_info->object_type_info->getStructInfo();
				if (si) {
					const StringHandle member_handle = StringTable::getOrInternStringHandle(inner.member_name());
					for (const auto& m : si->members) {
						if (m.getName() == member_handle) {
							if (m.is_reference()) {
								return ValueCategory::LValue;
							}
							break;
						}
					}
				}
			}
			const ValueCategory object_category = inner.is_arrow()
				? ValueCategory::LValue
				: inferExpressionValueCategory(inner.object());
			switch (object_category) {
				case ValueCategory::LValue:
					return ValueCategory::LValue;
				case ValueCategory::XValue:
				case ValueCategory::PRValue:
					return ValueCategory::XValue;
				default:
					throw InternalError("Unexpected member-access object value category");
			}
		} else if constexpr (std::is_same_v<T, UnaryOperatorNode>) {
			const std::string_view op = inner.op();
			if (op == "&" && !inner.is_builtin_addressof()) {
				if (const ResolvedUnaryOperatorCall* resolved_address =
						getResolvedUnaryAddressOfOperator(&inner)) {
					if (auto category = getReferenceQualifiedValueCategory(
							resolved_address->function->decl_node().type_node());
						category.has_value()) {
						return *category;
					}
				}
			}
			if (op == "*" || op == "++" || op == "--") {
				return ValueCategory::LValue;
			}
			return ValueCategory::PRValue;
		} else if constexpr (std::is_same_v<T, BinaryOperatorNode>) {
			if (inner.has_resolved_member_operator_overload()) {
				const StructMemberFunction* member_overload = inner.resolved_member_operator_overload();
				if (member_overload && member_overload->function_decl.is<FunctionDeclarationNode>()) {
					if (auto category = getReferenceQualifiedValueCategory(
							member_overload->function_decl.as<FunctionDeclarationNode>().decl_node().type_node());
						category.has_value()) {
						return *category;
					}
				}
			}
			if (inner.has_resolved_free_function_operator_overload()) {
				if (const FunctionDeclarationNode* free_overload = inner.resolved_free_function_operator_overload()) {
					if (auto category = getReferenceQualifiedValueCategory(free_overload->decl_node().type_node());
						category.has_value()) {
						return *category;
					}
				}
			}

			const std::string_view op = inner.op();
			if (op == ",") {
				return inferExpressionValueCategory(inner.get_rhs());
			}
			if (op == "=" || op == "+=" || op == "-=" || op == "*=" ||
				op == "/=" || op == "%=" || op == "&=" || op == "|=" ||
				op == "^=" || op == "<<=" || op == ">>=") {
				return ValueCategory::LValue;
			}
			return ValueCategory::PRValue;
		} else if constexpr (std::is_same_v<T, TernaryOperatorNode>) {
			// C++20 [expr.cond]/5: a conditional expression keeps its glvalue
			// category only when both selected operands have the same type and
			// value category. Array operands are converted to pointers before
			// this rule can apply, so an array branch always makes the result a
			// prvalue in the pointer case.
			const CanonicalTypeId true_type_id = inferExpressionType(inner.true_expr());
			const CanonicalTypeId false_type_id = inferExpressionType(inner.false_expr());
			if (!true_type_id || !false_type_id) {
				return ValueCategory::PRValue;
			}

			const ValueCategory true_category = conditionalCallableOperandCategory(*this, inner.true_expr(), inferExpressionValueCategory(inner.true_expr()));
			const ValueCategory false_category = conditionalCallableOperandCategory(*this, inner.false_expr(),
				inferExpressionValueCategory(inner.false_expr()));
			if (true_category != false_category || true_category == ValueCategory::PRValue) {
				return ValueCategory::PRValue;
			}
			bool same_type = canonical_types_match(true_type_id, false_type_id);
			if (!same_type) {
				const CanonicalTypeDesc true_desc = type_context_.get(true_type_id);
				const CanonicalTypeDesc false_desc = type_context_.get(false_type_id);
				same_type = static_cast<bool>(tryGetConditionalCallableGlvalueType(true_desc, false_desc, true_category, false_category));
			}
			return same_type ? true_category : ValueCategory::PRValue;
		} else if constexpr (std::is_same_v<T, CallExprNode>) {
			const FunctionDeclarationNode* func_decl = nullptr;
			const ResolvedFunctionQueryResult direct_call_query = getResolvedDirectCallQuery(&inner);
			if (direct_call_query.hasValue()) {
				func_decl = direct_call_query.function;
			}
			if (!func_decl) {
				const ResolvedFunctionQueryResult op_call_query = getResolvedOpCallQuery(&inner);
				if (op_call_query.hasValue()) {
					func_decl = op_call_query.function;
				}
			}
			if (!func_decl) {
				func_decl = getParserStoredDirectCallTarget(inner);
			}
			if (func_decl) {
				if (auto category = getReferenceQualifiedValueCategory(func_decl->decl_node().type_node());
					category.has_value()) {
					return *category;
				}
			}
			if (inner.call_kind() == CalleeKind::IndirectCall) {
				if (auto return_type = tryGetIndirectCallReturnType(inner); return_type.has_value()) {
					if (return_type->is_rvalue_reference()) {
						return ValueCategory::XValue;
					}
					if (return_type->is_reference()) {
						return ValueCategory::LValue;
					}
				}
			}
			return ValueCategory::PRValue;
		} else if constexpr (std::is_same_v<T, StaticCastNode> ||
							 std::is_same_v<T, ConstCastNode> ||
							 std::is_same_v<T, ReinterpretCastNode> ||
							 std::is_same_v<T, DynamicCastNode>) {
			const TypeSpecifierNode& target_type = inner.target_type();
			if (target_type.is_rvalue_reference()) {
				return ValueCategory::XValue;
			}
			if (target_type.is_reference()) {
				return ValueCategory::LValue;
			}
			return ValueCategory::PRValue;
		} else {
			return ValueCategory::PRValue;
		}
	},
					  expr);
}

SemanticExprInfo SemanticAnalysis::expressionSemantics(const ASTNode& node) {
	SemanticExprInfo result;
	if (!node.is<ExpressionNode>()) {
		return result;
	}
	if (const auto slot = getSlot(node); slot.has_value() && slot->expression_result_id) {
		const SemanticExprInfo* published = findUsablePublishedResult(slot->expression_result_id, SemanticExprFlags::IsResultPublished);
		if (published != nullptr) {
			return *published;
		}
	}
	result.type_id = inferExpressionType(node);
	result.source_value_category = inferExpressionValueCategory(node);
	result.value_category = result.source_value_category;
	if (const auto slot = getSlot(node); slot.has_value()) {
		result.cast_info_index = slot->cast_info_index;
	}
	return result;
}

std::optional<SemanticAddressability> SemanticAnalysis::expressionAddressability(const ASTNode& node) const {
	if (!node.is<ExpressionNode>()) {
		return std::nullopt;
	}
	if (const auto slot = getSlot(node); slot.has_value() && slot->expression_result_id) {
		const SemanticExprInfo* published = findUsablePublishedResult(slot->expression_result_id, SemanticExprFlags::IsAddressabilityPublished);
		if (published != nullptr && published->addressability.kind != SemanticAddressability::Kind::None) {
			return published->addressability;
		}
	}
	return std::nullopt;
}

std::optional<SemanticAddressability> SemanticAnalysis::expressionAddressability(const QualifiedIdentifierNode* node) const {
	if (node == nullptr) {
		return std::nullopt;
	}
	const auto resolved = getResolvedQualifiedIdentifier(node);
	if (!resolved.has_value() || !resolved->addressability_result_id) {
		return std::nullopt;
	}
	const SemanticExprInfo* published = findUsablePublishedResult(resolved->addressability_result_id, SemanticExprFlags::IsAddressabilityPublished);
	if (published != nullptr && published->addressability.kind != SemanticAddressability::Kind::None &&
		published->addressability.storage_name.isValid()) {
		return published->addressability;
	}
	return std::nullopt;
}

ValueCategory SemanticAnalysis::expressionSourceValueCategory(const ASTNode& node) {
	if (!node.is<ExpressionNode>()) {
		return inferExpressionValueCategory(node);
	}
	if (const auto slot = getSlot(node); slot.has_value() && slot->expression_result_id) {
		const SemanticExprInfo* published = findUsablePublishedResult(slot->expression_result_id, SemanticExprFlags::IsResultPublished);
		if (published != nullptr) {
			return published->source_value_category;
		}
	}
	return inferExpressionValueCategory(node);
}

const FunctionDeclarationNode* SemanticAnalysis::getResolvedOpCall(const void* key) const {
	const ResolvedFunctionQueryResult query = getResolvedOpCallQuery(key);
	return query.hasValue() ? query.function : nullptr;
}

ResolvedFunctionQueryResult SemanticAnalysis::getResolvedOpCallQuery(const void* key) const {
	if (auto it = op_call_table_.find(key); it != op_call_table_.end()) {
		return {ResolvedFunctionQueryResult::State::Available, it->second};
	}
	if (analyzed_op_call_queries_.count(key) > 0) {
		return {ResolvedFunctionQueryResult::State::AnalyzedAbsent, nullptr};
	}
	return {ResolvedFunctionQueryResult::State::NotYetAnalyzed, nullptr};
}

const SemanticAnalysis::StructuredBindingPlan* SemanticAnalysis::getStructuredBindingPlan(const StructuredBindingNode* key) const {
	auto it = structured_binding_plans_.find(key);
	return it != structured_binding_plans_.end() ? &it->second : nullptr;
}

ResolvedFunctionQueryResult SemanticAnalysis::getResolvedOpCallQuery(const CallExprNode* key) const {
	return getResolvedOpCallQuery(static_cast<const void*>(key));
}

const FunctionDeclarationNode* SemanticAnalysis::getResolvedOpCall(const CallExprNode* key) const {
	return getResolvedOpCall(static_cast<const void*>(key));
}

void SemanticAnalysis::ensureCallableOperatorResolved(const CallExprNode& call_node) {
	if (getResolvedOpCallQuery(&call_node).state == ResolvedFunctionQueryResult::State::NotYetAnalyzed) {
		tryResolveCallableOperator(call_node);
	}
}

const SemanticAnalysis::ResolvedUnaryOperatorCall* SemanticAnalysis::getResolvedUnaryDereferenceOperator(
	const UnaryOperatorNode* key) const {
	auto it = op_unary_deref_table_.find(key);
	return it != op_unary_deref_table_.end() ? &it->second : nullptr;
}

const SemanticAnalysis::ResolvedUnaryOperatorCall*
SemanticAnalysis::getResolvedUnaryAddressOfOperator(const UnaryOperatorNode* key) const {
	auto it = op_unary_address_table_.find(key);
	return it != op_unary_address_table_.end() ? &it->second : nullptr;
}

void SemanticAnalysis::ensureUnaryAddressOfOperatorResolved(const UnaryOperatorNode& unary_node) {
	if (analyzed_op_unary_address_queries_.count(&unary_node) == 0) {
		tryResolveUnaryAddressOfOperator(unary_node);
	}
}

void SemanticAnalysis::ensureUnaryArithmeticOperatorResolved(const UnaryOperatorNode& unary_node) {
	if (unary_node.has_arithmetic_operator_resolution()) {
		checkUnaryArithmeticOperator(unary_node);
		return;
	}
	const CanonicalTypeId operand_id = inferExpressionType(unary_node.get_operand());
	if (!operand_id) {
		return;
	}
	const CanonicalTypeDesc& operand = type_context_.get(operand_id);
	if ((operand.category() != TypeCategory::Struct && operand.category() != TypeCategory::Enum) ||
		!operand.pointer_levels.empty() || !operand.array_dimensions.empty()) {
		unary_node.set_resolved_arithmetic_operator(nullptr, false);
		return;
	}
	const auto operand_type = getOverloadResolutionArgType(unary_node.get_operand());
	if (!operand_type.has_value()) {
		return;
	}
	const OverloadableOperator kind = unary_node.op() == "+" ? OverloadableOperator::Plus :
		(unary_node.op() == "-" ? OverloadableOperator::Minus : OverloadableOperator::BitwiseNot);
	const OperatorOverloadResult selected = findUnaryOperatorOverloadWithFreeFunction(*operand_type, kind, symbols_);
	if (selected.is_ambiguous) {
		throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::AmbiguousOperatorOverload, DiagnosticSeverity::Error,
			SourceLocation::fromToken(unary_node.get_token()), "Ambiguous unary arithmetic operator", {});
	}
	if (!selected.has_match) {
		// A class queried during parsing may not have published its completed
		// base graph yet. Do not freeze an unavailable lookup as a builtin.
		return;
	}
	const FunctionDeclarationNode* function = selected.free_function_overload;
	if (!selected.is_free_function) {
		if (selected.member_overload == nullptr || !selected.member_overload->function_decl.is<FunctionDeclarationNode>()) {
			throw InternalError("Selected unary arithmetic operator lacks its member declaration");
		}
		markResolvedOperatorOverloadOdrUsed(*selected.member_overload);
		function = &selected.member_overload->function_decl.as<FunctionDeclarationNode>();
	}
	if (function == nullptr) {
		throw InternalError("Selected unary arithmetic operator lacks its function declaration");
	}
	if (selected.is_free_function) {
		ChunkedVector<ASTNode> arguments;
		arguments.push_back(unary_node.get_operand());
		annotateResolvedCallArgConversions(&unary_node, arguments, *function, " in unary arithmetic operator");
	}
	unary_node.set_resolved_arithmetic_operator(function, !selected.is_free_function);
	checkUnaryArithmeticOperator(unary_node);
	stats_.op_calls_resolved++;
}

void SemanticAnalysis::checkUnaryArithmeticOperator(const UnaryOperatorNode& unary_node) {
	if (unary_node.arithmetic_operator_is_validated()) {
		return;
	}
	const FunctionDeclarationNode* function = unary_node.resolved_arithmetic_operator();
	if (function == nullptr) {
		return;
	}
	if (function->is_deleted()) {
		throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::DeletedOperatorFunction,
			DiagnosticSeverity::Error, SourceLocation::fromToken(unary_node.get_token()),
			"Call to deleted unary operator function", {});
	}
	if (!unary_node.arithmetic_operator_is_member()) {
		unary_node.mark_arithmetic_operator_validated();
		return;
	}
	const bool restore_parser_function = current_function_stack_.empty() && isParserAttached() && parser().current_function_ != nullptr;
	if (restore_parser_function) {
		current_function_stack_.push_back(parser().current_function_);
	}
	ScopeGuard function_scope([this, restore_parser_function]() {
		if (restore_parser_function) {
			current_function_stack_.pop_back();
		}
	});
	ChunkedVector<ASTNode> arguments;
	CallExprNode selected_call = makeResolvedMemberCallExpr(unary_node.get_operand(), *function, std::move(arguments), unary_node.get_token());
	checkMemberFunctionAccess(selected_call);
	unary_node.mark_arithmetic_operator_validated();
}

ResolvedFunctionQueryResult SemanticAnalysis::getResolvedOpSubscriptQuery(const ArraySubscriptNode* key) const {
	if (auto it = op_subscript_table_.find(key); it != op_subscript_table_.end()) {
		return {ResolvedFunctionQueryResult::State::Available, it->second};
	}
	if (analyzed_op_subscript_queries_.count(key) > 0) {
		return {ResolvedFunctionQueryResult::State::AnalyzedAbsent, nullptr};
	}
	return {ResolvedFunctionQueryResult::State::NotYetAnalyzed, nullptr};
}

const FunctionDeclarationNode* SemanticAnalysis::getResolvedDirectCall(const void* key) const {
	const ResolvedFunctionQueryResult query = getResolvedDirectCallQuery(key);
	return query.hasValue() ? query.function : nullptr;
}

ResolvedFunctionQueryResult SemanticAnalysis::getResolvedDirectCallQuery(const void* key) const {
	if (auto it = resolved_direct_call_table_.find(key); it != resolved_direct_call_table_.end()) {
		return {ResolvedFunctionQueryResult::State::Available, it->second};
	}
	if (analyzed_direct_call_queries_.count(key) > 0) {
		return {ResolvedFunctionQueryResult::State::AnalyzedAbsent, nullptr};
	}
	return {ResolvedFunctionQueryResult::State::NotYetAnalyzed, nullptr};
}

const FunctionDeclarationNode* SemanticAnalysis::getResolvedDirectCall(const CallExprNode* key) const {
	return getResolvedDirectCall(static_cast<const void*>(key));
}

ResolvedFunctionQueryResult SemanticAnalysis::getResolvedDirectCallQuery(const CallExprNode* key) const {
	return getResolvedDirectCallQuery(static_cast<const void*>(key));
}

std::optional<SemanticAnalysis::ResolvedIdentifierMemberInfo> SemanticAnalysis::getResolvedIdentifierMember(const IdentifierNode* key) const {
	auto it = resolved_identifier_member_table_.find(key);
	if (it == resolved_identifier_member_table_.end()) {
		return std::nullopt;
	}
	return it->second;
}

std::optional<SemanticAnalysis::ResolvedQualifiedIdentifierInfo> SemanticAnalysis::getResolvedQualifiedIdentifier(const QualifiedIdentifierNode* key) const {
	auto it = resolved_qualified_identifier_table_.find(key);
	if (it == resolved_qualified_identifier_table_.end()) {
		return std::nullopt;
	}
	return it->second;
}

bool SemanticAnalysis::resolveOrGetMemberAccess(const MemberAccessNode& key,
												const StructTypeInfo*& out_struct_info,
												const StructMember*& out_member) {
	ResolvedMemberAccessQueryResult query = getResolvedMemberAccessQuery(&key);
	if (query.hasValue()) {
		out_struct_info = query.owner_struct_info;
		out_member = query.member;
		return true;
	}
	if (query.state == ResolvedMemberAccessQueryResult::State::AnalyzedAbsent) {
		return false;
	}

	const void* cache_key = static_cast<const void*>(&key);
	analyzed_member_access_queries_.insert(cache_key);
	journalPointerCacheWrite(cache_key);
	ResolvedMemberAccessInfo member_info;
	if (!tryResolveMemberAccessInfo(key, member_info)) {
		resolved_member_access_table_.erase(cache_key);
		journalPointerCacheWrite(cache_key);
		return false;
	}
	resolved_member_access_table_[cache_key] = member_info;
	journalPointerCacheWrite(cache_key);

	query = getResolvedMemberAccessQuery(&key);
	if (!query.hasValue()) {
		throw InternalError("Resolved member-access cache entry did not yield an available query result");
	}

	out_struct_info = query.owner_struct_info;
	out_member = query.member;
	return true;
}

ResolvedMemberAccessQueryResult SemanticAnalysis::getResolvedMemberAccessQuery(const MemberAccessNode* key) const {
	if (key == nullptr) {
		return {ResolvedMemberAccessQueryResult::State::NotYetAnalyzed, nullptr, nullptr};
	}

	const void* cache_key = static_cast<const void*>(key);
	if (auto it = resolved_member_access_table_.find(cache_key); it != resolved_member_access_table_.end()) {
		const TypeInfo* owner_type_info = tryGetTypeInfo(it->second.owner_type_index);
		const StructTypeInfo* owner_struct_info = owner_type_info ? owner_type_info->getStructInfo() : nullptr;
		if (!owner_struct_info) {
			throw InternalError("Resolved member access owner type no longer names a struct");
		}
		if (it->second.member_index >= owner_struct_info->members.size()) {
			throw InternalError("Resolved member access index out of bounds");
		}
		return {
			ResolvedMemberAccessQueryResult::State::Available,
			owner_struct_info,
			&owner_struct_info->members[it->second.member_index]};
	}

	if (analyzed_member_access_queries_.count(cache_key) > 0) {
		return {ResolvedMemberAccessQueryResult::State::AnalyzedAbsent, nullptr, nullptr};
	}
	return {ResolvedMemberAccessQueryResult::State::NotYetAnalyzed, nullptr, nullptr};
}

ResolvedMemberAccessQueryResult SemanticAnalysis::getResolvedMemberAccessQuery(const MemberAccessNode& key) const {
	return getResolvedMemberAccessQuery(&key);
}

const SemanticAnalysis::MemberContext* SemanticAnalysis::getCurrentMemberContext() const {
	if (member_context_stack_.empty()) {
		return nullptr;
	}

	return &member_context_stack_.back();
}

TypeIndex SemanticAnalysis::getCurrentAccessingTypeIndex() const {
	if (!private_access_context_stack_.empty()) {
		if (private_access_context_stack_.back().is_valid()) {
			return private_access_context_stack_.back();
		}
		if (!current_function_stack_.empty()) {
			const TypeIndex function_owner =
				current_function_stack_.back()->access_owner_type_index();
			if (function_owner.is_valid()) {
				return function_owner;
			}
			if (current_function_stack_.back()->is_member_function() &&
				isParserAttached() &&
				!parser().member_function_context_stack_.empty()) {
				return parser().member_function_context_stack_.back().struct_type_index;
			}
		}
		return TypeIndex{};
	}
	if (!current_function_stack_.empty()) {
		const FunctionDeclarationNode* current_function =
			current_function_stack_.back();
		const TypeIndex function_owner =
			current_function->access_owner_type_index();
		if (function_owner.is_valid()) {
			return function_owner;
		}
		if (!current_function->is_member_function()) {
			return TypeIndex{};
		}
		if (isParserAttached() &&
			!parser().member_function_context_stack_.empty()) {
			return parser().member_function_context_stack_.back().struct_type_index;
		}
		return TypeIndex{};
	}
	if (isParserAttached() && !parser().member_function_context_stack_.empty()) {
		return parser().member_function_context_stack_.back().struct_type_index;
	}
	return TypeIndex{};
}

bool SemanticAnalysis::sameFunctionDeclarationEntity(
	const FunctionDeclarationNode& lhs,
	const FunctionDeclarationNode& rhs) const {
	if (&lhs == &rhs) {
		return true;
	}
	if (lhs.is_template_pattern() || rhs.is_template_pattern() ||
		lhs.namespace_handle() != rhs.namespace_handle() ||
		lhs.linkage() != rhs.linkage() ||
		lhs.decl_node().identifier_token().handle() !=
			rhs.decl_node().identifier_token().handle() ||
		lhs.parameter_nodes().size() != rhs.parameter_nodes().size() ||
		lhs.is_variadic() != rhs.is_variadic() || lhs.is_static() != rhs.is_static() ||
		lhs.is_const_member_function() != rhs.is_const_member_function() ||
		lhs.is_volatile_member_function() != rhs.is_volatile_member_function() ||
		lhs.function_reference_qualifier() != rhs.function_reference_qualifier()) {
		return false;
	}

	const std::span<const ASTNode> lhs_parameters = lhs.parameter_nodes();
	const std::span<const ASTNode> rhs_parameters = rhs.parameter_nodes();
	for (size_t index = 0; index < lhs_parameters.size(); ++index) {
		if (!lhs_parameters[index].is<DeclarationNode>() ||
			!rhs_parameters[index].is<DeclarationNode>() ||
			!SymbolTableDetail::functionDeclaratorTypesCompatible(
				lhs_parameters[index].as<DeclarationNode>()
					.type_specifier_node(),
				rhs_parameters[index].as<DeclarationNode>()
					.type_specifier_node())) {
			return false;
		}
	}
	return true;
}

// Resolve through the friend primary, including forward declarations replaced
// by their definitions. The global registry only stores compatibility entries.
static std::optional<TypeId> friendClassInstantiationIdentity(const FriendDeclarationNode& declaration) {
	const TemplateDeclId primary = declaration.class_template_decl_id();
	if (!primary) {
		return std::nullopt;
	}
	auto& declarations = requireFrontendContext().templateDecls();
	const auto pattern = declarations.primaryClassTemplatePattern(primary);
	const auto owner = declarations.primaryClassTemplateOwner(primary);
	if (!pattern || !pattern->is<TemplateClassDeclarationNode>() || !owner || isTemplateOwnedOwnerId(*owner)) {
		return std::nullopt;
	}
	const auto arguments = declaration.class_template_arguments();
	std::vector<TemplateTypeArg> converted(arguments.begin(), arguments.end());
	return tryClassInstantiationIdentity(&pattern->as<TemplateClassDeclarationNode>(), converted, false);
}

bool SemanticAnalysis::hasFriendClassAccess(
	const StructTypeInfo& member_owner,
	TypeIndex accessing_type_index) const {
	if (!accessing_type_index.is_valid() || member_owner.declaration_node == nullptr) {
		return false;
	}

	const TypeInfo* accessing_type_info = tryGetTypeInfo(accessing_type_index);
	const StructTypeInfo* accessing_struct = accessing_type_info
		? accessing_type_info->getStructInfo()
		: nullptr;
	if (accessing_struct == nullptr || accessing_struct->declaration_node == nullptr) {
		return false;
	}
	const StructDeclarationNode* accessing_pattern =
		accessing_struct->declaration_node->injected_class_pattern_declaration();
	const StructDeclarationNode* accessing_template = accessing_pattern != nullptr
		? accessing_pattern
		: accessing_struct->declaration_node;

	for (const ASTNode& friend_node : member_owner.declaration_node->friend_declarations()) {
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
			friend_declaration.class_type_index() == accessing_type_index) {
			return true;
		}
		if (friend_declaration.kind() == FriendKind::Class &&
			!friend_declaration.class_template_arguments().empty() &&
			(friend_declaration.class_template_decl_id() ||
			 friend_declaration.class_declaration() != nullptr)) {
			// A template pattern cannot decide whether a specialization-specific
			// friend declaration applies. Defer this check until the concrete
			// specialization is instantiated and re-checked; concrete classes still
			// require exact friend identity below, so a defer here never grants
			// access to a non-friend specialization.
			if (access_check_in_template_pattern_ &&
				friend_declaration.class_template_decl_id() &&
				((accessing_template->has_template_decl_id() &&
				  accessing_template->template_decl_id() ==
					  friend_declaration.class_template_decl_id()) ||
				 gTemplateRegistry.isClassTemplatePatternInFamily(
					 accessing_template,
					 friend_declaration.class_template_decl_id()))) {
				return true;
			}
			if (const auto identity = friendClassInstantiationIdentity(friend_declaration)) {
				const ClassInstantiationCache cache{identity, {}};
				if (cache.matches(*accessing_type_info)) {
					return true;
				}
				continue;
			}
			const StructDeclarationNode* friend_specialization = nullptr;
			if (friend_declaration.class_template_decl_id()) {
				friend_specialization =
					gTemplateRegistry.findClassTemplateInstantiationDeclaration(
						friend_declaration.class_template_decl_id(),
						friend_declaration.class_template_arguments());
			}
			if (friend_specialization == nullptr &&
				friend_declaration.class_declaration() != nullptr) {
				friend_specialization =
					gTemplateRegistry.findClassTemplateInstantiationDeclaration(
						friend_declaration.class_declaration(),
						friend_declaration.class_template_arguments());
			}
			if (friend_specialization == accessing_struct->declaration_node) {
				return true;
			}
		}
		if (friend_declaration.kind() == FriendKind::TemplateClass &&
			friend_declaration.class_template_arguments().empty() &&
			friend_declaration.class_template_decl_id()) {
			const bool same_template_decl_id =
				accessing_template->has_template_decl_id() &&
				accessing_template->template_decl_id() ==
					friend_declaration.class_template_decl_id();
			const bool is_pattern_in_family =
				gTemplateRegistry.isClassTemplatePatternInFamily(
					accessing_template,
					friend_declaration.class_template_decl_id());
			if (same_template_decl_id || is_pattern_in_family) {
				return true;
			}
		}
		if (friend_declaration.kind() == FriendKind::TemplateClass &&
			friend_declaration.class_template_arguments().empty() &&
			friend_declaration.class_declaration() != nullptr &&
			(friend_declaration.class_declaration() == accessing_struct->declaration_node ||
				friend_declaration.class_declaration() == accessing_pattern)) {
			return true;
		}
		if (friend_declaration.kind() == FriendKind::Class &&
			friend_declaration.class_template_arguments().empty() &&
			friend_declaration.class_declaration() == accessing_struct->declaration_node) {
			return true;
		}
	}

	return false;
}

bool SemanticAnalysis::hasCurrentFunctionFriendAccess(
	const StructTypeInfo& member_owner) const {
	if (member_owner.declaration_node == nullptr || current_function_stack_.empty()) {
		return false;
	}
	const FunctionDeclarationNode* current_function = current_function_stack_.back();
	if (current_function == nullptr) {
		return false;
	}
	for (const ASTNode& friend_node : member_owner.declaration_node->friend_declarations()) {
		if (!friend_node.is<FriendDeclarationNode>()) {
			continue;
		}
		const FriendDeclarationNode& friend_declaration =
			friend_node.as<FriendDeclarationNode>();
		if (friend_declaration.kind() != FriendKind::Function ||
			!friend_declaration.function_declaration().has_value()) {
			continue;
		}
		const FunctionDeclarationNode* friend_function =
			get_function_decl_node(friend_declaration.function_declaration());
		if (friend_function != nullptr &&
			sameFunctionDeclarationEntity(*friend_function, *current_function)) {
			return true;
		}
	}
	return false;
}

bool SemanticAnalysis::isDerivedFrom(
	TypeIndex derived_type_index,
	TypeIndex base_type_index,
	bool require_accessible_path) const {
	if (!derived_type_index.is_valid() || !base_type_index.is_valid()) {
		return false;
	}
	if (derived_type_index == base_type_index) {
		return true;
	}

	std::vector<std::pair<TypeIndex, bool>> pending;
	TypeIndexSet visited;
	pending.emplace_back(derived_type_index, true);
	while (!pending.empty()) {
		const auto [current_type_index, is_first_base] = pending.back();
		pending.pop_back();
		if (!visited.insert(current_type_index)) {
			continue;
		}
		const StructTypeInfo* current_struct = tryGetStructTypeInfo(current_type_index);
		if (current_struct == nullptr) {
			throw InternalError("A class in an access-control base path has no struct metadata");
		}
		for (const BaseClassSpecifier& base : current_struct->base_classes) {
			if (!base.type_index.is_valid()) {
				throw InternalError("A class in an access-control base path has no type identity");
			}
			const bool base_is_accessible =
				!require_accessible_path ||
				is_first_base ||
				(base.access != AccessSpecifier::Private);
			if (base.type_index == base_type_index && base_is_accessible) {
				return true;
			}
			if (base_is_accessible) {
				pending.emplace_back(base.type_index, false);
			}
		}
	}
	return false;
}

void SemanticAnalysis::checkMemberAccess(
	const StructMember& member,
	const StructTypeInfo& member_owner,
	const Token& access_token,
	TypeIndex object_type_index,
	TypeIndex pointer_member_class_type_index) const {
	checkMemberAccess(
		member.access,
		member_owner,
		access_token,
		member.name,
		false,
		object_type_index,
		pointer_member_class_type_index);
}

void SemanticAnalysis::checkMemberAccess(
	const StructStaticMember& member,
	const StructTypeInfo& member_owner,
	const Token& access_token) const {
	checkMemberAccess(
		member.access,
		member_owner,
		access_token,
		member.name,
		true,
		TypeIndex{},
		TypeIndex{});
}

void SemanticAnalysis::checkMemberAccess(
	AccessSpecifier access,
	const StructTypeInfo& member_owner,
	const Token& access_token,
	StringHandle member_name,
	bool is_static,
	TypeIndex object_type_index,
	TypeIndex pointer_member_class_type_index) const {
	if (access == AccessSpecifier::Public || context_.isAccessControlDisabled()) {
		return;
	}

	const TypeIndex accessing_type_index = getCurrentAccessingTypeIndex();
	const TypeIndex owner_type_index = member_owner.own_type_index_.value_or(TypeIndex{});
	if (!owner_type_index.is_valid()) {
		throw InternalError("A non-public member owner has no semantic type identity");
	}
	if (hasCurrentFunctionFriendAccess(member_owner)) {
		return;
	}
	const StructTypeInfo* accessing_struct =
		accessing_type_index.is_valid()
			? tryGetStructTypeInfo(accessing_type_index)
			: nullptr;
	for (const StructTypeInfo* current_class = accessing_struct;
		current_class != nullptr;
		current_class = current_class->getEnclosingClass()) {
		const TypeIndex current_type_index =
			current_class->own_type_index_.value_or(TypeIndex{});
		if (!current_type_index.is_valid()) {
			throw InternalError("An access-context class has no semantic type identity");
		}
		if (hasFriendClassAccess(member_owner, current_type_index)) {
			return;
		}
		if (access == AccessSpecifier::Private &&
			current_type_index == owner_type_index) {
			return;
		}
	}

	if (access == AccessSpecifier::Protected) {
		const StructTypeInfo* access_class = nullptr;
		for (const StructTypeInfo* current_class = accessing_struct;
			current_class != nullptr;
			current_class = current_class->getEnclosingClass()) {
			const TypeIndex current_type_index =
				current_class->own_type_index_.value_or(TypeIndex{});
			if (!current_type_index.is_valid()) {
				throw InternalError("An access-context class has no semantic type identity");
			}
			if (isDerivedFrom(current_type_index, owner_type_index, true)) {
				access_class = current_class;
				break;
			}
		}
		if (access_class != nullptr) {
			const TypeIndex access_class_type_index =
				access_class->own_type_index_.value_or(TypeIndex{});
			const TypeIndex required_object_type_index =
				pointer_member_class_type_index.is_valid()
					? pointer_member_class_type_index
					: object_type_index;
			const bool has_valid_protected_object =
				is_static ||
				(required_object_type_index.is_valid() &&
				 isDerivedFrom(
					required_object_type_index,
					access_class_type_index,
					false));
			if (has_valid_protected_object) {
				return;
			}
		}
	}

	const std::string_view access_name = access == AccessSpecifier::Private
		? "private"sv
		: "protected"sv;
	const std::string message =
		"Cannot access " + std::string(access_name) + " member '" +
		std::string(member_name.view()) +
		"' of '" + std::string(member_owner.getName().view()) + "'";
	throw makeStructuredCompileError(
		context_.diagnostics(),
		DiagnosticId::AccessControlViolation,
		DiagnosticSeverity::Error,
		SourceLocation::fromToken(access_token),
		message,
		{});
}

void SemanticAnalysis::checkMemberFunctionAccess(
	const CallExprNode& call) {
	const FunctionDeclarationNode* requested_function =
		call.callee().function_declaration_or_null();
	if (requested_function == nullptr ||
		context_.isAccessControlDisabled()) {
		return;
	}
	if (!requested_function->is_member_function() &&
		!requested_function->access_owner_type_index().is_valid()) {
		// A resolved free, indirect, or callable-object invocation has no class
		// member owner to apply access policy to. Member-function-template
		// instantiations are not flagged as member functions but do carry the
		// owning class identity stamped on their pattern.
		return;
	}
	std::vector<const StructTypeInfo*> pending;
	if (call.has_receiver()) {
		const TypeInfo* receiver_type_info =
			tryResolveStructOwnerTypeInfoForExpression(call.receiver());
		const StructTypeInfo* receiver_struct = receiver_type_info != nullptr
			? receiver_type_info->getStructInfo()
			: nullptr;
		if (receiver_struct != nullptr) {
			pending.push_back(receiver_struct);
		}
	}
	if (requested_function->access_owner_type_index().is_valid()) {
		if (const StructTypeInfo* declared_owner =
				tryGetStructTypeInfo(requested_function->access_owner_type_index())) {
			pending.push_back(declared_owner);
		}
	}
	if (pending.empty()) {
		// A call through a pointer-to-member function has no named member owner
		// at the call site. Its access was checked when the member address was
		// formed; a free function calling that pointer has no class access scope.
		const bool calls_through_member_pointer =
			call.has_receiver() && call.receiver().is<ExpressionNode>() &&
			std::holds_alternative<PointerToMemberAccessNode>(
				call.receiver().as<ExpressionNode>());
		if (calls_through_member_pointer ||
			(!call.has_receiver() && !requested_function->is_static() &&
			 !getCurrentAccessingTypeIndex().is_valid())) {
			return;
		}
		throw InternalError("Resolved member function access has no semantic owner class");
	}
	StructInfoSet visited;
	const StringHandle requested_name =
		requested_function->decl_node().identifier_token().handle();
	const std::string_view requested_base_name =
		simpleBaseName(StringTable::getStringView(requested_name));
	while (!pending.empty()) {
		const StructTypeInfo* current_struct = pending.back();
		pending.pop_back();
		if (current_struct == nullptr || !visited.insert(current_struct)) {
			continue;
		}
		for (const StructMemberFunction& member_function :
			current_struct->member_functions) {
			const FunctionDeclarationNode* candidate_function =
				get_function_decl_node(member_function.function_decl);
			if (candidate_function == nullptr) {
				continue;
			}
			// Exact declaration identity first. A resolved template instantiation
			// is a distinct node carrying the compiler's `$hash` suffix, so fall
			// back to matching the declaring entry by base name, parameter count,
			// and staticness. Instantiation never changes the access specifier, so
			// this recovers the pattern's access without a name-based type lookup.
			const bool same_entity = sameFunctionDeclarationEntity(
				*candidate_function,
				*requested_function);
			const bool same_template_specialization =
				!same_entity &&
				member_function.getName() != requested_name &&
				candidate_function->is_static() ==
					requested_function->is_static() &&
				candidate_function->parameter_nodes().size() ==
					requested_function->parameter_nodes().size() &&
				simpleBaseName(
					StringTable::getStringView(member_function.getName())) ==
					requested_base_name;
			if (!same_entity && !same_template_specialization) {
				continue;
			}
			TypeIndex object_type_index{};
			if (!requested_function->is_static()) {
				if (call.has_receiver()) {
					const TypeInfo* receiver_type_info =
						tryResolveStructOwnerTypeInfoForExpression(call.receiver());
					const StructTypeInfo* receiver_struct = receiver_type_info != nullptr
						? receiver_type_info->getStructInfo()
						: nullptr;
					if (receiver_struct == nullptr ||
						!receiver_struct->own_type_index_.has_value()) {
						throw InternalError("Resolved member call has no semantic receiver class identity");
					}
					object_type_index = *receiver_struct->own_type_index_;
				} else {
					object_type_index = getCurrentAccessingTypeIndex();
				}
			}
			checkMemberAccess(
				member_function.access,
				*current_struct,
				call.called_from(),
				requested_name,
				requested_function->is_static(),
				object_type_index,
				TypeIndex{});
			return;
		}
		for (const BaseClassSpecifier& base : current_struct->base_classes) {
			pending.push_back(tryGetStructTypeInfo(base.type_index));
		}
	}
}

void SemanticAnalysis::checkMemberFunctionAddressAccess(
	const ResolvedQualifiedIdentifierInfo& member_function,
	const Token& access_token) const {
	if (member_function.member_function == nullptr ||
		!member_function.member_owner_type_index.is_valid() ||
		!member_function.member_class_type_index.is_valid()) {
		throw InternalError(
			"Resolved member function address lacks semantic owner identity");
	}
	const StructTypeInfo* member_owner =
		tryGetStructTypeInfo(member_function.member_owner_type_index);
	if (member_owner == nullptr) {
		throw InternalError(
			"Resolved member function address owner has no struct metadata");
	}
	checkMemberAccess(
		member_function.member_access,
		*member_owner,
		access_token,
		member_function.member_function->decl_node().identifier_token().handle(),
		member_function.is_static_member_function,
		TypeIndex{},
		member_function.is_static_member_function
			? TypeIndex{}
			: member_function.member_class_type_index);
}

TypeId canonicalIntegralTemplateParameterType(const TemplateParameterNode& parameter) {
CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
	const std::optional<TypeId> imported = tryImportSupportedCanonical(canonical_types, parameter.type_specifier_node());
	if (!imported.has_value()) {
		return TypeId{};
	}
	const TypeId unqualified =
		canonical_types.withoutTopLevelQualifiers(*imported);
	const CanonicalTypeNode node = canonical_types.node(unqualified);
	if (node.kind != CanonicalTypeKind::Builtin) {
		return TypeId{};
	}
	switch (node.builtin) {
	case CanonicalBuiltinKind::Bool:
	case CanonicalBuiltinKind::Char:
	case CanonicalBuiltinKind::SignedChar:
	case CanonicalBuiltinKind::UnsignedChar:
	case CanonicalBuiltinKind::WChar:
	case CanonicalBuiltinKind::Char8:
	case CanonicalBuiltinKind::Char16:
	case CanonicalBuiltinKind::Char32:
	case CanonicalBuiltinKind::Short:
	case CanonicalBuiltinKind::UnsignedShort:
	case CanonicalBuiltinKind::Int:
	case CanonicalBuiltinKind::UnsignedInt:
	case CanonicalBuiltinKind::Long:
	case CanonicalBuiltinKind::UnsignedLong:
	case CanonicalBuiltinKind::LongLong:
	case CanonicalBuiltinKind::UnsignedLongLong:
		return unqualified;
	default:
		return TypeId{};
	}
}

void collectCanonicalNonTypeArgumentPatterns(
	const TypeSpecifierNode& root,
	const TemplateFunctionDeclarationNode* function_template,
	TemplateDeclId function_template_decl,
	std::vector<CanonicalTemplateNonTypeArgumentPattern>& output) {
	std::vector<const TypeSpecifierNode*> pending{&root};
	const DependentExpressionTable& expressions =
		requireFrontendContext().dependentExpressions();
	while (!pending.empty()) {
		const TypeSpecifierNode& current = *pending.back();
		pending.pop_back();
		if (!current.has_template_specialization()) {
			continue;
		}
		for (size_t index = 0; index < current.specialization_arg_count(); ++index) {
			if (current.specialization_arg_is_type(index)) {
				pending.push_back(&current.specialization_arg_type(index));
				continue;
			}
			if (current.specialization_arg_is_value(index) || current.specialization_arg_is_template(index) ||
				current.specialization_arg_is_dependent_template(index)) {
				continue;
			}
			const ExprId expression = current.specialization_arg_expr(index);
			const ASTNode& expression_node = expressions.node(expression);
			CanonicalTemplateNonTypeArgumentPattern argument_pattern{
				expression,
				CanonicalTemplateNonTypeArgumentKind::Unsupported,
				TemplateDeclId{},
				0,
				TypeId{}};
			if (const NumericLiteralNode* numeric =
					tryGetNode<NumericLiteralNode>(expression_node);
				numeric != nullptr) {
				argument_pattern.kind =
					CanonicalTemplateNonTypeArgumentKind::Literal;
			} else if (const BoolLiteralNode* bool_literal =
					tryGetNode<BoolLiteralNode>(expression_node);
				bool_literal != nullptr) {
				argument_pattern.kind =
					CanonicalTemplateNonTypeArgumentKind::Literal;
			} else if (function_template != nullptr) {
				StringHandle referenced_parameter_name;
				if (const TemplateParameterReferenceNode* parameter_reference =
						tryGetNode<TemplateParameterReferenceNode>(expression_node)) {
					referenced_parameter_name =
						parameter_reference->param_name();
				} else if (const IdentifierNode* identifier =
						tryGetIdentifier(expression_node);
					identifier != nullptr) {
					// Resolve the identifier in this function template's parameter
					// scope, then retain only declaration identity below.
					referenced_parameter_name = identifier->nameHandle();
				}
				if (referenced_parameter_name.isValid()) {
					const TemplateParameterVector& parameters =
						function_template->template_parameters();
					for (size_t parameter_index = 0;
						 parameter_index < parameters.size();
						 ++parameter_index) {
						const TemplateParameterNode& parameter =
							parameters[parameter_index];
						if (parameter.nameHandle() !=
							referenced_parameter_name) {
							continue;
						}
						if (parameter.kind() == TemplateParameterKind::NonType &&
							!parameter.is_variadic()) {
							const TypeId parameter_type =
								canonicalIntegralTemplateParameterType(parameter);
							if (parameter_type) {
								argument_pattern.kind =
									CanonicalTemplateNonTypeArgumentKind::TemplateParameter;
								argument_pattern.parameter_decl =
									function_template_decl;
								argument_pattern.parameter_index =
									static_cast<uint32_t>(parameter_index);
								argument_pattern.parameter_type = parameter_type;
							}
						} else {
							argument_pattern.kind =
								CanonicalTemplateNonTypeArgumentKind::Unsupported;
						}
						break;
					}
				}
			}
			const auto existing = std::ranges::find_if(
				output,
				[expression](const CanonicalTemplateNonTypeArgumentPattern& existing) {
					return existing.expression == expression;
				});
			if (existing == output.end()) {
				output.push_back(argument_pattern);
			} else if (
				existing->kind != argument_pattern.kind ||
				existing->parameter_decl != argument_pattern.parameter_decl ||
				existing->parameter_index != argument_pattern.parameter_index ||
				existing->parameter_type != argument_pattern.parameter_type) {
				existing->kind = CanonicalTemplateNonTypeArgumentKind::Unsupported;
				existing->parameter_decl = TemplateDeclId{};
				existing->parameter_index = 0;
				existing->parameter_type = TypeId{};
			}
		}
	}
}

std::optional<CanonicalFunctionTemplateTypePattern> importCanonicalFunctionTemplateTypePattern(
	const FunctionDeclarationNode& function_decl,
	const TemplateFunctionDeclarationNode& function_template,
	TemplateDeclId function_template_decl,
	std::optional<uint32_t> template_parameter_pack_index) {
CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
	if (template_parameter_pack_index.has_value() &&
		function_decl.is_variadic()) {
		return std::nullopt;
	}
	TypeSpecifierNode return_type =
		function_decl.decl_node().type_specifier_node();
	std::vector<CanonicalTemplateNonTypeArgumentPattern>
		non_type_arguments;
	collectCanonicalNonTypeArgumentPatterns(
		return_type,
		&function_template,
		function_template_decl,
		non_type_arguments);
	tryBindPublishedTypeEntity(return_type);
	const std::optional<TypeId> return_import = tryImportSupportedCanonical(canonical_types, return_type);
	if (!return_import.has_value()) {
		return std::nullopt;
	}
	std::vector<TypeId> parameter_types;
	parameter_types.reserve(function_decl.parameter_nodes().size());
	std::optional<size_t> function_parameter_pack_position;
	bool saw_function_parameter_pack = false;
	for (const ASTNode& parameter_node : function_decl.parameter_nodes()) {
		if (!parameter_node.is<DeclarationNode>()) {
			continue;
		}
		const DeclarationNode& parameter_decl =
			parameter_node.as<DeclarationNode>();
		if (saw_function_parameter_pack) {
			return std::nullopt;
		}
		TypeSpecifierNode parameter_type = parameter_decl.type_specifier_node();
		collectCanonicalNonTypeArgumentPatterns(
			parameter_type,
			&function_template,
			function_template_decl,
			non_type_arguments);
		if (parameter_decl.is_parameter_pack()) {
			if (!template_parameter_pack_index.has_value()) {
				return std::nullopt;
			}
			function_parameter_pack_position = parameter_types.size();
			saw_function_parameter_pack = true;
			parameter_type.set_pack_expansion(false);
		} else if (parameter_type.is_pack_expansion()) {
			return std::nullopt;
		}
		tryBindPublishedTypeEntity(parameter_type);
		if (parameter_decl.is_parameter_pack() &&
			(!parameter_type.has_template_parameter_decl() ||
			 parameter_type.template_decl_id() != function_template_decl ||
			 parameter_type.template_parameter_index() !=
				 *template_parameter_pack_index)) {
			return std::nullopt;
		}
		const CanonicalTypeImport parameter_import = importCanonicalTypeImpl(
			canonical_types,
			parameter_type,
			CanonicalTypeImportContext::FunctionParameter);
		if (parameter_import.status != CanonicalTypeImportStatus::Supported) {
			return std::nullopt;
		}
		parameter_types.push_back(parameter_import.type);
	}
	if (function_parameter_pack_position.has_value() !=
		template_parameter_pack_index.has_value()) {
		return std::nullopt;
	}
	const TemplateParameterVector& template_parameters = function_template.template_parameters();
	for (size_t parameter_index = 0;
		 parameter_index < template_parameters.size();
		 ++parameter_index) {
		if (template_parameters[parameter_index].kind() != TemplateParameterKind::NonType || template_parameters[parameter_index].has_default()) {
			continue;
		}
		const auto deduced_parameter = std::ranges::find_if(
			non_type_arguments,
			[function_template_decl, parameter_index](
				const CanonicalTemplateNonTypeArgumentPattern& argument) {
				return argument.kind ==
						CanonicalTemplateNonTypeArgumentKind::TemplateParameter &&
					argument.parameter_decl == function_template_decl &&
					argument.parameter_index == parameter_index;
			});
		if (deduced_parameter == non_type_arguments.end()) {
			return std::nullopt;
		}
	}
	CVQualifier function_cv = CVQualifier::None;
	if (function_decl.is_const_member_function()) {
		function_cv |= CVQualifier::Const;
	}
	if (function_decl.is_volatile_member_function()) {
		function_cv |= CVQualifier::Volatile;
	}
	bool is_noexcept = function_decl.is_noexcept();
	ExprId dependent_noexcept{};
	if (function_decl.has_noexcept_expression()) {
		is_noexcept = false;
		dependent_noexcept = requireFrontendContext().dependentExpressions().intern(
			function_decl.noexcept_expression()->node());
	}
	return CanonicalFunctionTemplateTypePattern{
		canonical_types.function(
			*return_import,
			parameter_types,
			function_decl.is_variadic(),
			function_cv,
			function_decl.function_reference_qualifier(),
			is_noexcept,
			toCanonicalCallingConvention(function_decl.calling_convention()),
			toCanonicalDllLinkage(function_decl.linkage()),
			dependent_noexcept),
		function_parameter_pack_position,
		template_parameter_pack_index,
		std::move(non_type_arguments)};
}

CanonicalTemplatePartialOrdering SemanticAnalysis::compareFunctionTemplatePartialOrdering(
	const TemplateFunctionDeclarationNode& first,
	const TemplateFunctionDeclarationNode& second) {
	// Ordinary function-template overload resolution and member ranking use the
	// same partial-ordering rule. The shared helper derives the pack index from
	// each declaration before importing its canonical pattern, so a function
	// parameter pack is not reported as Unsupported here either.
	return compareMemberFunctionTemplatePartialOrdering(first, second);
}

static bool functionTemplateHasAssociatedConstraints(const TemplateFunctionDeclarationNode& function_template) {
	return function_template.has_requires_clause() ||
		std::ranges::any_of(
			function_template.template_parameters(),
			[](const TemplateParameterNode& parameter) {
				return parameter.has_concept_constraint();
			});
}

static ConstraintSatisfaction combineConstraintOutcomes(ConstraintSatisfaction lhs, ConstraintSatisfaction rhs) {
	if (lhs == ConstraintSatisfaction::Unsatisfied || rhs == ConstraintSatisfaction::Unsatisfied) {
		return ConstraintSatisfaction::Unsatisfied;
	}
	if (lhs == ConstraintSatisfaction::Unknown || rhs == ConstraintSatisfaction::Unknown) {
		return ConstraintSatisfaction::Unknown;
	}
	return ConstraintSatisfaction::Satisfied;
}

static ConstraintSatisfaction evaluateFunctionTemplateConstraintState(const TemplateFunctionDeclarationNode& function_template,
	const TemplateParameterVector& own_parameters, std::span<const TemplateParameterNode> parameters,
	const TemplateArgumentVector& template_arguments, const TemplateArgumentVector& own_arguments, Parser& parser) {
	ConstraintSatisfaction outcome = ConstraintSatisfaction::Satisfied;
	TemplateParamNameViewVector parameter_names;
	parameter_names.reserve(parameters.size());
	for (const TemplateParameterNode& parameter : parameters) {
		parameter_names.push_back(parameter.name());
	}
	if (function_template.has_requires_clause()) {
		const RequiresClauseNode& requires_clause = function_template.requires_clause()->as<RequiresClauseNode>();
		const ConstraintEvaluationResult constraint_result = evaluateConstraint(requires_clause.constraint_expr(), template_arguments, parameter_names,
			parser, parameters);
		outcome = combineConstraintOutcomes(outcome, constraint_result.satisfaction);
		if (outcome == ConstraintSatisfaction::Unsatisfied) {
			return outcome;
		}
	}
	const auto template_argument_for_name = [&](std::string_view name) -> std::optional<TemplateTypeArg> {
		const TemplateTypeArg* argument = findTemplateArgumentByName(
			std::span<const std::string_view>(parameter_names.data(), parameter_names.size()),
			std::span<const TemplateTypeArg>(template_arguments.data(), template_arguments.size()), name);
		if (argument == nullptr) {
			return std::nullopt;
		}
		return *argument;
	};
	forEachNonPackTemplateParamArgBinding(own_parameters, own_arguments,
		[&](const TemplateParameterNode& parameter, const TemplateTypeArg& argument, size_t) {
			if (!parameter.has_concept_constraint() || outcome == ConstraintSatisfaction::Unsatisfied) {
				return;
			}
			const auto concept_node = gConceptRegistry.lookupConcept(parameter.concept_constraint());
			if (!concept_node.has_value() || !concept_node->is<ConceptDeclarationNode>()) {
				outcome = ConstraintSatisfaction::Unsatisfied;
				return;
			}
			TemplateTypeArg concept_argument = argument;
			concept_argument.ref_qualifier = ReferenceQualifier::None;
			TemplateArgumentVector concept_arguments;
			concept_arguments.reserve(parameter.concept_args().size() + 1);
			concept_arguments.push_back(std::move(concept_argument));
			for (const ASTNode& concept_arg_node : parameter.concept_args()) {
				ASTNode unwrapped = concept_arg_node;
				if (unwrapped.is<ExpressionNode>()) {
					std::visit([&unwrapped](const auto& expression_node) {
						unwrapped = ASTNode(&expression_node);
					}, unwrapped.as<ExpressionNode>());
				}
				std::optional<TemplateTypeArg> mapped_argument;
				if (unwrapped.is<TypeSpecifierNode>()) {
					const TypeSpecifierNode& type = unwrapped.as<TypeSpecifierNode>();
					if (type.has_template_parameter_identity()) {
						mapped_argument = template_argument_for_name(type.template_parameter_name().view());
					}
					if (!mapped_argument.has_value() && type.has_template_parameter_decl() &&
						type.template_decl_id() == function_template.template_decl_id() && type.template_parameter_index() < own_arguments.size()) {
						mapped_argument = own_arguments[type.template_parameter_index()];
					}
					if (!mapped_argument.has_value() && !type.has_template_parameter_identity()) {
						mapped_argument = TemplateTypeArg(type);
					}
				} else if (unwrapped.is<IdentifierNode>()) {
					mapped_argument = template_argument_for_name(unwrapped.as<IdentifierNode>().name());
				} else if (unwrapped.is<TemplateParameterReferenceNode>()) {
					mapped_argument = template_argument_for_name(unwrapped.as<TemplateParameterReferenceNode>().param_name().view());
				}
				if (!mapped_argument.has_value()) {
					outcome = ConstraintSatisfaction::Unsatisfied;
					return;
				}
				concept_arguments.push_back(std::move(*mapped_argument));
			}
			const ConceptDeclarationNode& concept_declaration = concept_node->as<ConceptDeclarationNode>();
			appendDefaultConceptTemplateArguments(concept_declaration.template_params(), concept_arguments);
			if (concept_declaration.template_params().size() != concept_arguments.size()) {
				outcome = ConstraintSatisfaction::Unsatisfied;
				return;
			}
			const ConstraintEvaluationResult concept_result = evaluateConstraint(concept_declaration, concept_arguments, parser);
			outcome = combineConstraintOutcomes(outcome, concept_result.satisfaction);
		});
	return outcome;
}

bool SemanticAnalysis::functionTemplateConstraintsProven(const TemplateFunctionDeclarationNode& function_template,
	std::span<const TemplateParameterNode> parameters, const TemplateArgumentVector& arguments, const TemplateArgumentVector& own_arguments) {
	return evaluateFunctionTemplateConstraintState(function_template, function_template.template_parameters(),
		parameters, arguments, own_arguments, parser()) == ConstraintSatisfaction::Satisfied;
}

ConstraintSatisfaction SemanticAnalysis::functionTemplateConstraintState(const TemplateFunctionDeclarationNode& function_template,
	std::span<const TemplateParameterNode> parameters, const TemplateArgumentVector& arguments, const TemplateArgumentVector& own_arguments) {
	return evaluateFunctionTemplateConstraintState(function_template, function_template.template_parameters(), parameters, arguments, own_arguments, parser());
}

void SemanticAnalysis::checkMemberFunctionAddressAccessForTarget(
	const ASTNode& expression,
	CanonicalTypeId target_type_id) {
	if (!target_type_id || !expression.is<ExpressionNode>()) {
		return;
	}
	const ExpressionNode& expression_node = expression.as<ExpressionNode>();
	const auto* address_operator =
		std::get_if<UnaryOperatorNode>(&expression_node);
	if (address_operator == nullptr || address_operator->op() != "&" ||
		address_operator->is_builtin_addressof() ||
		!address_operator->get_operand().is<ExpressionNode>()) {
		return;
	}
	const ExpressionNode& operand =
		address_operator->get_operand().as<ExpressionNode>();
	const auto* qualified = std::get_if<QualifiedIdentifierNode>(&operand);
	if (qualified == nullptr) {
		return;
	}
	auto resolved = getResolvedQualifiedIdentifier(qualified);
	if (!resolved.has_value()) {
		resolved = tryResolveQualifiedIdentifier(*qualified, QualifiedDataMemberPolicy::Allow);
	}
	if (!resolved.has_value() ||
		resolved->kind != ResolvedQualifiedIdentifierInfo::Kind::MemberFunction) {
		return;
	}
	const StructTypeInfo* member_owner =
		tryGetStructTypeInfo(resolved->member_owner_type_index);
	if (member_owner == nullptr ||
		!resolved->member_class_type_index.is_valid()) {
		throw InternalError(
			"Resolved member-function overload set has no semantic owner");
	}
	const CanonicalTypeDesc& target_desc = type_context_.get(target_type_id);
	const TypeIndex resolved_target_type_index = target_desc.type_index.is_valid()
		? canonicalize_type_alias(target_desc.type_index).resolvedTypeIndex()
		: TypeIndex{};
	const ResolvedAliasTypeInfo resolved_target_alias =
		resolved_target_type_index.is_valid()
			? resolveAliasTypeInfo(resolved_target_type_index)
			: ResolvedAliasTypeInfo{};
	const CanonicalTypeImport target_import =
		tryImportCanonicalTypeDesc(target_desc);
	CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
	const bool target_is_member_function_pointer = isMemberFunctionPointerType(target_type_id) ||
		resolved_target_alias.typeEnum() == TypeCategory::MemberFunctionPointer;
	const FunctionSignature* target_signature =
		target_desc.function_signature.has_value()
			? &*target_desc.function_signature
			: resolved_target_alias.function_signature.has_value()
				? &*resolved_target_alias.function_signature
				: nullptr;
	std::vector<TypeSpecifierNode> target_function_types;
	std::vector<TypeSpecifierNode> target_parameter_types;
	if (target_signature != nullptr && target_signature->hasStructuredTypes()) {
		target_function_types.reserve(1);
		target_function_types.push_back(typeSpecifierFromFunctionType(
			target_signature->return_type()));
		target_parameter_types.reserve(
			target_signature->parameter_types().size());
		for (const FunctionType& parameter : target_signature->parameter_types()) {
			target_parameter_types.push_back(
				typeSpecifierFromFunctionType(parameter));
		}
	}
	std::vector<CanonicalTemplateNonTypeArgumentPattern>
		target_non_type_arguments;
	const auto collect_non_type_argument_patterns = [](
		const TypeSpecifierNode& root,
		const TemplateFunctionDeclarationNode* function_template,
		TemplateDeclId function_template_decl,
		std::vector<CanonicalTemplateNonTypeArgumentPattern>& output) {
		collectCanonicalNonTypeArgumentPatterns(root, function_template, function_template_decl, output);
	};

	if (!target_function_types.empty()) {
		collect_non_type_argument_patterns(
			target_function_types.front(),
			nullptr,
			TemplateDeclId{},
			target_non_type_arguments);
	}
	for (const TypeSpecifierNode& parameter_type : target_parameter_types) {
		collect_non_type_argument_patterns(
			parameter_type,
			nullptr,
			TemplateDeclId{},
			target_non_type_arguments);
	}
	TypeId target_function_type{};
	if (target_import.status == CanonicalTypeImportStatus::Supported) {
		const CanonicalTypeNode target_node = canonical_types.node(target_import.type);
		if (target_node.kind == CanonicalTypeKind::Function) {
			target_function_type = target_import.type;
		} else if (
			target_node.kind == CanonicalTypeKind::Pointer ||
			target_node.kind == CanonicalTypeKind::MemberFunctionPointer) {
			const CanonicalTypeNode function_node =
				canonical_types.node(target_node.child);
			if (function_node.kind == CanonicalTypeKind::Function) {
				target_function_type = target_node.child;
			}
		}
	}
	if (!target_function_type && target_signature != nullptr &&
		target_signature->hasStructuredTypes()) {
		const CanonicalTypeImport signature_import =
			importCanonicalFunctionSignature(
				canonical_types,
				*target_signature,
				TypeId{});
		if (signature_import.status == CanonicalTypeImportStatus::Supported &&
			canonical_types.node(signature_import.type).kind ==
				CanonicalTypeKind::Function) {
			target_function_type = signature_import.type;
		}
	}
	struct ViableTemplateAddressCandidate {
		const StructMemberFunction* member_function;
		CanonicalFunctionTemplateTypePattern function_pattern;
		TemplateDeclId template_decl;
		bool has_associated_constraints;
	};
	const auto import_function_template_type = [](
		const FunctionDeclarationNode& function_decl,
		const TemplateFunctionDeclarationNode& function_template,
		TemplateDeclId function_template_decl,
		std::optional<uint32_t> template_parameter_pack_index) {
		return importCanonicalFunctionTemplateTypePattern(
			function_decl, function_template, function_template_decl, template_parameter_pack_index);
	};

	std::vector<ViableTemplateAddressCandidate> viable_template_addresses;
	const StructMemberFunction* best_template_address = nullptr;
	bool template_address_ambiguous = false;
	bool saw_unmatched_member_template_candidate = false;
	if (target_function_type ||
		(target_signature != nullptr && target_signature->hasStructuredTypes())) {
		for (const StructMemberFunction& candidate : member_owner->member_functions) {
			if (candidate.getName() != qualified->nameHandle() ||
				!candidate.function_decl.is<TemplateFunctionDeclarationNode>()) {
				continue;
			}
			const TemplateFunctionDeclarationNode& function_template =
				candidate.function_decl.as<TemplateFunctionDeclarationNode>();
			if (!function_template.has_template_decl_id()) {
				continue;
			}
			std::optional<uint32_t> template_parameter_pack_index;
			bool unsupported_template_parameter = false;
			bool saw_non_type_template_parameter = false;
			for (size_t parameter_index = 0;
				 parameter_index < function_template.template_parameters().size();
				 ++parameter_index) {
				const TemplateParameterNode& parameter =
					function_template.template_parameters()[parameter_index];
				if (parameter.kind() == TemplateParameterKind::NonType) {
					saw_non_type_template_parameter = true;
				}
				if (parameter.kind() == TemplateParameterKind::Type &&
					parameter.is_variadic()) {
					if (template_parameter_pack_index.has_value()) {
						unsupported_template_parameter = true;
						break;
					}
					template_parameter_pack_index =
						static_cast<uint32_t>(parameter_index);
				} else if (
					parameter.kind() == TemplateParameterKind::NonType &&
					parameter.is_variadic()) {
					unsupported_template_parameter = true;
					break;
				} else if (
					parameter.kind() != TemplateParameterKind::Type &&
					parameter.kind() != TemplateParameterKind::NonType) {
					unsupported_template_parameter = true;
					break;
				}
			}
			if (template_parameter_pack_index.has_value() &&
				saw_non_type_template_parameter) {
				unsupported_template_parameter = true;
			}
			if (unsupported_template_parameter) {
				continue;
			}
			const FunctionDeclarationNode& function_decl =
				function_template.function_decl_node();
			if (function_decl.is_static() == target_is_member_function_pointer) {
				continue;
			}
			const std::optional<CanonicalFunctionTemplateTypePattern>
				candidate_pattern = import_function_template_type(
					function_decl,
					function_template,
					function_template.template_decl_id(),
					template_parameter_pack_index);
			if (!candidate_pattern.has_value()) {
				continue;
			}
			if (!candidate_pattern->function_type ||
				canonical_types.node(candidate_pattern->function_type).kind !=
					CanonicalTypeKind::Function) {
				continue;
			}
			const bool has_direct_non_type_template_parameter =
				std::ranges::any_of(
					candidate_pattern->non_type_arguments,
					[](const CanonicalTemplateNonTypeArgumentPattern& argument) {
						return argument.kind ==
							CanonicalTemplateNonTypeArgumentKind::TemplateParameter;
					});
			const CanonicalTemplateTypeDeduction target_deduction =
				target_function_type && !has_direct_non_type_template_parameter
					? deduceCanonicalFunctionTemplateType(
						canonical_types,
						*candidate_pattern,
						CanonicalFunctionTemplateTypePattern{
							target_function_type,
							std::nullopt,
							std::nullopt,
							target_non_type_arguments},
						function_template.template_decl_id())
					: CanonicalTemplateTypeDeduction{};
			bool target_match = target_deduction.status ==
				CanonicalTemplateDeductionStatus::Match;
			if (!target_match &&
				!candidate_pattern->function_parameter_pack_position.has_value() &&
				target_signature != nullptr &&
				target_signature->hasStructuredTypes()) {
				const TypeId target_return_type_id = target_function_type
					? canonical_types.node(target_function_type).child
					: TypeId{};
				bool return_type_deduced = false;
				target_match = parser().tryDeduceFunctionTemplateAddressArguments(
					function_template,
					std::span<const TypeSpecifierNode>(
						target_parameter_types.data(),
					target_parameter_types.size()),
					target_function_types.front(),
					target_return_type_id,
					return_type_deduced).has_value();
			}
			if (!target_match) {
				saw_unmatched_member_template_candidate = true;
				continue;
			}
			const bool candidate_has_associated_constraints =
				functionTemplateHasAssociatedConstraints(function_template);
			if (candidate_has_associated_constraints) {
				if (std::ranges::any_of(
						function_template.template_parameters(),
						[](const TemplateParameterNode& parameter) {
							return parameter.is_variadic();
						}) ||
					target_signature == nullptr ||
					!target_signature->hasStructuredTypes() ||
					target_function_types.empty()) {
					continue;
				}
				const TypeId target_return_type_id = target_function_type
					? canonical_types.node(target_function_type).child
					: TypeId{};
				bool return_type_deduced = false;
				const std::optional<TemplateArgumentVector> template_arguments =
					parser().tryDeduceFunctionTemplateAddressArguments(
						function_template,
						std::span<const TypeSpecifierNode>(
							target_parameter_types.data(),
							target_parameter_types.size()),
						target_function_types.front(),
						target_return_type_id,
						return_type_deduced);
				if (!template_arguments.has_value() ||
					!functionTemplateConstraintsProven(
						function_template,
						std::span<const TemplateParameterNode>(function_template.template_parameters()),
						*template_arguments,
						*template_arguments)) {
					continue;
				}
			}
			viable_template_addresses.push_back(ViableTemplateAddressCandidate{
				&candidate,
				*candidate_pattern,
				function_template.template_decl_id(),
				candidate_has_associated_constraints});
		}
	}
	if (viable_template_addresses.size() == 1) {
		best_template_address = viable_template_addresses.front().member_function;
	}
	if (viable_template_addresses.size() > 1) {
		std::vector<bool> is_maximal(viable_template_addresses.size(), true);
		bool ordering_is_determinate = true;
		for (size_t first = 0; first < viable_template_addresses.size(); ++first) {
			for (size_t second = first + 1;
				 second < viable_template_addresses.size();
				 ++second) {
				const CanonicalTemplatePartialOrdering ordering =
					compareCanonicalFunctionTemplateTypes(
						canonical_types,
						viable_template_addresses[first].function_pattern,
						viable_template_addresses[first].template_decl,
						viable_template_addresses[second].function_pattern,
						viable_template_addresses[second].template_decl);
				if (ordering == CanonicalTemplatePartialOrdering::Unsupported) {
					ordering_is_determinate = false;
				}
				if (ordering ==
					CanonicalTemplatePartialOrdering::FirstMoreSpecialized) {
					is_maximal[second] = false;
				} else if (ordering ==
					CanonicalTemplatePartialOrdering::SecondMoreSpecialized) {
					is_maximal[first] = false;
				} else if (
					ordering == CanonicalTemplatePartialOrdering::Equivalent &&
					viable_template_addresses[first].has_associated_constraints !=
						viable_template_addresses[second].has_associated_constraints) {
					if (viable_template_addresses[first].has_associated_constraints) {
						is_maximal[second] = false;
					} else {
						is_maximal[first] = false;
					}
				} else if (ordering == CanonicalTemplatePartialOrdering::Equivalent && viable_template_addresses[first].has_associated_constraints) {
					const auto& first_candidate = viable_template_addresses[first];
					const auto& second_candidate = viable_template_addresses[second];
					const auto& first_template = first_candidate.member_function->function_decl.as<TemplateFunctionDeclarationNode>();
					const auto& second_template = second_candidate.member_function->function_decl.as<TemplateFunctionDeclarationNode>();
					const FlashCpp::detail::ConstraintSubsumptionOrdering constraint_ordering =
						FlashCpp::detail::compareMemberTemplateConstraints(canonical_types, first_template, second_template);
					if (constraint_ordering == FlashCpp::detail::ConstraintSubsumptionOrdering::Unsupported) {
						ordering_is_determinate = false;
					} else if (constraint_ordering == FlashCpp::detail::ConstraintSubsumptionOrdering::FirstSubsumesSecond) {
						is_maximal[second] = false;
					} else if (constraint_ordering == FlashCpp::detail::ConstraintSubsumptionOrdering::SecondSubsumesFirst) {
						is_maximal[first] = false;
					}
				}
			}
		}
		const size_t maximal_count = static_cast<size_t>(std::ranges::count(
			is_maximal,
			true));
		if (ordering_is_determinate && maximal_count > 1) {
			template_address_ambiguous = true;
		}
		if (ordering_is_determinate && maximal_count == 1) {
			const auto best = std::ranges::find(is_maximal, true);
			if (best != is_maximal.end()) {
				best_template_address = viable_template_addresses[
					static_cast<size_t>(best - is_maximal.begin())].member_function;
			}
		}
	}

	// C++20 [conv.mem]: a pointer-to-member conversion may only change the owner
	// class; the function type is invariant and no user-defined conversion
	// applies to a pointer-to-member. Record when a non-template candidate is a
	// member of the target's own class but its function type does not match the
	// target, so the address-of can be diagnosed instead of silently left
	// unresolved (which codegen would lower as a mismatched pointer).
	const TypeId target_member_pointer_owner = [&]() -> TypeId {
		if (target_import.status != CanonicalTypeImportStatus::Supported) {
			return {};
		}
		const TypeId member = stripCanonicalTopCv(canonical_types, target_import.type).first;
		if (canonical_types.node(member).kind != CanonicalTypeKind::MemberFunctionPointer) {
			return {};
		}
		return canonical_types.memberPointerOwner(member);
	}();
	// Reference-returning member-function pointers canonicalise without a
	// structural id and cannot be imported through the structural planner, so a
	// same-owner candidate is also checked by comparing the callable signatures
	// directly. [conv.mem] requires the callable's function type to be identical;
	// only the owner class may change (and only to a related class), so a
	// candidate whose signature differs is never convertible regardless of owner.
	const TypeSpecifierNode target_type_spec = materializeTypeSpecifier(target_desc);
	const bool target_spec_is_member_function_pointer =
		target_type_spec.category() == TypeCategory::MemberFunctionPointer && target_type_spec.has_function_signature();
	auto candidate_signature_matches_target = [&](const TypeSpecifierNode& candidate_type) -> bool {
		if (!target_spec_is_member_function_pointer || !candidate_type.has_function_signature() ||
			candidate_type.category() != TypeCategory::MemberFunctionPointer) {
			return false;
		}
		FunctionSignature candidate_signature = candidate_type.function_signature();
		FunctionSignature target_signature_copy = target_type_spec.function_signature();
		candidate_signature.class_name = {};
		target_signature_copy.class_name = {};
		candidate_signature.linkage = Linkage::None;
		target_signature_copy.linkage = Linkage::None;
		return FlashCpp::equalFunctionSignatureIdentity(candidate_signature, target_signature_copy);
	};
	bool same_owner_signature_mismatch = false;
	const StructMemberFunction* best_member_function = nullptr;
	ConversionRank best_rank = ConversionRank::NoMatch;
	bool best_is_ambiguous = false;
	for (const StructMemberFunction& candidate : member_owner->member_functions) {
		if (candidate.getName() != qualified->nameHandle()) {
			continue;
		}
		if (candidate.function_decl.is<TemplateFunctionDeclarationNode>()) {
			continue;
		}
		const FunctionDeclarationNode* candidate_function =
			get_function_decl_node(candidate.function_decl);
		if (candidate_function == nullptr) {
			continue;
		}
		TypeSpecifierNode candidate_type = candidate_function->is_static()
			? FlashCpp::ParserFunctionTypeHelpers::buildFunctionPointerTypeFromFunctionDeclaration(
				*candidate_function)
			: FlashCpp::ParserFunctionTypeHelpers::buildMemberFunctionPointerTypeFromFunctionDeclaration(
				*candidate_function);
		const CanonicalTypeId candidate_type_id = canonicalizeType(candidate_type);
		ConversionRank candidate_rank = ConversionRank::NoMatch;
		if (candidate_type_id == target_type_id) {
			candidate_rank = ConversionRank::ExactMatch;
		} else {
			bool planned = false;
			if (target_import.status == CanonicalTypeImportStatus::Supported) {
				const CanonicalTypeImport candidate_import =
					tryImportCanonicalTypeDesc(type_context_.get(candidate_type_id));
				if (candidate_import.status == CanonicalTypeImportStatus::Supported) {
					const ConversionPlan plan = buildCanonicalStructuralConversionPlan(
						requireFrontendContext().canonicalTypes(),
						candidate_import.type,
						target_import.type);
					if (plan.is_valid) {
						candidate_rank = plan.rank;
						planned = true;
					} else if (target_member_pointer_owner) {
						const TypeId candidate_member = stripCanonicalTopCv(canonical_types, candidate_import.type).first;
						if (canonical_types.node(candidate_member).kind == CanonicalTypeKind::MemberFunctionPointer &&
							canonical_types.memberPointerOwner(candidate_member) == target_member_pointer_owner) {
							same_owner_signature_mismatch = true;
						}
					}
				}
			}
			if (!planned) {
				if (candidate_signature_matches_target(candidate_type)) {
					candidate_rank = ConversionRank::ExactMatch;
				} else if (target_spec_is_member_function_pointer) {
					same_owner_signature_mismatch = true;
				}
				if (candidate_rank == ConversionRank::NoMatch) {
					continue;
				}
			}
		}
		if (candidate_rank < best_rank) {
			best_member_function = &candidate;
			best_rank = candidate_rank;
			best_is_ambiguous = false;
		} else if (candidate_rank == best_rank) {
			best_is_ambiguous = true;
		}
	}
	if ((same_owner_signature_mismatch ||
			(target_is_member_function_pointer && saw_unmatched_member_template_candidate)) &&
		best_member_function == nullptr && best_template_address == nullptr && !template_address_ambiguous) {
		TypeSpecifierNode target_description_type = target_type_spec;
		if (!target_description_type.has_member_class() && member_owner != nullptr) {
			target_description_type.set_member_class_name(member_owner->getName());
		}
		throw makeStructuredCompileError(
			context_.diagnostics(),
			DiagnosticId::MemberFunctionPointerSignatureMismatch,
			DiagnosticSeverity::Error,
			SourceLocation::fromToken(qualified->identifier_token()),
			"member function '" + std::string(StringTable::getStringView(qualified->nameHandle())) +
				"' does not match the target pointer-to-member type '" +
				target_description_type.getReadableString() + "'",
			{});
	}
	if (template_address_ambiguous &&
		(best_member_function == nullptr ||
		 best_rank != ConversionRank::ExactMatch || best_is_ambiguous)) {
		throw makeStructuredCompileError(
			context_.diagnostics(),
			DiagnosticId::AmbiguousFunctionCall,
			DiagnosticSeverity::Error,
			SourceLocation::fromToken(qualified->identifier_token()),
			"address of overloaded member function is ambiguous",
			{});
	}
	if (best_template_address != nullptr &&
		(best_member_function == nullptr ||
		 (best_rank != ConversionRank::ExactMatch && !best_is_ambiguous))) {
		best_member_function = best_template_address;
		best_rank = ConversionRank::ExactMatch;
		best_is_ambiguous = false;
	}
	if (best_member_function == nullptr || best_is_ambiguous) {
		return;
	}
	const FunctionDeclarationNode* selected_function =
		get_function_decl_node(best_member_function->function_decl);
	if (selected_function == nullptr) {
		throw InternalError(
			"Selected member-function overload has no function declaration");
	}
	checkMemberAccess(
		best_member_function->access,
		*member_owner,
		qualified->identifier_token(),
		selected_function->decl_node().identifier_token().handle(),
		selected_function->is_static(),
		TypeIndex{},
		selected_function->is_static()
			? TypeIndex{}
			: resolved->member_class_type_index);

	// Publish the runtime representation of this address. A member-pointer owner
	// may name a class derived from the one that declares the function; the
	// value then stores the published non-virtual base offset so the call can
	// adjust `this` before entering the callee ([conv.mem]). A virtual member is
	// represented by its declaring class's vtable slot instead of its code
	// address. The plan stays separate from the pending materialization request
	// so codegen can query it whether or not an overload still needs
	// instantiation.
	MemberFunctionPointerAddressPlan plan;
	plan.is_virtual = best_member_function->is_virtual;
	plan.vtable_index = best_member_function->vtable_index;
	if (plan.is_virtual && plan.vtable_index < 0) {
		// A virtual declared in a secondary base is dispatched through that
		// subobject's vtable, whose layout matches the declaring class's own
		// vtable rather than the most-derived primary vtable.
		plan.vtable_index = best_member_function->secondary_vtable_index;
	}
	if (target_member_pointer_owner) {
		TypeIndex adjustment_class_type = member_owner->own_type_index_.value_or(TypeIndex{});
		if (plan.is_virtual && best_member_function->secondary_vtable_index >= 0 &&
			best_member_function->secondary_vtable_owner.is_valid()) {
			adjustment_class_type = best_member_function->secondary_vtable_owner;
		}
		const TypeInfo* declaring_class_info = adjustment_class_type.is_valid()
			? tryGetTypeInfo(adjustment_class_type) : nullptr;
		if (declaring_class_info == nullptr) {
			plan.adjustment_resolved = false;
		} else {
			const CanonicalTypeImport declaring_class_import = importCanonicalClassTypeInfo(canonical_types, *declaring_class_info);
			if (declaring_class_import.status != CanonicalTypeImportStatus::Supported) {
				plan.adjustment_resolved = false;
			} else if (declaring_class_import.type != target_member_pointer_owner) {
				const std::optional<int64_t> this_adjustment =
					tryFindPublishedDerivedBaseOffset(canonical_types, target_member_pointer_owner, declaring_class_import.type);
				if (this_adjustment.has_value()) {
					plan.this_adjustment = *this_adjustment;
				} else {
					plan.adjustment_resolved = false;
				}
			}
		}
	}
	member_function_pointer_address_plans_.insert_or_assign(address_operator, plan);
	journalPointerCacheWrite(address_operator);

	// Record a pending lowering for the selected specialization. Sema already
	// picks the overload here, but IR generation cannot repeat that resolution,
	// so it must lower this exact entity instead of a generic AddressOf. The
	// instantiation/materialization itself is deferred to
	// ensureMemberFunctionAddressMaterialized: this function can run while the
	// parser is still normalizing a pattern body, where registering an
	// instantiated root is not allowed.
	PendingMemberFunctionAddress request;
	request.owner = member_owner;
	request.qualified = qualified;
	request.selected_function = selected_function;
	request.is_template = best_template_address != nullptr;
	if (request.is_template) {
		request.selected_template = &best_template_address->function_decl.as<TemplateFunctionDeclarationNode>();
		if (target_signature == nullptr ||
			!target_signature->hasStructuredTypes()) {
			return;
		}
		request.target_parameter_types = target_parameter_types;
		request.target_return_type =
			typeSpecifierFromFunctionType(target_signature->return_type());
		request.target_return_type_id = target_function_type
			? canonical_types.node(target_function_type).child
			: TypeId{};
	} else if (!selected_function->is_materialized() && !selected_function->has_any_body_source()) {
		// A virtual member pointer names a vtable slot, not a callee body, so a
		// pure or out-of-line virtual declaration is still a valid target. Other
		// declarations need their emitted body before the address can name a
		// symbol.
		const auto virtual_plan = member_function_pointer_address_plans_.find(address_operator);
		if (virtual_plan == member_function_pointer_address_plans_.end() || !virtual_plan->second.is_virtual) {
			return;
		}
	}
	pending_member_function_addresses_.insert_or_assign(
		address_operator, std::move(request));
	journalPointerCacheWrite(address_operator);
}

void SemanticAnalysis::ensureMemberFunctionAddressMaterialized(
	const UnaryOperatorNode& unary_node) {
	if (unary_node.resolved_addressed_function() != nullptr) {
		return;
	}
	auto pending = pending_member_function_addresses_.find(&unary_node);
	if (pending == pending_member_function_addresses_.end()) {
		return;
	}
	const PendingMemberFunctionAddress request = pending->second;
	journalPointerCacheWrite(pending->first);
	pending_member_function_addresses_.erase(pending);

	const FunctionDeclarationNode* address_function = nullptr;
	if (request.is_template) {
		bool return_type_deduced = false;
		std::optional<ASTNode> instantiated;
		try {
			if (request.selected_template == nullptr) {
				throw InternalError("Selected member-function template has no template declaration");
			}
			instantiated = parser().tryInstantiateMemberFunctionTemplateCandidateForAddress(
				*request.owner,
				*request.qualified,
				*request.selected_template,
				std::span<const TypeSpecifierNode>(
					request.target_parameter_types.data(),
					request.target_parameter_types.size()),
				request.target_return_type,
				request.target_return_type_id,
				return_type_deduced);
		} catch (const InternalError& error) {
			// Some overload shapes (a same-named non-template next to a member
			// template) still route instantiation through a parser-owned root,
			// which the late-materialization boundary rejects. There is no
			// symbol to lower in that case, so leave the selection unresolved
			// instead of failing the whole translation unit.
			FLASH_LOG(General, Warning,
					  "member function address materialization skipped: ",
					  error.what());
			return;
		}
		if (instantiated.has_value()) {
			if (const FunctionDeclarationNode* instantiated_function =
					get_function_decl_node(*instantiated);
				instantiated_function != nullptr &&
				instantiated_function->is_materialized()) {
				address_function = instantiated_function;
			}
		}
	} else if (request.selected_function->is_materialized()) {
		address_function = request.selected_function;
	} else if (request.selected_function->has_any_body_source()) {
		if (std::optional<ASTNode> materialized =
				ensureMemberFunctionMaterialized(
					request.owner->name, *request.selected_function);
			materialized.has_value()) {
			if (const FunctionDeclarationNode* materialized_function =
					get_function_decl_node(*materialized);
				materialized_function != nullptr &&
				materialized_function->is_materialized()) {
				address_function = materialized_function;
			}
		}
	}
	if (address_function == nullptr) {
		// A runtime member-function pointer names a descriptor, not the callee's
		// body: a virtual member is dispatched through its vtable slot and needs
		// no emitted body. Other unresolved targets keep the legacy behavior of
		// leaving the address to the generic address-of lowering.
		const auto plan = member_function_pointer_address_plans_.find(&unary_node);
		if (!request.is_template && plan != member_function_pointer_address_plans_.end() && plan->second.is_virtual) {
			address_function = request.selected_function;
		}
	}
	if (address_function == nullptr) {
		return;
	}
	const_cast<UnaryOperatorNode&>(unary_node)
		.set_resolved_addressed_function(address_function);
}

std::optional<MemberFunctionPointerAddressPlan> SemanticAnalysis::getMemberFunctionPointerAddressPlan(
	const UnaryOperatorNode& unary_node) const {
	const auto plan = member_function_pointer_address_plans_.find(&unary_node);
	if (plan == member_function_pointer_address_plans_.end()) {
		return std::nullopt;
	}
	return plan->second;
}

std::optional<SemanticAnalysis::ResolvedIdentifierMemberInfo> SemanticAnalysis::tryResolveIdentifierMember(const IdentifierNode& identifier) const {
	const MemberContext* member_context = getCurrentMemberContext();
	if (identifier.binding() != IdentifierBinding::NonStaticMember ||
		!member_context ||
		!member_context->has_implicit_this) {
		return std::nullopt;
	}

	const TypeIndex current_struct_type = member_context->type_index;
	if (!current_struct_type.is_valid()) {
		return std::nullopt;
	}

	if (auto member_result = FlashCpp::gLazyMemberResolver.resolve(current_struct_type, identifier.getOrInternNameHandle())) {
		return ResolvedIdentifierMemberInfo{
			member_result.member,
			member_result.owner_struct,
			member_result.adjusted_offset};
	}

	return std::nullopt;
}

std::optional<SemanticAnalysis::ResolvedQualifiedIdentifierInfo> SemanticAnalysis::tryResolveQualifiedIdentifier(
	const QualifiedIdentifierNode& qualified_identifier, QualifiedDataMemberPolicy data_member_policy) {
	const NamespaceHandle ns_handle = qualified_identifier.namespace_handle();
	const StringHandle name_handle = qualified_identifier.nameHandle();

	if (!ns_handle.isValid()) {
		return std::nullopt;
	}

	if (!ns_handle.isGlobal()) {
		auto resolve_alias_target = [this](const TypeInfo* type_info) -> const TypeInfo* {
			if (!type_info || (type_info->isStruct() && type_info->getStructInfo())) {
				return type_info;
			}

			if (type_info->isTypeAlias() && type_info->type_index_.is_valid()) {
				ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(
					type_info->registeredTypeIndex().withCategory(type_info->typeEnum()));
				const TypeInfo* resolved_type_info = resolved_alias.terminal_type_info;
				if (!resolved_type_info && resolved_alias.type_index.is_valid()) {
					resolved_type_info = tryGetTypeInfo(resolved_alias.type_index);
				}
				if (resolved_type_info && resolved_type_info->isTemplateInstantiation() &&
					!resolved_type_info->getStructInfo() &&
					!tryGetStructTypeInfo(resolved_type_info->registeredTypeIndex())) {
					std::string_view base_template_name = StringTable::getStringView(resolved_type_info->baseTemplateName());
					if (!base_template_name.empty()) {
						std::vector<TemplateTypeArg> exact_args;
						exact_args.reserve(resolved_type_info->templateArgs().size());
						for (const auto& arg_info : resolved_type_info->templateArgs()) {
							exact_args.push_back(toTemplateTypeArg(arg_info));
						}

						Parser::AliasTemplateMaterializationResult materialized_type =
							parser().templateEngine().materializeTemplateInstantiationForLookup(base_template_name, exact_args);
						if (materialized_type.resolved_type_info) {
							resolved_type_info = materialized_type.resolved_type_info;
						} else if (!materialized_type.instantiated_name.empty()) {
							auto materialized_it = getTypesByNameMap().find(
								StringTable::getOrInternStringHandle(materialized_type.instantiated_name));
							if (materialized_it != getTypesByNameMap().end()) {
								resolved_type_info = materialized_it->second;
							}
						}
					}
				}
				if (resolved_type_info) {
					return resolved_type_info;
				}
			}

			return type_info;
		};

		auto resolve_owner_type = [this, &resolve_alias_target, &qualified_identifier](NamespaceHandle owner_ns) -> const TypeInfo* {
			std::vector<StringHandle> components;
			NamespaceHandle current = owner_ns;
			while (current.isValid() && !current.isGlobal()) {
				components.push_back(StringTable::getOrInternStringHandle(gNamespaceRegistry.getName(current)));
				current = gNamespaceRegistry.getParent(current);
			}
			std::reverse(components.begin(), components.end());

			if (components.empty()) {
				return nullptr;
			}

			const TypeInfo* owner_type_info = nullptr;
			if (components.size() == 1) {
				if (const MemberContext* member_context = getCurrentMemberContext()) {
					if (const StructTypeInfo* struct_info =
						tryGetStructTypeInfo(member_context->type_index)) {
						TemplateVector<const TypeInfo*, 2> nested_enum_matches;
						visitStructHierarchyDepthFirst(struct_info, [&](const StructTypeInfo& visited_struct) {
							for (TypeIndex nested_enum_index : visited_struct.getNestedEnumIndices()) {
								const TypeInfo* nested_enum_type_info = tryGetTypeInfo(nested_enum_index);
								const EnumTypeInfo* nested_enum_info =
									nested_enum_type_info ? nested_enum_type_info->getEnumInfo() : nullptr;
								if (nested_enum_info && nested_enum_info->name == components.front()) {
									if (std::ranges::find(nested_enum_matches, nested_enum_type_info) ==
										nested_enum_matches.end()) {
										nested_enum_matches.push_back(nested_enum_type_info);
									}
									return false;
								}
							}
							return true;
						});
						if (nested_enum_matches.size() > 1) {
							throw makeStructuredCompileError(
								context_.diagnostics(),
								DiagnosticId::AmbiguousQualifiedLookup,
								DiagnosticSeverity::Error,
								SourceLocation::fromToken(qualified_identifier.identifier_token()),
								std::string("ambiguous nested enum type '") + std::string(components.front().view()) + "'",
								{});
						}
						if (!nested_enum_matches.empty()) {
							owner_type_info = nested_enum_matches.front();
						}
					}
				}
			}
			if (!owner_type_info) {
				owner_type_info = lookupTypeInCurrentContext(components.front());
			}
			auto owner_it = getTypesByNameMap().end();
			if (!owner_type_info) {
				owner_it = getTypesByNameMap().find(components.front());
				if (owner_it != getTypesByNameMap().end()) {
					owner_type_info = owner_it->second;
				}
			}
			if (owner_type_info == nullptr) {
				StringHandle qualified_owner = gNamespaceRegistry.buildQualifiedIdentifier(components);
				owner_it = getTypesByNameMap().find(qualified_owner);
				if (owner_it == getTypesByNameMap().end() || owner_it->second == nullptr) {
					return nullptr;
				}
				return resolve_alias_target(owner_it->second);
			}

			owner_type_info = resolve_alias_target(owner_type_info);
			for (size_t i = 1; i < components.size() && owner_type_info != nullptr; ++i) {
				const StructTypeInfo* owner_struct_info = owner_type_info->getStructInfo();
				if (!owner_struct_info) {
					owner_struct_info = tryGetStructTypeInfo(owner_type_info->registeredTypeIndex());
				}
				if (owner_struct_info && owner_struct_info->name == components[i]) {
					// An injected-class-name names the current class in a nested-name-specifier.
					continue;
				}
				StringHandle nested_type_name = StringTable::getOrInternStringHandle(
					StringBuilder()
						.append(owner_type_info->name())
						.append("::"sv)
						.append(components[i])
						.commit());
				auto nested_it = getTypesByNameMap().find(nested_type_name);
				if (nested_it == getTypesByNameMap().end() || nested_it->second == nullptr) {
					return nullptr;
				}
				owner_type_info = resolve_alias_target(nested_it->second);
			}

			return owner_type_info;
		};

		const TypeInfo* owner_type_info = resolve_owner_type(ns_handle);
		if (owner_type_info) {
			if (owner_type_info->isStruct() || owner_type_info->getStructInfo() ||
				tryGetStructTypeInfo(owner_type_info->registeredTypeIndex())) {
				const StructTypeInfo* struct_info = owner_type_info->getStructInfo();
				if (!struct_info) {
					struct_info = tryGetStructTypeInfo(owner_type_info->registeredTypeIndex());
				}
				if (struct_info) {
					parser().templateEngine().instantiateLazyStaticMember(struct_info->name, name_handle);
					auto [static_member, owner_struct] = struct_info->findStaticMemberRecursive(name_handle);
					if (static_member && owner_struct) {
						ResolvedQualifiedIdentifierInfo resolved;
						resolved.kind = ResolvedQualifiedIdentifierInfo::Kind::StaticMember;
						resolved.member_owner_type_index =
							owner_struct->own_type_index_.value_or(TypeIndex{});
						if (!resolved.member_owner_type_index.is_valid()) {
							throw InternalError(
								"Resolved static member owner has no semantic type identity");
						}
						// The class-owner identity for publication comes from the declaration,
						// which carries the declaration builder's entity, not from canonical
						// types: those ids are a different identity space.
						if (owner_struct->declaration_node != nullptr) {
							resolved.member_owner_entity = owner_struct->declaration_node->entity_id();
						}
						const NameMangling::MangledName canonical_storage =
							NameMangling::tryGenerateCanonicalDataMemberSymbolName(*owner_struct, *static_member);
						if (canonical_storage.empty()) {
							resolved.storage_name = StringTable::getOrInternStringHandle(
								StringBuilder().append(owner_struct->getName()).append("::"sv).append(name_handle).commit());
						} else {
							resolved.storage_name = static_cast<StringHandle>(canonical_storage);
						}
						resolved.type = materializeStaticMemberTypeSpecifier(
							requireFrontendContext().canonicalTypes(),
							*static_member,
							qualified_identifier.identifier_token());
						resolved.semantic_type_id = type_context_.intern(
							canonicalTypeDescFromStaticMember(*static_member));
						return resolved;
					}
					if (data_member_policy == QualifiedDataMemberPolicy::Allow) {
						if (auto member = FlashCpp::gLazyMemberResolver.resolve(
								owner_type_info->registeredTypeIndex(), name_handle)) {
							ResolvedQualifiedIdentifierInfo resolved;
							resolved.kind = ResolvedQualifiedIdentifierInfo::Kind::NonStaticDataMember;
							// [expr.unary.op]/4: &C::m has type “pointer to member of
							// B of type T” where B is the class in which m is declared,
							// even when the qualified-id names a derived class C.
							resolved.member_owner_type_index = member.owner_type_index;
							if (!resolved.member_owner_type_index.is_valid() &&
								member.owner_struct != nullptr) {
								resolved.member_owner_type_index =
									member.owner_struct->own_type_index_.value_or(TypeIndex{});
							}
							if (!resolved.member_owner_type_index.is_valid()) {
								throw InternalError(
									"Resolved non-static data member owner has no semantic type identity");
							}
							resolved.type = typeSpecifierFromStructMemberProjection(*member.member);
							return resolved;
						}
					}
				auto [member_function, member_function_owner] =
						struct_info->findMemberFunctionRecursive(name_handle);
					if (member_function != nullptr && member_function_owner != nullptr) {
						bool overloads_share_access = true;
						bool overloads_share_staticness = true;
						const FunctionDeclarationNode* first_function = nullptr;
						for (const StructMemberFunction& candidate :
							 member_function_owner->member_functions) {
							if (candidate.getName() == name_handle) {
								const FunctionDeclarationNode* candidate_function =
									get_function_decl_node(candidate.function_decl);
								if (candidate_function == nullptr) {
									overloads_share_access = false;
									overloads_share_staticness = false;
									continue;
								}
								if (first_function == nullptr) {
									first_function = candidate_function;
								} else {
									if (candidate.access != member_function->access) {
										overloads_share_access = false;
									}
									if (candidate_function->is_static() !=
										first_function->is_static()) {
										overloads_share_staticness = false;
									}
								}
							}
						}
						ResolvedQualifiedIdentifierInfo resolved;
						resolved.kind =
							ResolvedQualifiedIdentifierInfo::Kind::MemberFunction;
						resolved.member_owner_type_index =
							member_function_owner->own_type_index_.value_or(TypeIndex{});
						resolved.member_class_type_index =
							owner_type_info->registeredTypeIndex();
						if (!resolved.member_owner_type_index.is_valid() ||
							!resolved.member_class_type_index.is_valid()) {
							throw InternalError(
								"Resolved member function has no semantic owner identity");
						}
					if (overloads_share_access && overloads_share_staticness &&
						first_function != nullptr) {
						resolved.member_function = first_function;
						resolved.member_access = member_function->access;
						resolved.is_static_member_function =
							resolved.member_function->is_static();
					}
					return resolved;
					}
					for (TypeIndex nested_enum_index : struct_info->getNestedEnumIndices()) {
						const TypeInfo* nested_enum_type_info = tryGetTypeInfo(nested_enum_index);
						if (!nested_enum_type_info || !nested_enum_type_info->isEnum()) {
							continue;
						}
						const EnumTypeInfo* enum_info = nested_enum_type_info->getEnumInfo();
						if (!enum_info || !enum_info->findEnumerator(name_handle)) {
							continue;
						}
						ResolvedQualifiedIdentifierInfo resolved;
						resolved.kind = ResolvedQualifiedIdentifierInfo::Kind::EnumConstant;
						resolved.constant_type = enum_info->underlying_type;
						resolved.constant_size = enum_info->underlying_size;
						resolved.constant_value = static_cast<unsigned long long>(enum_info->getEnumeratorValue(name_handle));
						resolved.enum_owner_type_index = nested_enum_index;
						return resolved;
					}
				}
			} else if (owner_type_info && owner_type_info->isEnum()) {
				const EnumTypeInfo* enum_info = owner_type_info->getEnumInfo();
				if (enum_info && enum_info->findEnumerator(name_handle)) {
					ResolvedQualifiedIdentifierInfo resolved;
					resolved.kind = ResolvedQualifiedIdentifierInfo::Kind::EnumConstant;
					resolved.constant_type = enum_info->underlying_type;
					resolved.constant_size = enum_info->underlying_size;
					resolved.constant_value = static_cast<unsigned long long>(enum_info->getEnumeratorValue(name_handle));
					resolved.enum_owner_type_index = owner_type_info->type_index_;
					return resolved;
				}
			}
		}
	}

	std::optional<ASTNode> symbol = symbols_.lookup_qualified(qualified_identifier.qualifiedIdentifier());
	if (!symbol.has_value()) {
		return std::nullopt;
	}

	ResolvedQualifiedIdentifierInfo resolved;
	resolved.kind = ResolvedQualifiedIdentifierInfo::Kind::Symbol;
	resolved.symbol = *symbol;
	resolved.is_global = true;

	const DeclarationNode* decl_ptr = nullptr;
	if (symbol->is<DeclarationNode>()) {
		decl_ptr = &symbol->as<DeclarationNode>();
	} else if (symbol->is<VariableDeclarationNode>()) {
		decl_ptr = &symbol->as<VariableDeclarationNode>().declaration_node().as<DeclarationNode>();
	} else if (symbol->is<FunctionDeclarationNode>()) {
		decl_ptr = &symbol->as<FunctionDeclarationNode>().decl_node();
	}

	if (decl_ptr) {
		const VariableDeclarationNode* variable_node = symbol->get_if<VariableDeclarationNode>();
		const bool explicit_mangled_name = decl_ptr->has_mangled_name();
		const bool c_linkage = variable_node != nullptr && variable_node->linkage() == Linkage::C;
		if (!explicit_mangled_name && !c_linkage) {
			if (variable_node != nullptr && variable_node->has_variable_template_identity()) {
				const NameMangling::MangledName canonical_storage =
					NameMangling::tryGenerateCanonicalVariableTemplateDataSymbolName(*variable_node, decl_ptr->type_specifier_node());
				if (!canonical_storage.empty()) {
					resolved.storage_name = static_cast<StringHandle>(canonical_storage);
				}
			} else if (symbol->is<DeclarationNode>() || symbol->is<VariableDeclarationNode>()) {
				const NameMangling::MangledName canonical_storage = NameMangling::tryGenerateCanonicalNamespaceDataSymbolName(*decl_ptr, decl_ptr->type_specifier_node());
				if (!canonical_storage.empty()) {
					resolved.storage_name = static_cast<StringHandle>(canonical_storage);
				}
			}
		}
		if (!resolved.storage_name.isValid()) {
			if (explicit_mangled_name) {
				resolved.storage_name = decl_ptr->mangled_name_handle();
			} else if (c_linkage) {
				resolved.storage_name = StringTable::getOrInternStringHandle(decl_ptr->identifier_token().value());
			} else {
				resolved.storage_name = gNamespaceRegistry.buildQualifiedIdentifier(ns_handle, name_handle);
			}
		}
	}

	return resolved;
}

const FunctionDeclarationNode* SemanticAnalysis::getResolvedOpSubscript(const ArraySubscriptNode* key) const {
	auto it = op_subscript_table_.find(key);
	return it != op_subscript_table_.end() ? it->second : nullptr;
}

void SemanticAnalysis::normalizeBuiltinSubscriptOperands(ArraySubscriptNode& subscript_node, SemanticContextFlags context_flags) {
	const CanonicalTypeId first_operand_type_id = inferExpressionType(subscript_node.left_expr());
	const CanonicalTypeId second_operand_type_id = inferExpressionType(subscript_node.right_expr());
	if (!first_operand_type_id || !second_operand_type_id) {
		return;
	}
	CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
	const bool reversed = isCanonicalSubscriptIndex(canonical_types, type_context_.get(first_operand_type_id));
	const CanonicalTypeId index_type_id = reversed ? first_operand_type_id : second_operand_type_id;
	if (!isCanonicalSubscriptIndex(canonical_types, type_context_.get(index_type_id))) {
		return;
	}
	const CanonicalTypeId array_type_id = reversed ? second_operand_type_id : first_operand_type_id;
	const CanonicalTypeDesc& array_desc = type_context_.get(array_type_id);
	const ASTNode& array_operand = reversed ? subscript_node.right_expr() : subscript_node.left_expr();
	const bool is_array_or_pointer = isCanonicalArrayOrPointer(canonical_types, array_desc.structural_type_id) ||
		!array_desc.array_dimensions.empty() || !array_desc.pointer_levels.empty();
	if (!is_array_or_pointer) {
		if (array_desc.category() != TypeCategory::Struct) {
			return;
		}
		const FunctionTemplateInstantiation instantiation = hasFlag(context_flags, SemanticContextFlags::UnevaluatedOperand)
			? FunctionTemplateInstantiation::SignatureOnly : FunctionTemplateInstantiation::Definition;
		const auto conversion = selectBuiltinSubscriptConversion(array_desc, inferExpressionValueCategory(array_operand), instantiation);
		if (!conversion) {
			return;
		}
		if (conversion->selection.ambiguous) {
			throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::AmbiguousBuiltInSubscriptConversion, DiagnosticSeverity::Error,
				SourceLocation::fromToken(subscript_node.bracket_token()), "Ambiguous conversion to an array or pointer for built-in subscript", {});
		}
		const bool returns_array_xvalue = conversion->selection.trailing_standard_kind == StandardConversionKind::ArrayToPointer &&
			conversion->selection.function->decl_node().type_specifier_node().is_rvalue_reference();
		const CanonicalTypeId target_type_id = type_context_.intern(adoptPublishedStructuralType(array_desc, conversion->pointer_type));
		if (annotateSelectedConversionOperator(array_operand, array_type_id, target_type_id, conversion->selection, context_flags)) {
			// Keep the operand's own type and category in the expression slot.
			annotateExpressionTypeSlot(array_operand, array_type_id, inferExpressionValueCategory(array_operand));
			const CanonicalTypeId element_type_id = structPointerConversionElementType(target_type_id);
			setSlotBySyntaxHandle(&subscript_node, {element_type_id, {}, returns_array_xvalue ? ValueCategory::XValue : ValueCategory::LValue});
		}
	}
	using OperandOrder = ArraySubscriptNode::OperandOrder;
	subscript_node.setOperandOrder(reversed ? OperandOrder::IndexFirst : OperandOrder::ArrayFirst);
}

void SemanticAnalysis::publishLambdaClosureConversion(const ASTNode& node, const LambdaExpressionNode& lambda) {
	const auto slot = getSlot(node);
	if (!slot.has_value() || !slot->expression_result_id || !slot->has_type()) {
		return;
	}
	if (!isCapturelessLambdaDeclaration(lambda) || lambdaDeclarationIsGeneric(lambda)) {
		return;
	}
	auto& results = requireFrontendContext().semanticExpressionResults();
	const SemanticExprInfo* published = results.find(slot->expression_result_id);
	if (published == nullptr || !hasFlag(published->flags, SemanticExprFlags::IsResultPublished)) {
		return;
	}
	const auto closure_it = getTypesByNameMap().find(lambda.generate_lambda_name());
	if (closure_it == getTypesByNameMap().end() || closure_it->second == nullptr) {
		return;
	}
	const StructTypeInfo* closure = closure_it->second->getStructInfo();
	if (closure == nullptr) {
		return;
	}
	const std::optional<LambdaStructSignature> signature = getFunctionSignatureFromLambdaStruct(*closure);
	if (!signature.has_value()) {
		return;
	}
	FunctionSignature function_signature;
	function_signature.setReturnType(makeFunctionTypeFromSpecifier(signature->return_type));
	OverloadVector<FunctionType, 4> parameters;
	for (const TypeSpecifierNode& parameter : signature->param_types) {
		parameters.push_back(makeFunctionTypeFromSpecifier(parameter));
	}
	function_signature.setParameterTypes(std::move(parameters));
	function_signature.is_noexcept = lambda.is_noexcept();
	TypeSpecifierNode pointer_type(TypeCategory::FunctionPointer, TypeQualifier::None, SizeInBits{64}, lambda.lambda_token(), CVQualifier::None);
	pointer_type.set_function_signature(function_signature);
	TypeSpecifierNode closure_type(closure_it->second->type_index_, TypeQualifier::None, 0, lambda.lambda_token(), CVQualifier::None);
	const CanonicalTypeId closure_type_id = canonicalizeType(closure_type);
	const CanonicalTypeId pointer_type_id = canonicalizeType(pointer_type);
	if (!pointer_type_id || !closure_type_id) {
		return;
	}
	const std::string_view invoke_name = StringBuilder().append(lambda.generate_lambda_name()).append("_invoke").commit();
	const std::string_view mangled = NameMangling::generateMangledName(invoke_name, signature->return_type, signature->param_types, false,
		StringHandle{}, NamespaceHandle{}, Linkage::CPlusPlus, false).view();
	SemanticLambdaConversionFact fact;
	fact.expression = slot->expression_result_id;
	fact.closure_type_id = closure_type_id;
	fact.closure_type_index = closure_it->second->type_index_;
	fact.function_pointer_type_id = pointer_type_id;
	fact.source_value_category = published->source_value_category;
	fact.flags = LambdaConversionFlags::IsCaptureless;
	fact.invoke_name = StringTable::getOrInternStringHandle(invoke_name);
	fact.invoke_mangled_name = StringTable::getOrInternStringHandle(mangled);
	SemanticExprInfo* record = beginExpressionRecordMutation(slot->expression_result_id);
	if (record == nullptr) {
		return;
	}
	requireFrontendContext().lambdaConversionFacts().publish(fact);
	record->flags = record->flags | SemanticExprFlags::IsLambdaConversionPublished;
}

void SemanticAnalysis::publishExpressionAddressability(const ASTNode& node, SemanticAddressability addressability) {
	if (addressability.kind == SemanticAddressability::Kind::None) {
		return;
	}
	SemanticSlot slot = getSlot(node).value_or(SemanticSlot{});
	auto& results = requireFrontendContext().semanticExpressionResults();
	if (slot.expression_result_id) {
		if (SemanticExprInfo* existing = beginExpressionRecordMutation(slot.expression_result_id); existing != nullptr) {
			existing->addressability = addressability;
			existing->flags = existing->flags | SemanticExprFlags::IsAddressabilityPublished;
		}
		return;
	}
	SemanticExprInfo info;
	info.flags = SemanticExprFlags::IsAddressabilityPublished;
	info.addressability = addressability;
	slot.expression_result_id = results.publish(info);
	setSlot(node, slot);
}

void SemanticAnalysis::publishQualifiedIdentifierAddressability(const ASTNode& node, SemanticAddressability addressability) {
	if (addressability.kind == SemanticAddressability::Kind::None || !addressability.storage_name.isValid()) {
		return;
	}
	const auto* qualified = std::get_if<QualifiedIdentifierNode>(&node.as<ExpressionNode>());
	if (qualified == nullptr) {
		throw InternalError("qualified addressability: expression is not a qualified identifier");
	}
	auto resolved_it = resolved_qualified_identifier_table_.find(qualified);
	if (resolved_it == resolved_qualified_identifier_table_.end()) {
		return;
	}
	auto& results = requireFrontendContext().semanticExpressionResults();
	ExprId id = resolved_it->second.addressability_result_id;
	if (!id) {
		const auto slot = getSlot(node);
		if (slot.has_value()) {
			id = slot->expression_result_id;
		}
	}
	if (id) {
		if (SemanticExprInfo* existing = beginExpressionRecordMutation(id); existing != nullptr) {
			existing->addressability = addressability;
			existing->flags = existing->flags | SemanticExprFlags::IsAddressabilityPublished;
			resolved_it->second.addressability_result_id = id;
		}
		return;
	}
	SemanticExprInfo info;
	info.flags = SemanticExprFlags::IsAddressabilityPublished;
	info.addressability = addressability;
	resolved_it->second.addressability_result_id = results.publish(info);
}

void SemanticAnalysis::publishQualifiedStaticMemberQueryShape(const ASTNode& node, const QualifiedIdentifierNode& qualified_identifier) {
	if (!node.is<ExpressionNode>()) {
		return;
	}
	const auto resolved = getResolvedQualifiedIdentifier(&qualified_identifier);
	if (!resolved.has_value() || resolved->kind != ResolvedQualifiedIdentifierInfo::Kind::StaticMember ||
		resolved->type.category() == TypeCategory::Invalid) {
		return;
	}
	const auto slot = getSlot(node);
	if (!slot.has_value() || !slot->expression_result_id) {
		return;
	}
	const ExprId id = slot->expression_result_id;
	const SemanticExprInfo* published = requireFrontendContext().semanticExpressionResults().find(id);
	if (published == nullptr || !hasFlag(published->flags, SemanticExprFlags::IsResultPublished) || !published->type_id) {
		return;
	}
	SemanticStaticMemberQueryFact fact;
	fact.expression = id;
	fact.type = resolved->type;
	requireFrontendContext().staticMemberQueryFacts().publish(fact);
}

void SemanticAnalysis::publishThrowOperandType(const ASTNode& operand) {
	if (!operand.is<ExpressionNode>()) {
		return;
	}
	const std::optional<TypeSpecifierNode> operand_type = getExpressionType(operand);
	if (!operand_type.has_value()) {
		return;
	}
	const TypeId canonical_operand_type = tryGetPublishedThrowOperandType(*operand_type);
	// The canonical descriptor can still be unmigrated for a class operand, but
	// its cv is sema's same-type-selection authority and must be published either
	// way. Consumers gate each payload separately under the published flag.
	if (!canonical_operand_type && operand_type->category() != TypeCategory::Struct) {
		return;
	}
	// The canonical identity drops top-level cv, so publish the operand's cv
	// alongside it. This is the same view the deleted-copy diagnosis ranks with.
	const CVQualifier operand_cv = operand_type->cv_qualifier();
	SemanticSlot slot = getSlot(operand).value_or(SemanticSlot{});
	if (!slot.has_type()) {
		if (const CanonicalTypeId inferred_type_id = inferExpressionType(operand)) {
			slot.type_id = inferred_type_id;
			slot.value_category = inferExpressionValueCategory(operand);
		}
	}
	if (!slot.has_type() || slot.type_id.value > type_context_.size()) {
		return;
	}
	auto& results = requireFrontendContext().semanticExpressionResults();
	const ValueCategory source_category = inferExpressionValueCategory(operand);
	if (slot.expression_result_id) {
		SemanticExprInfo* existing = beginExpressionRecordMutation(slot.expression_result_id);
		if (existing == nullptr) {
			return;
		}
		existing->type_id = slot.type_id;
		existing->value_category = slot.value_category;
		existing->source_value_category = source_category;
		existing->cast_info_index = slot.cast_info_index;
		existing->throw_operand_type_id = canonical_operand_type;
		existing->throw_operand_cv = operand_cv;
		existing->flags = existing->flags | SemanticExprFlags::IsResultPublished | SemanticExprFlags::IsThrowOperandPublished;
		return;
	}
	SemanticExprInfo result;
	result.type_id = slot.type_id;
	result.value_category = slot.value_category;
	result.source_value_category = source_category;
	result.cast_info_index = slot.cast_info_index;
	result.throw_operand_type_id = canonical_operand_type;
	result.throw_operand_cv = operand_cv;
	result.flags = SemanticExprFlags::IsResultPublished | SemanticExprFlags::IsThrowOperandPublished;
	SemanticSlot published = slot;
	published.expression_result_id = results.publish(result);
	setSlot(operand, published);
}

namespace {

static_assert(ConstructorSelectionIcs::kNoMatchRank == static_cast<uint8_t>(ConversionRank::NoMatch), "ICS rank byte must mirror ConversionRank::NoMatch");

ConstructorSelectionIcs makeConstructorSelectionIcs(const TypeSpecifierNode& parameter, ValueCategory source_category, ConversionRank rank,
	bool derived_to_base, uint8_t user_defined_conversion_count) {
	ConstructorSelectionIcs ics;
	ics.referent_cv = static_cast<uint8_t>(parameter.cv_qualifier());
	const bool referent_is_const = hasCVQualifier(parameter.cv_qualifier(), CVQualifier::Const);
	if (parameter.is_rvalue_reference()) {
		ics.binding = ConstructorSelectionBinding::RValueReference;
		ics.direct_binding = true;
		ics.binds_rvalue_to_rvalue_ref = source_category != ValueCategory::LValue;
	} else if (parameter.is_reference()) {
		ics.binding = referent_is_const ? ConstructorSelectionBinding::ConstLValueReference : ConstructorSelectionBinding::LValueReference;
		ics.direct_binding = true;
	} else {
		ics.binding = ConstructorSelectionBinding::ByValue;
		ics.materializes_temporary = true;
	}
	ics.rank = static_cast<uint8_t>(rank == ConversionRank::NoMatch
		? (ics.referent_cv != 0 ? ConversionRank::QualificationAdjustment : ConversionRank::ExactMatch) : rank);
	ics.user_defined_conversion_count = user_defined_conversion_count;
	ics.derived_to_base = derived_to_base;
	return ics;
}

const TypeSpecifierNode& sameTypeConstructorParameter(const ConstructorDeclarationNode& winner) {
	const auto& parameters = winner.parameter_nodes();
	if (parameters.empty() || !parameters[0].is<DeclarationNode>()) {
		throw InternalError("constructor selection fact: winner has no same-type parameter");
	}
	return parameters[0].as<DeclarationNode>().type_specifier_node();
}

ConstructorSelectionWinnerFlags makeConstructorSelectionFlags(const ConstructorDeclarationNode& winner, bool is_deleted, bool is_inherited,
	bool is_conversion_route) {
	ConstructorSelectionWinnerFlags flags = ConstructorSelectionWinnerFlags::None;
	if (winner.is_implicit()) {
		flags = flags | ConstructorSelectionWinnerFlags::WinnerIsImplicit;
	}
	if (winner.is_explicitly_defaulted()) {
		flags = flags | ConstructorSelectionWinnerFlags::WinnerIsDefaulted;
	}
	if (winner.access() != AccessSpecifier::Public) {
		flags = flags | ConstructorSelectionWinnerFlags::WinnerIsNonPublic;
	}
	if (winner.has_template_parameters()) {
		flags = flags | ConstructorSelectionWinnerFlags::WinnerIsTemplate;
	}
	if (is_deleted) {
		flags = flags | ConstructorSelectionWinnerFlags::WinnerIsDeleted;
	}
	if (is_inherited) {
		flags = flags | ConstructorSelectionWinnerFlags::WinnerIsInherited;
	}
	if (is_conversion_route) {
		flags = flags | ConstructorSelectionWinnerFlags::WinnerIsConversionRoute;
	}
	return flags;
}

SemanticConstructorSelectionDetails makeConstructorSelectionDetails(const ConstructorDeclarationNode& winner, ValueCategory source_category,
	ConversionRank rank, bool derived_to_base, uint8_t user_defined_conversion_count, bool is_deleted, bool is_inherited, bool is_conversion_route) {
	SemanticConstructorSelectionDetails details;
	details.winner = &winner;
	details.ics = makeConstructorSelectionIcs(sameTypeConstructorParameter(winner), source_category, rank, derived_to_base, user_defined_conversion_count);
	details.flags = makeConstructorSelectionFlags(winner, is_deleted, is_inherited, is_conversion_route);
	details.access = winner.access();
	return details;
}

// A volatile glvalue cannot bind to a non-volatile reference parameter. The
// ranked set is authoritative for that decision only when no member template or
// base constructor could provide another viable candidate; otherwise stay quiet
// and let the broader constructor paths resolve it.
bool declaresVolatileAcceptingSameTypeConstructor(const StructTypeInfo& struct_info, ValueCategory source_category) {
	for (const StructMemberFunction& member : struct_info.member_functions) {
		if (!member.is_constructor || !member.function_decl.is<ConstructorDeclarationNode>()) {
			continue;
		}
		const ConstructorDeclarationNode& ctor = member.function_decl.as<ConstructorDeclarationNode>();
		if (ctor.parameter_nodes().empty() || !ctor.parameter_nodes()[0].is<DeclarationNode>()) {
			continue;
		}
		const TypeSpecifierNode& parameter = ctor.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
		// An lvalue cannot bind to `volatile T&&`; keep that candidate out of the
		// bail-out set so the missing-constructor diagnostic still fires.
		const bool binding_matches_source = source_category == ValueCategory::LValue ? parameter.is_lvalue_reference() : parameter.is_reference();
		if ((parameter.is_reference() || parameter.is_rvalue_reference()) && binding_matches_source &&
			parameter.runtime_pointer_depth() == 0 && !parameter.is_array() && struct_info.isOwnTypeIndex(parameter.type_index()) &&
			hasCVQualifier(parameter.cv_qualifier(), CVQualifier::Volatile)) {
			return true;
		}
	}
	return false;
}

bool sameTypeVolatileSourceHasNoViableCandidate(const StructTypeInfo& struct_info, CVQualifier source_cv, ValueCategory source_category) {
	if (!hasCVQualifier(source_cv, CVQualifier::Volatile) || !struct_info.base_classes.empty() ||
		declaresVolatileAcceptingSameTypeConstructor(struct_info, source_category)) {
		return false;
	}
	for (const StructMemberFunction& member : struct_info.member_functions) {
		if (member.is_conversion_operator() || member.function_decl.is<TemplateFunctionDeclarationNode>()) {
			return false;
		}
		if (member.is_constructor && member.function_decl.is<ConstructorDeclarationNode>() &&
			member.function_decl.as<ConstructorDeclarationNode>().has_template_parameters()) {
			return false;
		}
	}
	return true;
}

void throwNoMatchingSameTypeConstructor(CompileContext& context, const StructTypeInfo& struct_info, const Token& source_token) {
	const std::string_view message = StringBuilder()
		.append("No matching constructor for initialization of '")
		.append(StringTable::getStringView(struct_info.getName()))
		.append("'")
		.commit();
	throw makeStructuredCompileError(context.diagnostics(), DiagnosticId::NoMatchingConstructor, DiagnosticSeverity::Error,
		SourceLocation::fromToken(source_token), message, {});
}

SemanticConstructorSelectionFact makeConstructorSelectionFact(const SemanticConstructorSelectionDetails& details, ExprId expression_id,
	CanonicalTypeId source_type_id, CanonicalTypeId target_type_id, ValueCategory source_category, TypeId owner_type_id, SourceLocation use_location) {
	if (!expression_id || details.winner == nullptr) {
		throw InternalError("constructor selection fact: missing winner or expression id");
	}
	SemanticConstructorSelectionFact fact;
	fact.expression = expression_id;
	fact.winner = details.winner;
	fact.owner_type_id = owner_type_id;
	fact.source_type_id = source_type_id;
	fact.target_type_id = target_type_id;
	fact.source_value_category = source_category;
	fact.use_location = use_location;
	fact.ics = details.ics;
	fact.flags = details.flags;
	return fact;
}

SemanticConstructorSelectionDetails detailsFromFact(const SemanticConstructorSelectionFact& fact) {
	SemanticConstructorSelectionDetails details;
	details.winner = fact.winner;
	details.ics = fact.ics;
	details.flags = fact.flags;
	details.access = hasFlag(fact.flags, ConstructorSelectionWinnerFlags::WinnerIsNonPublic) ? AccessSpecifier::Private : AccessSpecifier::Public;
	return details;
}

} // namespace

const SemanticConstructorSelectionFact* SemanticAnalysis::findPublishedConstructorSelectionFact(const ASTNode& init_expr) const {
	if (!init_expr.is<ExpressionNode>()) {
		return nullptr;
	}
	const auto slot = getSlot(init_expr);
	if (!slot.has_value() || !slot->expression_result_id) {
		return nullptr;
	}
	const SemanticExprInfo* published = findUsablePublishedResult(slot->expression_result_id, SemanticExprFlags::IsInitializerConstructorPublished);
	if (published == nullptr) {
		return nullptr;
	}
	return requireFrontendContext().constructorSelectionFacts().find(slot->expression_result_id);
}

const ConstructorDeclarationNode* SemanticAnalysis::getPublishedInitializerConstructor(const ASTNode& init_expr) const {
	const SemanticConstructorSelectionFact* fact = findPublishedConstructorSelectionFact(init_expr);
	return fact != nullptr ? fact->winner : nullptr;
}

void SemanticAnalysis::publishInitializerConstructor(const ASTNode& init_expr, const SemanticConstructorSelectionDetails& details,
	CanonicalTypeId source_type_id, CanonicalTypeId target_type_id, ValueCategory source_category, TypeId owner_type_id, SourceLocation use_location) {
	if (!init_expr.is<ExpressionNode>() || details.winner == nullptr) {
		return;
	}
	auto& results = requireFrontendContext().semanticExpressionResults();
	SemanticSlot slot = getSlot(init_expr).value_or(SemanticSlot{});
	if (!slot.has_type()) {
		slot.type_id = target_type_id ? target_type_id : source_type_id;
	}
	SemanticExprInfo result;
	result.type_id = slot.type_id;
	result.value_category = slot.value_category;
	result.source_value_category = source_category;
	result.cast_info_index = slot.cast_info_index;
	result.flags = SemanticExprFlags::IsResultPublished | SemanticExprFlags::IsInitializerConstructorPublished;
	if (!slot.expression_result_id) {
		slot.expression_result_id = results.publish(result);
		setSlot(init_expr, slot);
	} else {
		SemanticExprInfo* existing = beginExpressionRecordMutation(slot.expression_result_id);
		if (existing == nullptr) {
			return;
		}
		// Keep the expression's other published flags and named-storage fact; the
		// general type, category, and cast stay in sync with the slot so later
		// setSlot calls do not drop the constructor authority merely because this
		// expression was re-normalized.
		result.addressability = existing->addressability;
		result.initializer_constructor_cast_info_index = existing->initializer_constructor_cast_info_index;
		result.throw_operand_type_id = existing->throw_operand_type_id;
		result.throw_operand_cv = existing->throw_operand_cv;
		result.flags = existing->flags | SemanticExprFlags::IsInitializerConstructorPublished;
		*existing = result;
	}
	requireFrontendContext().constructorSelectionFacts().publish(
		makeConstructorSelectionFact(details, slot.expression_result_id, source_type_id, target_type_id, source_category, owner_type_id, use_location));
}

const ConstructorDeclarationNode* SemanticAnalysis::selectSameTypeConstructorForClass(const StructTypeInfo& struct_info,
	ValueCategory source_category, CVQualifier source_cv, const Token& source_token, SemanticConstructorSelectionDetails& selection_details) {
	// The canonical TypeId is the class-level key. Without it there is no
	// authoritative candidate set, so report no winner instead of guessing from
	// member_functions declaration order.
	const TypeId owner_type_id = structuralTypeIdForStruct(struct_info);
	if (!owner_type_id || !struct_info.own_type_index_.has_value() || !struct_info.own_type_index_->is_valid()) {
		selection_details = SemanticConstructorSelectionDetails{};
		return nullptr;
	}
	const CanonicalTypeNode owner_node = requireFrontendContext().canonicalTypes().node(owner_type_id);
	if (owner_node.kind != CanonicalTypeKind::Record && owner_node.kind != CanonicalTypeKind::TemplateSpecialization) {
		selection_details = SemanticConstructorSelectionDetails{};
		return nullptr;
	}
	// A class descriptor's flat category is the structural projection of its
	// layout, so build the same-type argument from the class's own TypeIndex
	// instead of that projection. The canonical class identity gates the view.
	TypeSpecifierNode argument_type(*struct_info.own_type_index_, struct_info.sizeInBits().value, Token{}, source_cv, ReferenceQualifier::None);
	return rankSameTypeConstructorCandidates(struct_info, argument_type, source_category, true, source_token, selection_details);
}

const ConstructorDeclarationNode* SemanticAnalysis::selectSameTypeConstructorForInitializer(const ASTNode& init_expr,
	const StructTypeInfo& struct_info, ValueCategory source_category, CVQualifier source_cv, const Token& source_token,
	SemanticConstructorSelectionDetails& selection_details) {
	if (const SemanticConstructorSelectionFact* fact = findPublishedConstructorSelectionFact(init_expr);
		fact != nullptr && fact->winner != nullptr && struct_info.isOwnTypeIndex(sameTypeConstructorParameter(*fact->winner).type_index())) {
		selection_details = detailsFromFact(*fact);
		return fact->winner;
	}
	return selectSameTypeConstructorForClass(struct_info, source_category, source_cv, source_token, selection_details);
}

const CallArgReferenceBindingInfo* SemanticAnalysis::getCallRefBinding(const void* key, size_t arg_index) const {
	auto it = call_ref_bindings_.find(key);
	if (it == call_ref_bindings_.end() || arg_index >= it->second.size()) {
		return nullptr;
	}
	return &it->second[arg_index];
}


const CallArgReferenceBindingInfo* SemanticAnalysis::getCallExprRefBinding(const CallExprNode* key, size_t arg_index) const {
	return getCallRefBinding(static_cast<const void*>(key), arg_index);
}

bool SemanticAnalysis::tryResolveMemberAccessInfo(const MemberAccessNode& member_access,
												  ResolvedMemberAccessInfo& out_info) {
	const auto object_info = resolveMemberAccessObjectInfo(member_access);
	const TypeInfo* object_type_info = object_info ? object_info->object_type_info : nullptr;
	if (!object_type_info) {
		return false;
	}

	const StructTypeInfo* struct_info = object_type_info->getStructInfo();
	if (!struct_info) {
		return false;
	}

	const StringHandle member_name = member_access.member_token().handle();
	if (!member_name.isValid()) {
		throw InternalError("Member token handle was not interned for '" + std::string(member_access.member_name()) + "'");
	}

	auto tryFillResolvedInfo = [&](const StructTypeInfo* owner_struct, const StructMember* member) -> bool {
		if (!owner_struct || !member) {
			return false;
		}

		const auto& members = owner_struct->members;
		const StructMember* members_begin = members.data();
		const StructMember* members_end = members_begin + members.size();
		// The lazy resolver returns raw StructMember pointers, so validate that the
		// pointer still belongs to the owning member array before computing the index.
		if (member < members_begin || member >= members_end) {
			throw InternalError("Resolved member access did not point at an owner member");
		}
		if (!owner_struct->own_type_index_.has_value()) {
			throw InternalError("Resolved member access owner struct is missing own_type_index_");
		}
		out_info.owner_type_index = *owner_struct->own_type_index_;
		out_info.member_index = static_cast<size_t>(member - members_begin);
		return true;
	};

	if (auto member_result = FlashCpp::gLazyMemberResolver.resolve(object_type_info->type_index_, member_name)) {
		return tryFillResolvedInfo(member_result.owner_struct, member_result.member);
	}

	for (size_t member_index = 0; member_index < struct_info->members.size(); ++member_index) {
		if (struct_info->members[member_index].name != member_name) {
			continue;
		}
		return tryFillResolvedInfo(struct_info, &struct_info->members[member_index]);
	}

	return false;
}

std::optional<SemanticAnalysis::ResolvedMemberAccessObjectInfo> SemanticAnalysis::resolveMemberAccessObjectInfo(
	const MemberAccessNode& member_access) {
	const CanonicalTypeId object_type_id = inferExpressionType(member_access.object());
	if (!object_type_id) {
		return std::nullopt;
	}

	ResolvedMemberAccessObjectInfo result;
	result.object_desc = type_context_.get(object_type_id);
	if (member_access.is_arrow()) {
		// [expr.ref]: E1->E2 is (*(E1)).E2. The object type is the builtin *
		// pointee, re-exported so a later intern cannot republish the operand
		// pointer or array. A remaining pointer or array is not a class.
		const std::optional<CanonicalTypeDesc> peeled = canonicalBuiltinIndirection(result.object_desc);
		if (!peeled.has_value()) {
			return std::nullopt;
		}
		result.object_desc = *peeled;
		if (result.object_desc.structural_type_id) {
			CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
			const CanonicalTypeNode node = nodeUnderQualifiersAndReferences(table, result.object_desc.structural_type_id);
			if (node.kind == CanonicalTypeKind::Pointer || node.kind == CanonicalTypeKind::Array ||
				node.kind == CanonicalTypeKind::MemberObjectPointer || node.kind == CanonicalTypeKind::MemberFunctionPointer) {
				return std::nullopt;
			}
		} else if (!result.object_desc.pointer_levels.empty() || !result.object_desc.array_dimensions.empty() ||
			result.object_desc.pointee_array_declarator || result.object_desc.has_unsized_outer_array_dimension) {
			return std::nullopt;
		}
	}

	if (result.object_desc.category() != TypeCategory::Struct &&
		result.object_desc.category() != TypeCategory::UserDefined) {
		return std::nullopt;
	}

	if (result.object_desc.category() == TypeCategory::UserDefined) {
		const ResolvedAliasTypeInfo alias_info = resolveAliasTypeInfo(result.object_desc.type_index);
		result.object_type_info = alias_info.terminal_type_info;
	}
	if (!result.object_type_info) {
		result.object_type_info = tryGetTypeInfo(result.object_desc.type_index);
	}
	if (!result.object_type_info) {
		return std::nullopt;
	}

	return result;
}

const SemanticExprInfo* SemanticAnalysis::findUsablePublishedResult(ExprId id, SemanticExprFlags required_flag) const {
	const SemanticExprInfo* published = requireFrontendContext().semanticExpressionResults().find(id);
	if (published == nullptr || !hasFlag(published->flags, required_flag)) {
		return nullptr;
	}
	// TypeContext::get() asserts on an out-of-range id in debug builds, while
	// MSVC release builds silently read past the table. A slot may carry an
	// ExprId from another context, so neither the record nor its type id is
	// trustworthy without this check.
	if (published->type_id && published->type_id.value > type_context_.size()) {
		return nullptr;
	}
	return published;
}

const SemanticLambdaConversionFact* SemanticAnalysis::getPublishedLambdaClosureConversion(const ASTNode& node) const {
	if (!node.is<ExpressionNode>()) {
		return nullptr;
	}
	const auto slot = getSlot(node);
	if (!slot.has_value() || !slot->expression_result_id) {
		return nullptr;
	}
	const SemanticExprInfo* published = findUsablePublishedResult(slot->expression_result_id, SemanticExprFlags::IsLambdaConversionPublished);
	if (published == nullptr) {
		return nullptr;
	}
	const SemanticLambdaConversionFact* fact = requireFrontendContext().lambdaConversionFacts().find(slot->expression_result_id);
	if (fact == nullptr || fact->expression != slot->expression_result_id || !fact->closure_type_id) {
		return nullptr;
	}
	return fact;
}

const SemanticLambdaConversionFact* SemanticAnalysis::findPublishedLambdaClosureConversion(TypeIndex closure_type_index) const {
	if (!closure_type_index.is_valid()) {
		return nullptr;
	}
	const SemanticLambdaConversionFact* fact = requireFrontendContext().lambdaConversionFacts().findByClosureTypeIndex(closure_type_index,
		[this, closure_type_index](const SemanticLambdaConversionFact& candidate) {
			if (!hasFlag(candidate.flags, LambdaConversionFlags::IsCaptureless) || !candidate.closure_type_id ||
				!candidate.function_pointer_type_id || type_context_.find(candidate.function_pointer_type_id) == nullptr) {
				return false;
			}
			const CanonicalTypeDesc* closure_desc = type_context_.find(candidate.closure_type_id);
			return closure_desc != nullptr && closure_desc->type_index == closure_type_index;
		});
	if (fact == nullptr) {
		return nullptr;
	}
	// The slot may now carry the converted function-pointer type; the fact
	// still describes the source closure that produced the conversion.
	const SemanticExprInfo* published = findUsablePublishedResult(fact->expression, SemanticExprFlags::IsLambdaConversionPublished);
	if (published == nullptr) {
		return nullptr;
	}
	return fact;
}

void SemanticAnalysis::invalidatePublishedResultsAfter(ExprId mark) {
	const auto clear_stale = [mark](ExprId& id) {
		if (id && id.value > mark.value) {
			id = {};
		}
	};
	for (auto& entry : resolved_qualified_identifier_table_) {
		clear_stale(entry.second.addressability_result_id);
	}
	requireFrontendContext().constructorSelectionFacts().eraseAfter(mark);
	requireFrontendContext().comparisonRewriteFacts().eraseAfter(mark);
	requireFrontendContext().staticMemberQueryFacts().eraseAfter(mark);
	requireFrontendContext().newExpressionFacts().eraseAfter(mark);
	requireFrontendContext().newExpressionInitializerFacts().eraseAfter(mark);
}

void SemanticAnalysis::retirePublishedResult(ExprId id) {
	if (!id) {
		return;
	}
	SemanticExprInfo* published = beginExpressionRecordMutation(id);
	if (published != nullptr) {
		// The arena is append-only, so a retired record stays at its index. Clearing
		// its authority flags makes it inert without ever dereferencing a stale id.
		published->flags = clearFlag(published->flags, SemanticExprFlags::IsResultPublished);
		published->flags = clearFlag(published->flags, SemanticExprFlags::IsOperatorResultPublished);
		published->flags = clearFlag(published->flags, SemanticExprFlags::IsInitializerConstructorPublished);
		published->flags = clearFlag(published->flags, SemanticExprFlags::IsAddressabilityPublished);
		published->flags = clearFlag(published->flags, SemanticExprFlags::IsThrowOperandPublished);
		published->flags = clearFlag(published->flags, SemanticExprFlags::IsLambdaConversionPublished);
		published->flags = clearFlag(published->flags, SemanticExprFlags::IsComparisonRewritePublished);
		published->type_id = {};
		published->cast_info_index = {};
		published->initializer_constructor_cast_info_index = {};
		published->throw_operand_type_id = {};
		published->throw_operand_cv = CVQualifier::None;
		published->addressability = {};
	} else {
		return;
	}
	requireFrontendContext().binaryOperationFacts().erase(id);
	requireFrontendContext().comparisonRewriteFacts().erase(id);
	requireFrontendContext().constructorSelectionFacts().erase(id);
	requireFrontendContext().lambdaConversionFacts().erase(id);
	requireFrontendContext().staticMemberQueryFacts().erase(id);
	requireFrontendContext().newExpressionFacts().erase(id);
	requireFrontendContext().newExpressionInitializerFacts().erase(id);
}

void SemanticAnalysis::setSlotBySyntaxHandle(const void* handle, const SemanticSlot& slot) {
	if (handle == nullptr) {
		throw InternalError("semantic slot: null expression syntax handle");
	}
	auto& results = requireFrontendContext().semanticExpressionResults();
	const auto it = expression_handle_bridge_.find(handle);
	const bool had_previous = it != expression_handle_bridge_.end();
	const ExprId current_id = had_previous ? it->second : ExprId{};
	SemanticSlot stored = slot;
	if (!stored.expression_result_id) {
		// A refresh (type annotation, conversion, cast selection) keeps the record
		// this handle already resolves to instead of minting a second identity.
		stored.expression_result_id = current_id;
	}
	bool published_new_record = false;
	if (!stored.expression_result_id || results.find(stored.expression_result_id) == nullptr) {
		// The first annotation for a handle, or a stale handle from another arena,
		// needs a fresh pinned record. No semantic value is stored in the bridge.
		SemanticExprInfo info;
		info.type_id = slot.type_id;
		info.cast_info_index = slot.cast_info_index;
		info.value_category = slot.value_category;
		stored.expression_result_id = results.publish(info);
		published_new_record = true;
	}
	if (current_id && current_id != stored.expression_result_id) {
		// A genuinely different result replaces the old handle. retirePublishedResult
		// journals the old record before retiring it so rollback can restore it and
		// no authority lingers unreachable.
		retirePublishedResult(current_id);
	}
	if (!had_previous || current_id != stored.expression_result_id) {
		ExpressionSlotJournalEntry entry;
		entry.handle = handle;
		entry.previous_id = current_id;
		entry.had_previous = had_previous;
		expression_slot_journal_.push_back(entry);
		expression_handle_bridge_[handle] = stored.expression_result_id;
	}
	SemanticExprInfo* published = results.findMutable(stored.expression_result_id);
	if (published == nullptr) {
		return;
	}
	const bool slot_type_is_local = stored.type_id && stored.type_id.value <= type_context_.size();
	const bool fields_differ = published->type_id != stored.type_id || published->cast_info_index != stored.cast_info_index ||
		published->value_category != stored.value_category;
	if (!published_new_record && (!slot_type_is_local || fields_differ)) {
		journalExpressionRecordMutation(stored.expression_result_id, *published);
	}
	if (!slot_type_is_local) {
		published->flags = clearFlag(published->flags, SemanticExprFlags::IsResultPublished);
	}
	if (fields_differ) {
		// A conversion refreshes the converted type, cast, and category but
		// never changes the expression's own category, so the published result
		// stays authoritative and its source category remains valid. Dedicated
		// publishers re-establish the operator, constructor, or throw-operand
		// flag when their fact still applies to the refreshed slot. The closure
		// conversion fact describes the source closure, not the converted type,
		// so it survives this refresh like a resolution-time addressability fact.
		published->type_id = slot_type_is_local ? stored.type_id : CanonicalTypeId{};
		published->cast_info_index = stored.cast_info_index;
		published->value_category = stored.value_category;
		published->flags = clearFlag(published->flags, SemanticExprFlags::IsOperatorResultPublished);
		published->flags = clearFlag(published->flags, SemanticExprFlags::IsInitializerConstructorPublished);
		published->flags = clearFlag(published->flags, SemanticExprFlags::IsThrowOperandPublished);
		published->flags = clearFlag(published->flags, SemanticExprFlags::IsComparisonRewritePublished);
		published->initializer_constructor_cast_info_index = {};
		published->throw_operand_type_id = {};
		published->throw_operand_cv = CVQualifier::None;
		requireFrontendContext().constructorSelectionFacts().erase(stored.expression_result_id);
		requireFrontendContext().comparisonRewriteFacts().erase(stored.expression_result_id);
		// Allocation facts describe the new-expression's own allocated object,
		// not its converted result: a later cast or value-category refresh must
		// not drop them. Rollback and re-normalization are the invalidation
		// points for this table.
	}
}

void SemanticAnalysis::setSlot(const ASTNode& node, const SemanticSlot& slot) {
	if (!node.is<ExpressionNode>()) {
		throw InternalError("semantic slot: node is not an expression");
	}
	setSlotBySyntaxHandle(static_cast<const void*>(&node.as<ExpressionNode>()), slot);
}

CastInfoIndex SemanticAnalysis::allocateCastInfo(const ImplicitCastInfo& info) {
	cast_info_table_.push_back(info);
	stats_.cast_infos_allocated++;
	// CastInfoIndex is 1-based; 0 is the "no cast" sentinel
	return CastInfoIndex{static_cast<uint16_t>(cast_info_table_.size())};
}

// A data-member pointer's compatibility projection spells its pointee category
// plus one pointer level, so a conversion recorded against that projection is
// indistinguishable from a scalar conversion of the member offset. Record both
// ends of a member-pointer standard conversion at the member-pointer category
// itself: the conversion then operates on the member-pointer value, and codegen
// copies/adjusts the 64-bit offset instead of converting it as its pointee.
CanonicalTypeId SemanticAnalysis::memberPointerConversionRecordTypeId(CanonicalTypeId type_id) {
	if (!type_id) {
		return type_id;
	}
	const CanonicalTypeDesc desc = type_context_.get(type_id);
	const CanonicalTypeImport imported = tryImportCanonicalTypeDesc(desc);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return type_id;
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const auto [unqualified, cv] = stripCanonicalTopCv(table, imported.type);
	if (table.node(unqualified).kind != CanonicalTypeKind::MemberObjectPointer) {
		return type_id;
	}
	if (desc.category() == TypeCategory::MemberObjectPointer && desc.structural_type_id == imported.type) {
		return type_id;
	}
	CanonicalTypeDesc record;
	record.type_index = nativeTypeIndex(TypeCategory::MemberObjectPointer);
	record.base_cv = cv;
	record.flags = CanonicalTypeFlags::MemberPointerValue;
	record.structural_type_id = imported.type;
	return type_context_.intern(record);
}

CastInfoIndex SemanticAnalysis::allocateNonUserDefinedCastInfo(CanonicalTypeId source_type_id,
															   CanonicalTypeId target_type_id,
															   StandardConversionKind cast_kind) {
	ImplicitCastInfo cast_info;
	cast_info.source_type_id = memberPointerConversionRecordTypeId(source_type_id);
	cast_info.target_type_id = memberPointerConversionRecordTypeId(target_type_id);
	cast_info.cast_kind = cast_kind;
	cast_info.value_category_after = ValueCategory::PRValue;
	return allocateCastInfo(cast_info);
}

// --- Scope tracking ---

void SemanticAnalysis::pushScope() {
	scope_stack_.emplace_back();
}

void SemanticAnalysis::popScope() {
	if (!scope_stack_.empty())
		scope_stack_.pop_back();
}

void SemanticAnalysis::addLocalType(StringHandle name, CanonicalTypeId type_id) {
	if (!scope_stack_.empty())
		scope_stack_.back()[name] = type_id;
}

CanonicalTypeId SemanticAnalysis::lookupLocalType(StringHandle name) const {
	for (auto it = scope_stack_.rbegin(); it != scope_stack_.rend(); ++it) {
		auto found = it->find(name);
		if (found != it->end())
			return found->second;
	}
	return {};
}

bool SemanticAnalysis::currentFunctionParameterIsByValue(const IdentifierNode& identifier) const {
	if (current_function_stack_.empty()) {
		return false;
	}
	for (const ASTNode& parameter_node : current_function_stack_.back()->parameter_nodes()) {
		if (!parameter_node.is<DeclarationNode>()) {
			continue;
		}
		const DeclarationNode& parameter = parameter_node.as<DeclarationNode>();
		if (parameter.identifier_token().value() != identifier.name()) {
			continue;
		}
		const TypeSpecifierNode& parameter_type = parameter.type_specifier_node();
		return !parameter_type.is_reference() && !parameter_type.is_rvalue_reference();
	}
	return false;
}

bool SemanticAnalysis::namesNrvoCandidate(const IdentifierNode& identifier) const {
	if (function_parameter_scope_stack_.empty()) {
		return lookupLocalType(identifier.getOrInternNameHandle()).value != 0;
	}
	const StringHandle name = identifier.getOrInternNameHandle();
	// Find the innermost binding, then check whether it is a parameter binding.
	for (size_t scope_index = scope_stack_.size(); scope_index-- > 0;) {
		if (scope_stack_[scope_index].find(name) == scope_stack_[scope_index].end()) {
			continue;
		}
		return scope_index != function_parameter_scope_stack_.back();
	}
	return false;
}

std::optional<CanonicalTypeDesc> SemanticAnalysis::resolveDependentMemberTypeBinding(const StructMember& member) const {
	const TypeInfo* member_type_info = tryGetTypeInfo(member.type_index);
	if (member_type_info == nullptr || !member_type_info->isDependentPlaceholder() || !member_type_info->name().isValid()) {
		return std::nullopt;
	}
	const CanonicalTypeId bound_id = lookupLocalType(member_type_info->name());
	if (!bound_id || bound_id.value > type_context_.size()) {
		return std::nullopt;
	}
	return type_context_.get(bound_id);
}

CanonicalTypeDesc SemanticAnalysis::materializeMemberTypeDesc(const StructMember& member, CVQualifier object_cv) const {
	CanonicalTypeDesc desc = canonicalTypeDescFromStructMember(member, object_cv);
	if (member.pointer_depth == 0 && !desc.structural_type_id && !member.is_array &&
		member.reference_qualifier == ReferenceQualifier::None) {
		if (std::optional<CanonicalTypeDesc> bound = resolveDependentMemberTypeBinding(member); bound.has_value()) {
			CanonicalTypeDesc resolved = *bound;
			resolved.base_cv |= desc.base_cv;
			return resolved;
		}
	}
	return desc;
}

CanonicalTypeId SemanticAnalysis::inferResolvedSymbolType(const ASTNode& symbol) {
	const DeclarationNode* decl = nullptr;
	if (symbol.is<DeclarationNode>()) {
		decl = &symbol.as<DeclarationNode>();
	} else if (symbol.is<VariableDeclarationNode>()) {
		decl = &symbol.as<VariableDeclarationNode>().declaration();
	}

	if (decl) {
		const ASTNode type_node = decl->type_node();
		if (!type_node.has_value() || !type_node.is<TypeSpecifierNode>()) {
			return {};
		}

		TypeSpecifierNode type = type_node.as<TypeSpecifierNode>();
		applyDeclarationArrayBoundsToTypeSpec(*decl, type, *this);
		return canonicalizeType(type);
	}

	if (symbol.is<FunctionDeclarationNode>()) {
		const auto& func = symbol.as<FunctionDeclarationNode>();
		return canonicalizeType(FlashCpp::ParserFunctionTypeHelpers::buildFunctionTypeFromFunctionDeclaration(func));
	}

	return {};
}

CanonicalTypeId SemanticAnalysis::inferStaticMemberTypeFromContext(const IdentifierNode& identifier) {
	const MemberContext* member_context = getCurrentMemberContext();
	if (!member_context || !member_context->type_index.is_valid()) {
		return {};
	}

	const StructTypeInfo* current_struct_info = tryGetStructTypeInfo(member_context->type_index);
	if (!current_struct_info) {
		return {};
	}

	const StringHandle member_name = identifier.getOrInternNameHandle();
	parser().templateEngine().instantiateLazyStaticMember(current_struct_info->name, member_name);
	auto [static_member, owner_struct] = current_struct_info->findStaticMemberRecursive(member_name);
	if (static_member && owner_struct) {
		return type_context_.intern(canonicalTypeDescFromStaticMember(*static_member));
	}

	return {};
}

CanonicalTypeId SemanticAnalysis::inferStaticMemberFunctionTypeFromContext(const IdentifierNode& identifier) {
	const MemberContext* member_context = getCurrentMemberContext();
	if (!member_context || !member_context->type_index.is_valid()) {
		return {};
	}

	const StructTypeInfo* current_struct_info = tryGetStructTypeInfo(member_context->type_index);
	if (!current_struct_info) {
		return {};
	}

	const StringHandle member_name = identifier.getOrInternNameHandle();
	const auto member_function_result = current_struct_info->findMemberFunctionRecursive(member_name);
	const StructMemberFunction* member_function = member_function_result.first;
	if (!member_function) {
		return {};
	}

	const FunctionDeclarationNode* function_decl =
		getCallTargetFunctionCandidate(member_function->function_decl);
	if (!function_decl || !function_decl->is_static()) {
		return {};
	}

	return canonicalizeType(FlashCpp::ParserFunctionTypeHelpers::buildFunctionTypeFromFunctionDeclaration(*function_decl));
}

// --- Expression type inference ---

CanonicalTypeId SemanticAnalysis::inferExpressionResultCallType(const CallExprNode& call) {
	// The parser represents calls through expression results as synthetic
	// operator() members. Walk uncached receiver calls without native recursion;
	// their placeholder return declarations do not describe the callable result.
	std::vector<const CallExprNode*> pending{&call};
	ASTNode receiver = call.receiver();
	while (receiver.is<CallExprNode>() && isExpressionResultCall(receiver.as<CallExprNode>())) {
		const auto slot = getSlot(receiver);
		if (slot.has_value() && slot->has_type()) {
			break;
		}
		const CallExprNode& receiver_call = receiver.as<CallExprNode>();
		pending.push_back(&receiver_call);
		receiver = receiver_call.receiver();
	}
	CanonicalTypeId result = inferExpressionType(receiver);
	for (size_t index = pending.size(); result && index-- > 0;) {
		const CanonicalTypeDesc& receiver_type = type_context_.get(result);
		if (!receiver_type.function_signature.has_value()) {
			return {};
		}
		const TypeSpecifierNode return_type = FlashCpp::ParserFunctionTypeHelpers::getReturnTypeFromFunctionSignature(
			*receiver_type.function_signature, pending[index]->called_from());
		result = canonicalizeType(return_type);
	}
	return result;
}

CanonicalTypeId SemanticAnalysis::inferExpressionType(const ASTNode& node) {
	if (!node.has_value())
		return {};

	if (node.is<ExpressionNode>()) {
		const auto& expr = node.as<ExpressionNode>();
		const MemberContext* member_context = getCurrentMemberContext();
		const IdentifierNode* identifier = std::get_if<IdentifierNode>(&expr);
		const bool bypass_slot_cache =
			(identifier != nullptr || std::holds_alternative<MemberAccessNode>(expr)) &&
			member_context && member_context->has_implicit_this && member_context->type_index.is_valid();

		if (identifier) {
			if (identifier->name() != "this"sv) {
				// Keep ordinary local/parameter lookup ahead of the member-context
				// slot-cache bypass so shadowing locals still win over implicit-this
				// member names in instantiated member bodies.
				if (const CanonicalTypeId local_id = lookupLocalType(identifier->nameHandle()); local_id.value != 0) {
					return local_id;
				}
			}
		}

		if (!bypass_slot_cache) {
			if (auto slot = getSlot(node); slot.has_value() && slot->has_type()) {
				return slot->type_id;
			}
		}

		return std::visit([this, &node](const auto& e) -> CanonicalTypeId {
			using T = std::decay_t<decltype(e)>;
			if constexpr (std::is_same_v<T, NumericLiteralNode>) {
				CanonicalTypeDesc desc;
				desc.type_index = nativeTypeIndex(e.type());
				return type_context_.intern(desc);
			} else if constexpr (std::is_same_v<T, BoolLiteralNode>) {
				CanonicalTypeDesc desc;
				desc.type_index = nativeTypeIndex(TypeCategory::Bool);
				return type_context_.intern(desc);
			} else if constexpr (std::is_same_v<T, IdentifierNode>) {
				if (e.name() == "this"sv) {
					const MemberContext* this_member_ctx = getCurrentMemberContext();
					if (!this_member_ctx ||
						!this_member_ctx->has_implicit_this ||
						!this_member_ctx->type_index.is_valid()) {
						return {};
					}

					CanonicalTypeDesc desc;
					desc.type_index = this_member_ctx->type_index;
					desc.base_cv = this_member_ctx->this_base_cv;
					desc.pointer_levels.push_back(PointerLevel{CVQualifier::None});
					return type_context_.intern(desc);
				}

				const CanonicalTypeId local_id = lookupLocalType(e.nameHandle());
				if (local_id)
					return local_id;
				if (const CanonicalTypeId synthesized_local_id = getCodegenSynthesizedLocalType(e.nameHandle())) {
					return synthesized_local_id;
				}

				auto lookup_bound_symbol = [&]() -> std::optional<ASTNode> {
					if (e.resolved_name().isValid()) {
						auto resolved_symbol = symbols_.lookup(e.resolved_name());
						if (resolved_symbol.has_value()) {
							return resolved_symbol;
						}
					}
					return symbols_.lookup(e.nameHandle());
				};

				if (auto symbol = lookup_bound_symbol(); symbol.has_value()) {
					if (const CanonicalTypeId symbol_type_id = inferResolvedSymbolType(*symbol)) {
						return symbol_type_id;
					}
				}

				// C++20 [basic.lookup.unqual]: a function body can refer to names in
				// its declaration namespace and each enclosing namespace. The sema-local
				// scope stack contains parameters and locals, while namespace declarations
				// live in the global symbol table's qualified registry.
				NamespaceHandle lookup_namespace = current_definition_namespace_;
				while (lookup_namespace.isValid()) {
					if (auto namespace_symbol = symbols_.lookup_qualified(lookup_namespace, e.nameHandle());
						namespace_symbol.has_value()) {
						if (const CanonicalTypeId symbol_type_id = inferResolvedSymbolType(*namespace_symbol)) {
							return symbol_type_id;
						}
					}
					if (lookup_namespace.isGlobal()) {
						break;
					}
					lookup_namespace = gNamespaceRegistry.getParent(lookup_namespace);
				}

			if (e.binding() == IdentifierBinding::StaticMember) {
				if (const CanonicalTypeId static_member_type_id = inferStaticMemberTypeFromContext(e)) {
					return static_member_type_id;
				}
				if (const CanonicalTypeId static_member_function_type_id =
						inferStaticMemberFunctionTypeFromContext(e)) {
					return static_member_function_type_id;
				}
			}

				// Phase 6: move NonStaticMember sema-owned resolution before parser
				// fallback so sema resolves implicit this->member types without
				// needing parser_.get_expression_type for that binding category.
				if (auto member_result = tryResolveIdentifierMember(e); member_result.has_value()) {
					return type_context_.intern(materializeMemberTypeDesc(*member_result->member, CVQualifier::None));
				}

				// Phase 6: the parser_.get_expression_type fallback is now removed.
				// After moving NonStaticMember resolution ahead and adding static
				// member / member function inference for MemberAccessNode, no test
				// exercises this path; returning empty is safe and matches the plan's
				// Phase 3 goal of eliminating all parser type queries from sema.
				return {};
			} else if constexpr (std::is_same_v<T, TemplateParameterReferenceNode>) {
				const CanonicalTypeId param_id = lookupLocalType(e.param_name());
				if (param_id)
					return param_id;
				// Phase 5 (boundary plan Workstream 2): after Phase 3, outer-template bindings
				// are seeded for all instantiated function/lambda/struct/variable bodies, so
				// this path indicates either a not-yet-migrated context or a valid unsupported
				// template form. Log at Debug level to make unresolved cases observable.
				FLASH_LOG(Templates, Trace,
						  "SemanticAnalysis: TemplateParameterReferenceNode '",
						  StringTable::getStringView(e.param_name()),
						  "' not resolved via sema-owned scope — returning empty type");
				return {};
			} else if constexpr (std::is_same_v<T, FoldExpressionNode>) {
				// Phase 4: unreachable after pre-sema boundary check.
				throw InternalError(
					"FoldExpressionNode reached SemanticAnalysis::inferExpressionType after post-parse boundary enforcement");
			} else if constexpr (std::is_same_v<T, PackExpansionExprNode>) {
				// PackExpansionExprNode in a function body: occurs legitimately
				// for template member functions with unresolved variadic params.
				// Return empty type; will be resolved when function is instantiated.
				(void)e;
			} else if constexpr (std::is_same_v<T, MemberAccessNode>) {
				// Phase 6: parser_.get_expression_type fallback removed.
				// Sema now resolves data members, static members, and member
				// functions entirely through its own type infrastructure.
				const ResolvedMemberAccessQueryResult member_access_query = getResolvedMemberAccessQuery(&e);
				const auto object_info = resolveMemberAccessObjectInfo(e);
				if (!object_info.has_value()) {
					return {};
				}

				// Prefer sema query-state payload in finalized/normalized-sensitive
				// paths so callers can distinguish absent from not-yet-analyzed.
				if (member_access_query.hasValue()) {
					return type_context_.intern(materializeMemberTypeDesc(*member_access_query.member, object_info->object_desc.base_cv));
				}

				// Fallback for pre-analysis flows where this path may run before
				// expression normalization has visited the MemberAccessNode.
				if (member_access_query.state == ResolvedMemberAccessQueryResult::State::NotYetAnalyzed) {
					const StructTypeInfo* owner_struct_info = nullptr;
					const StructMember* member = nullptr;
					if (resolveOrGetMemberAccess(e, owner_struct_info, member)) {
						return type_context_.intern(materializeMemberTypeDesc(*member, object_info->object_desc.base_cv));
					}
				}

				// When data member resolution fails, try static members and
				// member functions so sema can type the access without parser
				// fallback.
				const StructTypeInfo* struct_info = object_info->object_type_info->getStructInfo();
				if (struct_info) {
					const StringHandle member_name_handle = e.member_token().handle();
					// Try static members (recursively through base classes).
					auto [found_static, owner_struct] = struct_info->findStaticMemberRecursive(member_name_handle);
					if (found_static) {
						return type_context_.intern(canonicalTypeDescFromStaticMember(*found_static));
					}
					// Try member functions — return the return type of the first
					// overload matching by name. The call-site (CallExprNode)
					// handles full overload resolution; here we only need the
					// result type for expressions like &obj.method or simple
					// non-call member-function references.
					const auto member_function_result = struct_info->findMemberFunctionRecursive(member_name_handle);
					if (const StructMemberFunction* member_function = member_function_result.first) {
						if (const FunctionDeclarationNode* func = getCallTargetFunctionCandidate(member_function->function_decl)) {
							const ASTNode ret_type_node = func->decl_node().type_node();
							if (ret_type_node.has_value() && ret_type_node.is<TypeSpecifierNode>()) {
								TypeSpecifierNode return_type = ret_type_node.as<TypeSpecifierNode>();
								if (object_info->object_desc.type_index.is_valid()) {
									return_type = resolveTypeSpecifierForSelfReference(return_type, object_info->object_desc.type_index);
								}
								return canonicalizeType(return_type);
							}
						}
					}
				}

				return {};
			} else if constexpr (std::is_same_v<T, PointerToMemberAccessNode>) {
				CanonicalTypeId member_pointer_type_id = inferExpressionType(e.member_pointer());
				if (!member_pointer_type_id) {
					return {};
				}

				CanonicalTypeDesc result_desc = type_context_.get(member_pointer_type_id);
				// [expr.mptr.oper]: the result is the designated member. Walk a reference
				// wrapper because member-function publication stores one. A published
				// member pointer adopts that pointee. A pointer with no structural
				// pointee still peels one flat level.
				const DataMemberPointerAccessPlan* plan = getDataMemberPointerAccessPlan(e);
				TypeId pointee = plan ? plan->member_pointee : TypeId{};
				if (!pointee && result_desc.structural_type_id) {
					CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
					const CanonicalTypeNode member_node = nodeUnderQualifiersAndReferences(table, result_desc.structural_type_id);
					const bool member_pointer = member_node.kind == CanonicalTypeKind::MemberObjectPointer || member_node.kind ==
						CanonicalTypeKind::MemberFunctionPointer;
					if (member_pointer) {
						pointee = member_node.child;
					}
				}
				if (pointee) {
					result_desc = adoptPublishedStructuralType(result_desc, pointee);
				} else if (!result_desc.pointer_levels.empty()) {
					result_desc.pointer_levels.pop_back();
				}
				if (!result_desc.function_signature.has_value() &&
					result_desc.ref_qualifier == ReferenceQualifier::None) {
					switch (inferExpressionValueCategory(node)) {
						case ValueCategory::LValue:
							result_desc.ref_qualifier = ReferenceQualifier::LValueReference;
							break;
						case ValueCategory::XValue:
							result_desc.ref_qualifier = ReferenceQualifier::RValueReference;
							break;
						case ValueCategory::PRValue:
							break;
						default:
							throw InternalError("Unexpected pointer-to-member value category");
					}
				}
				return type_context_.intern(result_desc);
			} else if constexpr (std::is_same_v<T, ArraySubscriptNode>) {
				// If sema resolved this subscript to operator[], return the operator[]'s return type.
				const ResolvedFunctionQueryResult op_subscript_query = getResolvedOpSubscriptQuery(&e);
				if (op_subscript_query.hasValue()) {
					const FunctionDeclarationNode* op_subscript = op_subscript_query.function;
					const ASTNode& ret_type_node = op_subscript->decl_node().type_node();
					if (ret_type_node.is<TypeSpecifierNode>())
						return canonicalizeType(ret_type_node.as<TypeSpecifierNode>());
					return {};
				}
				// Only the operand roles determine the built-in result type.
				const CanonicalTypeId first_type_id = inferExpressionType(e.left_expr());
				const CanonicalTypeId second_type_id = inferExpressionType(e.right_expr());
				if (!first_type_id || !second_type_id)
					return {};
				const auto& first_desc = type_context_.get(first_type_id);
				CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
				const bool first_is_index = isCanonicalSubscriptIndex(canonical_types, first_desc);
				const CanonicalTypeId array_type_id = first_is_index ? second_type_id : first_type_id;
				const CanonicalTypeDesc& array_desc = type_context_.get(array_type_id);
				if (const auto subscript_slot = getSlotBySyntaxHandle(&e); subscript_slot.has_value() && subscript_slot->has_type()) {
					return subscript_slot->type_id;
				}
				const ASTNode& array_operand = first_is_index ? e.right_expr() : e.left_expr();
				if (array_desc.category() == TypeCategory::Struct && array_desc.pointer_levels.empty() && array_desc.array_dimensions.empty() &&
					!isCanonicalArrayOrPointer(canonical_types, array_desc.structural_type_id)) {
					const auto conversion = selectBuiltinSubscriptConversion(array_desc, inferExpressionValueCategory(array_operand),
						FunctionTemplateInstantiation::SignatureOnly);
					if (conversion && !conversion->selection.ambiguous) {
						const CanonicalTypeId pointer = type_context_.intern(adoptPublishedStructuralType(array_desc, conversion->pointer_type));
						return structPointerConversionElementType(pointer);
					}
				}
				if (array_desc.structural_type_id) {
					TypeId element_type_id = array_desc.structural_type_id;
					CVQualifier array_cv = CVQualifier::None;
					bool found_element_type = false;
					while (element_type_id) {
						const CanonicalTypeNode canonical_node = canonical_types.node(element_type_id);
						if (canonical_node.kind == CanonicalTypeKind::Qualified) {
							const CanonicalTypeNode child = canonical_types.node(canonical_node.child);
							if (child.kind == CanonicalTypeKind::Pointer) {
								element_type_id = child.child;
								found_element_type = true;
								break;
							}
							array_cv |= canonical_node.qualifiers;
							element_type_id = canonical_node.child;
							continue;
						}
						if (canonical_node.kind == CanonicalTypeKind::LValueReference ||
							canonical_node.kind == CanonicalTypeKind::RValueReference) {
							element_type_id = canonical_node.child;
							continue;
						}
						if (canonical_node.kind == CanonicalTypeKind::Pointer) {
							element_type_id = canonical_node.child;
							found_element_type = true;
							break;
						}
						if (canonical_node.kind == CanonicalTypeKind::Array) {
							element_type_id = canonical_node.child;
							if (array_cv != CVQualifier::None) {
								element_type_id = canonical_types.qualify(element_type_id, array_cv);
							}
							found_element_type = true;
							break;
						}
						return {};
					}
					if (found_element_type) {
						return type_context_.intern(adoptPublishedStructuralType(array_desc, element_type_id));
					}
					return {};
				}
				// Every projectable array/pointer shape now publishes structural
				// identity, so a descriptor that still claims one without it is a
				// publication defect rather than a reason to read the flat
				// projection.
				if (!array_desc.array_dimensions.empty() || !array_desc.pointer_levels.empty() || array_desc.pointee_array_declarator) {
					throw InternalError("subscript operand has no published structural identity");
				}
				// Plain type subscript — return base type.
				return array_type_id;
			} else if constexpr (std::is_same_v<T, UnaryOperatorNode>) {
				const std::string_view op = e.op();
				// Unary +, - and ~ apply integral promotion: types with rank < int become int.
				if (op == "+" || op == "-" || op == "~") {
					ensureUnaryArithmeticOperatorResolved(e);
					if (const FunctionDeclarationNode* function = e.resolved_arithmetic_operator()) {
						const TypeSpecifierNode return_type = resolveTypeSpecifierForSelfReference(function->decl_node().type_specifier_node(),
							function->access_owner_type_index());
						return canonicalizeType(return_type);
					}
					const CanonicalTypeId operand_id = inferExpressionType(e.get_operand());
					if (!operand_id)
						return {};
					const CanonicalTypeDesc& operand_desc = type_context_.get(operand_id);
					// Pointers, arrays, references, etc. don't support unary +/-/~ as
					// builtin operators. If the operand isn't a scalar arithmetic type
					// (or a small-int category that promotes to int), the result type
					// depends on a user-defined overload that this fast path does not
					// resolve. Returning {} keeps copy-init / overload-resolution
					// fallbacks correct (instead of synthesizing a placeholder
					// nativeTypeIndex(Struct) that doesn't match any real struct's
					// canonical id and therefore fools same-type comparisons).
					if (!operand_desc.pointer_levels.empty() || !operand_desc.array_dimensions.empty()) {
						return {};
					}
					// Resolve enum to underlying type
					const TypeCategory operand_cat = resolveEnumUnderlyingTypeCategory(operand_desc.type_index);
					const bool is_small_int =
						(isIntegralType(operand_cat) || operand_cat == TypeCategory::Bool) && get_integer_rank(operand_cat) < 3; // rank of int
					if (is_small_int) {
						CanonicalTypeDesc promoted;
						promoted.type_index = nativeTypeIndex(TypeCategory::Int);
						return type_context_.intern(promoted);
					}
					if (!is_standard_arithmetic_type(operand_cat)) {
						// Struct or other user-defined operand: actual result type
						// is determined by an overloaded operator that we don't
						// try to resolve here (enums were already collapsed to
						// their underlying integer type above).
						return {};
					}
					CanonicalTypeDesc result_desc;
					result_desc.type_index = nativeTypeIndex(operand_cat);
					return type_context_.intern(result_desc);
				}
				// Logical NOT always returns bool
				if (op == "!") {
					CanonicalTypeDesc desc;
					desc.type_index = nativeTypeIndex(TypeCategory::Bool);
					return type_context_.intern(desc);
				}
				// Prefix/postfix ++ and -- return the operand type
				if (op == "++" || op == "--") {
					return inferExpressionType(e.get_operand());
				}
				if (op == "&") {
					if (const FunctionDeclarationNode* addressed_function =
							e.resolved_addressed_function()) {
						TypeSpecifierNode addressed_type =
							addressed_function->is_member_function()
								? FlashCpp::ParserFunctionTypeHelpers::
									  buildMemberFunctionPointerTypeFromFunctionDeclaration(
										  *addressed_function)
								: FlashCpp::ParserFunctionTypeHelpers::
									  buildFunctionPointerTypeFromFunctionDeclaration(
										  *addressed_function);
						return canonicalizeType(addressed_type);
					}
					if (!e.is_builtin_addressof()) {
						if (const ResolvedUnaryOperatorCall* resolved_address =
								getResolvedUnaryAddressOfOperator(&e)) {
							const ASTNode return_type_node = resolved_address->function->decl_node().type_node();
							if (return_type_node.has_value() && return_type_node.is<TypeSpecifierNode>()) {
								return canonicalizeType(return_type_node.as<TypeSpecifierNode>());
							}
							return {};
						}
					}
					if (e.get_operand().template is<ExpressionNode>()) {
						const ExpressionNode& operand_expr = e.get_operand().template as<ExpressionNode>();
						if (const auto* qualified = std::get_if<QualifiedIdentifierNode>(&operand_expr)) {
							// A qualified-id naming a non-static data member is only
							// valid here as the operand of `&`, so ask the resolver to
							// consider data members instead of trusting the cached
							// value resolution (which classifies `S::member` as a
							// generic symbol and would hide the member-pointer type).
							auto resolved = tryResolveQualifiedIdentifier(*qualified, QualifiedDataMemberPolicy::Allow);
							if (resolved.has_value() &&
								resolved->kind == ResolvedQualifiedIdentifierInfo::Kind::NonStaticDataMember) {
								const TypeInfo* owner = tryGetTypeInfo(resolved->member_owner_type_index);
								if (!owner)
									return {};
								TypeSpecifierNode member_pointer(
									nativeTypeIndex(TypeCategory::MemberObjectPointer), SizeInBits{64},
									qualified->identifier_token(), CVQualifier::None,
									ReferenceQualifier::None);
								member_pointer.set_member_class_name(owner->name());
								tryBindPublishedMemberClassEntity(member_pointer);
								member_pointer.set_member_object_pointee(&resolved->type);
								return canonicalizeType(member_pointer);
							}
						}
					}
					const CanonicalTypeId operand_id = inferExpressionType(e.get_operand());
					if (!operand_id)
						return {};
					CanonicalTypeDesc result_desc = type_context_.get(operand_id);
					// [expr.unary.op]/3: & is applied to the undecayed lvalue, so an
					// array operand yields a pointer to that array. The result identity
					// is the canonical pointer; the flat fields are only the projection
					// intern refreshes.
					const TypeId operand_type = resolveUnaryOperandStructuralType(result_desc);
					if (!operand_type && result_desc.pointer_levels.empty() && descriptorHasProjectablePointerOrArray(result_desc)) {
						throw InternalError("address operand has no published structural identity");
					}
					if (operand_type) {
						CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
						const TypeId referent = canonicalReferentType(table, operand_type);
						if (!referent) {
							return {};
						}
						const CanonicalTypeNode referent_node = table.node(referent);
						if (referent_node.kind == CanonicalTypeKind::LValueReference || referent_node.kind == CanonicalTypeKind::RValueReference) {
							return {};
						}
						// base_cv is the object's cv. On a pointer it already qualifies
						// that pointer in the structural type; on an array or scalar it
						// is the element cv [dcl.array] and must be part of the pointee.
						TypeId pointed_to = referent;
						if (result_desc.base_cv != CVQualifier::None && referent_node.kind != CanonicalTypeKind::Pointer &&
							referent_node.kind != CanonicalTypeKind::MemberObjectPointer && referent_node.kind != CanonicalTypeKind::MemberFunctionPointer) {
							pointed_to = table.qualify(referent, result_desc.base_cv);
						}
						return type_context_.intern(adoptPublishedStructuralType(result_desc, table.pointer(pointed_to)));
					}
					result_desc.ref_qualifier = ReferenceQualifier::None;
					result_desc.pointer_levels.push_back(PointerLevel{});
					return type_context_.intern(result_desc);
				}
				if (op == "*") {
					if (const ResolvedUnaryOperatorCall* resolved_deref = getResolvedUnaryDereferenceOperator(&e);
						resolved_deref != nullptr && resolved_deref->function != nullptr) {
						const ASTNode resolved_return_type = resolved_deref->function->decl_node().type_node();
						if (resolved_return_type.has_value() && resolved_return_type.is<TypeSpecifierNode>()) {
							return canonicalizeType(resolved_return_type.as<TypeSpecifierNode>());
						}
						return {};
					}
					const CanonicalTypeId operand_id = inferExpressionType(e.get_operand());
					if (!operand_id)
						return {};
					// Copy off get() before indirection imports the operand.
					const std::optional<CanonicalTypeDesc> dereferenced = canonicalBuiltinIndirection(type_context_.get(operand_id));
					if (!dereferenced.has_value()) {
						return {};
					}
					return type_context_.intern(*dereferenced);
				}
				return {};
			} else if constexpr (std::is_same_v<T, BinaryOperatorNode>) {
				const std::string_view op = e.op();
				if (e.resolved_operator_call_target()) {
					return requireFrontendContext().binaryOperatorCallTarget(e.resolved_operator_call_target()).return_type;
				}
				if (e.has_resolved_member_operator_overload()) {
					const StructMemberFunction* member_overload = e.resolved_member_operator_overload();
					if (!member_overload || !member_overload->function_decl.is<FunctionDeclarationNode>()) {
						return {};
					}
					const ASTNode return_type_node =
						member_overload->function_decl.as<FunctionDeclarationNode>().decl_node().type_node();
					if (!return_type_node.has_value() || !return_type_node.is<TypeSpecifierNode>()) {
						return {};
					}

					TypeSpecifierNode return_type = return_type_node.as<TypeSpecifierNode>();
					if (const CanonicalTypeId lhs_id = inferExpressionType(e.get_lhs())) {
						const CanonicalTypeDesc& lhs_desc = type_context_.get(lhs_id);
						if (lhs_desc.type_index.is_valid()) {
							return_type = resolveBinaryOperatorTypeForSelfReference(return_type, lhs_desc.type_index);
						}
					}
					return canonicalizeType(return_type);
				}
				if (e.has_resolved_free_function_operator_overload()) {
					const FunctionDeclarationNode* free_overload = e.resolved_free_function_operator_overload();
					if (!free_overload) {
						return {};
					}
					const ASTNode return_type_node = free_overload->decl_node().type_node();
					if (return_type_node.has_value() && return_type_node.is<TypeSpecifierNode>()) {
						TypeSpecifierNode return_type = return_type_node.as<TypeSpecifierNode>();
						auto resolve_free_operator_self_type = [&](const ASTNode& operand) {
							const CanonicalTypeId operand_id = inferExpressionType(operand);
							if (!operand_id) {
								return;
							}
							const CanonicalTypeDesc& operand_desc = type_context_.get(operand_id);
							if (!operand_desc.type_index.is_valid() ||
								!is_struct_type(operand_desc.category())) {
								return;
							}
							return_type = resolveBinaryOperatorTypeForSelfReference(return_type, operand_desc.type_index);
						};
						resolve_free_operator_self_type(e.get_lhs());
						resolve_free_operator_self_type(e.get_rhs());
						if (const MemberContext* op_member_ctx = getCurrentMemberContext();
							op_member_ctx && op_member_ctx->type_index.is_valid()) {
							return_type = resolveTypeSpecifierForSelfReference(return_type, op_member_ctx->type_index);
						}
						return canonicalizeType(return_type);
					}
					return {};
				}
				// Three-way comparison (<=>) returns a comparison category type
				if (op == "<=>") {
					const CanonicalTypeId lhs_id = inferExpressionType(e.get_lhs());
					const CanonicalTypeId rhs_id = inferExpressionType(e.get_rhs());
					if (lhs_id && rhs_id) {
						const CanonicalTypeDesc& l = type_context_.get(lhs_id);
						const CanonicalTypeDesc& r = type_context_.get(rhs_id);
						// For struct types, the result type depends on the user-defined operator<=>.
						// For built-in types, C++20 [expr.spaceship]:
						//   - integral types → std::strong_ordering
						//   - floating-point types → std::partial_ordering
						//   - bool → std::strong_ordering
						if (l.category() != TypeCategory::Struct && r.category() != TypeCategory::Struct) {
							const bool is_float_cmp = is_floating_point_type(l.category()) || is_floating_point_type(r.category());
							const char* qualified_name = is_float_cmp ? "std::partial_ordering" : "std::strong_ordering";
							const char* unqualified_name = is_float_cmp ? "partial_ordering" : "strong_ordering";
							const StringHandle q_handle = StringTable::getOrInternStringHandle(qualified_name);
							const TypeInfo* ordering_type = findTypeByName(q_handle);
							if (!ordering_type) {
								const StringHandle u_handle = StringTable::getOrInternStringHandle(unqualified_name);
								ordering_type = findTypeByName(u_handle);
							}
							if (ordering_type) {
								CanonicalTypeDesc desc;
								desc.type_index = ordering_type->type_index_;
								return type_context_.intern(desc);
							}
							FLASH_LOG(General, Debug, "inferExpressionType: <=> on primitive types but ordering type not found: ",
									  qualified_name);
						}
					}
					// Fallback: if ordering types not found, return unknown
					return {};
				}
				// Comparison and logical operators always produce bool
				if (op == "==" || op == "!=" || op == "<" || op == ">" ||
					op == "<=" || op == ">=" || op == "&&" || op == "||") {
					CanonicalTypeDesc desc;
					desc.type_index = nativeTypeIndex(TypeCategory::Bool);
					return type_context_.intern(desc);
				}
				// Comma: result is the RHS type
				if (op == ",")
					return inferExpressionType(e.get_rhs());
				// Assignment: result is LHS type (lvalue of LHS)
				if (op == "=" || op == "+=" || op == "-=" || op == "*=" ||
					op == "/=" || op == "%=" || op == "&=" || op == "|=" ||
					op == "^=" || op == "<<=" || op == ">>=")
					return inferExpressionType(e.get_lhs());
				// C++20 [expr.shift]: integral promotions are performed on both
				// operands, and the result type is the promoted left operand. Shift
				// expressions do not use the usual arithmetic conversions.
				if (op == "<<" || op == ">>") {
					const CanonicalTypeId lhs_id = inferExpressionType(e.get_lhs());
					if (!lhs_id)
						return {};
					const CanonicalTypeDesc& lhs_desc = type_context_.get(lhs_id);
					if (!lhs_desc.pointer_levels.empty() || !lhs_desc.array_dimensions.empty())
						return {};
					if (lhs_desc.category() == TypeCategory::Struct ||
						lhs_desc.category() == TypeCategory::Invalid ||
						isPlaceholderAutoType(lhs_desc.category()) ||
						isFloatingPointType(lhs_desc.category()))
						return {};
					const TypeCategory unpromoted_category = resolveEnumUnderlyingTypeCategory(lhs_desc.type_index);
					const TypeCategory result_category = promote_integer_type(unpromoted_category);
					CanonicalTypeDesc desc;
					desc.type_index = nativeTypeIndex(result_category);
					return type_context_.intern(desc);
				}
				// Arithmetic/bitwise: usual arithmetic conversions
				{
					const CanonicalTypeId lhs_id = inferExpressionType(e.get_lhs());
					const CanonicalTypeId rhs_id = inferExpressionType(e.get_rhs());
					if (!lhs_id || !rhs_id)
						return {};
					// C++20 [conv.array]/1 converts an array operand before
					// [expr.add] decides whether the operands are pointers. An
					// array minus a pointer is a pointer difference even though
					// the array's inferred identity is not yet a pointer.
					CanonicalTypeId arithmetic_lhs_id = lhs_id;
					CanonicalTypeId arithmetic_rhs_id = rhs_id;
					if (op == "+" || op == "-") {
						if (const std::optional<CanonicalTypeDesc> decayed = decayArrayToPointer(type_context_.get(arithmetic_lhs_id))) {
							arithmetic_lhs_id = type_context_.intern(*decayed);
						}
						if (const std::optional<CanonicalTypeDesc> decayed = decayArrayToPointer(type_context_.get(arithmetic_rhs_id))) {
							arithmetic_rhs_id = type_context_.intern(*decayed);
						}
					}
					const CanonicalTypeDesc& l = type_context_.get(arithmetic_lhs_id);
					const CanonicalTypeDesc& r = type_context_.get(arithmetic_rhs_id);
					if (l.category() == TypeCategory::Invalid || r.category() == TypeCategory::Invalid)
						return {};
					if (isPlaceholderAutoType(l.category()) || isPlaceholderAutoType(r.category()))
						return {};
					// C++20 [expr.add]: pointer arithmetic.
					//   T* + integral -> T*; integral + T* -> T*
					//   T* - integral -> T*; T* - T*       -> ptrdiff_t
					// Pointer presence is the canonical shape, so a pointer-to-array
					// stays one Pointer even when its flat projection also carries
					// array extents.
					auto descIsPointer = [](const CanonicalTypeDesc& desc) {
						if (desc.structural_type_id) {
							return canonicalPointerShape(requireFrontendContext().canonicalTypes(), desc.structural_type_id).isPointer();
						}
						return !desc.pointer_levels.empty();
					};
					const bool l_is_ptr = descIsPointer(l);
					const bool r_is_ptr = descIsPointer(r);
					if (l_is_ptr || r_is_ptr) {
						if (op == "+") {
							if (l_is_ptr && !r_is_ptr && (isIntegralType(r.category()) || r.category() == TypeCategory::Bool)) {
								return arithmetic_lhs_id;
							}
							if (r_is_ptr && !l_is_ptr && (isIntegralType(l.category()) || l.category() == TypeCategory::Bool)) {
								return arithmetic_rhs_id;
							}
							return {};
						}
						if (op == "-") {
							if (l_is_ptr && !r_is_ptr && (isIntegralType(r.category()) || r.category() == TypeCategory::Bool)) {
								return arithmetic_lhs_id;
							}
							if (l_is_ptr && r_is_ptr) {
								CanonicalTypeDesc diff_desc;
								const TypeCategory diff_cat = (g_target_data_model == TargetDataModel::LLP64) ? TypeCategory::LongLong : TypeCategory::Long;
								diff_desc.type_index = nativeTypeIndex(diff_cat);
								return type_context_.intern(diff_desc);
							}
							return {};
						}
						return {};
					}
					// Built-in arithmetic/bitwise operators do not produce class or other
					// user-defined result types. If parser overload resolution did not mark
					// a viable operator overload above, the actual result type is unknown here.
					// Returning {} avoids synthesizing nativeTypeIndex(Struct) placeholders
					// that later fool same-type copy-init / overload checks.
					if (l.category() == TypeCategory::Struct || r.category() == TypeCategory::Struct ||
						l.category() == TypeCategory::UserDefined || r.category() == TypeCategory::UserDefined ||
						l.category() == TypeCategory::Template || r.category() == TypeCategory::Template) {
						return {};
					}
					const TypeCategory common_cat = get_common_type(l.category(), r.category());
					if (common_cat == TypeCategory::Invalid)
						return {};
					CanonicalTypeDesc desc;
					desc.type_index = nativeTypeIndex(common_cat);
					return type_context_.intern(desc);
				}
			} else if constexpr (std::is_same_v<T, TernaryOperatorNode>) {
				// C++20 [expr.cond]/7: result type is the common type of the two branches.
				const CanonicalTypeId t_id = inferExpressionType(e.true_expr());
				const CanonicalTypeId f_id = inferExpressionType(e.false_expr());
				if (!t_id || !f_id)
					return {};
				const CanonicalTypeDesc t_desc = type_context_.get(t_id);
				const CanonicalTypeDesc f_desc = type_context_.get(f_id);
				// C++20 [expr.cond]/3: array-to-pointer conversion applies to
				// the branches before the common type is chosen, so an array
				// branch never makes the conditional result an array type. This
				// includes non-projectable ordered arrays, whose structure lives
				// in the canonical table.
				const std::optional<CanonicalTypeDesc> t_decayed = decayArrayToPointer(t_desc);
				const std::optional<CanonicalTypeDesc> f_decayed = decayArrayToPointer(f_desc);
				if (t_decayed || f_decayed) {
					if (auto pointer_result = tryGetConditionalPointerType(
						t_decayed.value_or(t_desc),
						f_decayed.value_or(f_desc),
						isIntegerLiteralZeroNullPointerConstant(e.true_expr()) ||
							t_desc.category() == TypeCategory::Nullptr,
						isIntegerLiteralZeroNullPointerConstant(e.false_expr()) ||
							f_desc.category() == TypeCategory::Nullptr))
						return type_context_.intern(*pointer_result);
					return {};
				}
				const ValueCategory true_category = conditionalCallableOperandCategory(*this, e.true_expr(), inferExpressionValueCategory(e.true_expr()));
				const ValueCategory false_category = conditionalCallableOperandCategory(*this, e.false_expr(), inferExpressionValueCategory(e.false_expr()));
				if (const TypeId glvalue = tryGetConditionalCallableGlvalueType(t_desc, f_desc, true_category, false_category)) {
					CanonicalTypeDesc result = adoptPublishedStructuralType(t_desc, glvalue);
					result.flags = clearFlag(result.flags, CanonicalTypeFlags::PublishedPointerArray);
					return type_context_.intern(result);
				}
				if (canonical_types_match(t_id, f_id) && !importConditionalCallableType(t_desc))
					return t_id;
				if (auto pointer_result = tryGetConditionalPointerType(
					t_desc,
					f_desc,
					isIntegerLiteralZeroNullPointerConstant(e.true_expr()) ||
						t_desc.category() == TypeCategory::Nullptr,
					isIntegerLiteralZeroNullPointerConstant(e.false_expr()) ||
						f_desc.category() == TypeCategory::Nullptr))
					return type_context_.intern(*pointer_result);
				if (t_desc.category() == TypeCategory::Struct || f_desc.category() == TypeCategory::Struct)
					return {};
				// Mixed pointer/non-pointer branches do not have a built-in
				// conditional result type.
				if (!t_desc.pointer_levels.empty() || !f_desc.pointer_levels.empty())
					return {};
				const TypeCategory common_cat = get_common_type(t_desc.category(), f_desc.category());
				if (common_cat == TypeCategory::Invalid)
					return {};
				CanonicalTypeDesc ternary_desc;
				ternary_desc.type_index = nativeTypeIndex(common_cat);
				return type_context_.intern(ternary_desc);
			} else if constexpr (std::is_same_v<T, StaticCastNode> ||
								 std::is_same_v<T, ConstCastNode> ||
								 std::is_same_v<T, ReinterpretCastNode>) {
				// Explicit casts: the result type is the declared target type.
				return canonicalizeType(e.target_type());
			} else if constexpr (std::is_same_v<T, SizeofExprNode> ||
								 std::is_same_v<T, SizeofPackNode> ||
								 std::is_same_v<T, AlignofExprNode>) {
				// sizeof, sizeof... and alignof always return size_t.
				CanonicalTypeDesc desc;
				const TypeCategory size_t_base = (g_target_data_model == TargetDataModel::LLP64)
					? TypeCategory::UnsignedLongLong
					: TypeCategory::UnsignedLong;
				desc.type_index = nativeTypeIndex(size_t_base);
				return type_context_.intern(desc);
			} else if constexpr (std::is_same_v<T, TypeidNode>) {
				// The current backend models typeid as producing a const void* handle.
				CanonicalTypeDesc desc;
				desc.type_index = nativeTypeIndex(TypeCategory::Void);
				desc.base_cv = CVQualifier::Const;
				desc.pointer_levels.push_back(PointerLevel{CVQualifier::None});
				return type_context_.intern(desc);
			} else if constexpr (std::is_same_v<T, ConstructorCallNode>) {
				// Constructor call returns the type being constructed.
				TypeSpecifierNode resolved_type = e.type_node();
				if (const MemberContext* ctor_member_ctx = getCurrentMemberContext();
					ctor_member_ctx && ctor_member_ctx->type_index.is_valid()) {
					resolved_type = resolveTypeSpecifierForSelfReference(resolved_type, ctor_member_ctx->type_index);
				}
				if (const CanonicalTypeId id = canonicalizeType(resolved_type))
					return id;
				// Fallback: the TypeSpecifierNode may carry an unresolved type name
				// (e.g. a functional enum cast like `__cmp_cat::_Ord(value)` where the
				// TypeIndex was not baked in at parse time).  Try looking up the type by
				// the token name so constructor overload resolution can find the right overload.
				{
					StringHandle name_handle = resolved_type.token().handle();
					FLASH_LOG(Types, Trace, "inferExpressionType ConstructorCallNode fallback: token=",
							  name_handle.isValid() ? StringTable::getStringView(name_handle) : "(invalid)",
							  " type_index.valid=", resolved_type.type_index().is_valid(),
							  " category=", static_cast<int>(resolved_type.type_index().category()));
					if (name_handle.isValid()) {
						auto it = getTypesByNameMap().find(name_handle);
						if (it == getTypesByNameMap().end() && resolved_type.type_index().is_valid()) {
							// The TypeIndex carries the category/index; derive the registered name
							// from it as an alternative lookup key.
							if (const TypeInfo* ti = tryGetTypeInfo(resolved_type.type_index())) {
								it = getTypesByNameMap().find(ti->name());
							}
						}
						if (it != getTypesByNameMap().end() && it->second) {
							CanonicalTypeDesc desc;
							desc.type_index = it->second->type_index_;
							return type_context_.intern(desc);
						}
					}
				}
				return {};
			} else if constexpr (std::is_same_v<T, InitializerListConstructionNode>) {
				const ASTNode& target_type_node = e.target_type();
				if (target_type_node.has_value() && target_type_node.template is<TypeSpecifierNode>())
					return canonicalizeType(target_type_node.template as<TypeSpecifierNode>());
				return {};
			} else if constexpr (std::is_same_v<T, StringLiteralNode>) {
				// C++20 [lex.string]: a string literal has type "array of n const T"
				// where T is char, wchar_t, char8_t, char16_t, or char32_t based on
				// its encoding prefix and n includes the implicit null terminator.
				CanonicalTypeDesc desc;
				const TypeCategory element_type = FlashCpp::getLiteralElementType(e.value());
				desc.type_index = nativeTypeIndex(element_type);
				desc.base_cv = CVQualifier::Const;
				const size_t n = FlashCpp::computeStringLiteralContentLength(e.value()) + 1;
				desc.array_dimensions.push_back(n);
				return type_context_.intern(desc);
			} else if constexpr (std::is_same_v<T, QualifiedIdentifierNode>) {
				auto resolved = getResolvedQualifiedIdentifier(&e);
				if (!resolved.has_value()) {
					resolved = tryResolveQualifiedIdentifier(e, QualifiedDataMemberPolicy::Reject);
				}
				if (resolved.has_value()) {
					switch (resolved->kind) {
						case ResolvedQualifiedIdentifierInfo::Kind::Symbol:
							return inferResolvedSymbolType(resolved->symbol);
						case ResolvedQualifiedIdentifierInfo::Kind::StaticMember:
							return resolved->semantic_type_id;
						case ResolvedQualifiedIdentifierInfo::Kind::MemberFunction:
							if (resolved->is_static_member_function && resolved->member_function != nullptr) {
								return canonicalizeType(
									FlashCpp::ParserFunctionTypeHelpers::buildFunctionTypeFromFunctionDeclaration(*resolved->member_function));
							}
							return {};
						case ResolvedQualifiedIdentifierInfo::Kind::EnumConstant: {
							// Fast path: use the stored enum owner TypeIndex if available.
							if (resolved->enum_owner_type_index.is_valid()) {
								CanonicalTypeDesc desc;
								desc.type_index = resolved->enum_owner_type_index;
								return type_context_.intern(desc);
							}
							NamespaceHandle ns_handle = e.namespace_handle();
							if (!ns_handle.isGlobal()) {
								std::string_view owner_name = gNamespaceRegistry.getName(ns_handle);
								auto owner_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(owner_name));
								if (owner_it == getTypesByNameMap().end() && gNamespaceRegistry.getDepth(ns_handle) > 1) {
									std::string_view full_qualified_name = gNamespaceRegistry.getQualifiedName(ns_handle);
									owner_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(full_qualified_name));
								}

								if (owner_it != getTypesByNameMap().end() && owner_it->second->isEnum()) {
									CanonicalTypeDesc desc;
									desc.type_index = owner_it->second->type_index_;
									return type_context_.intern(desc);
								}
							}
							return {};
						}
						default:
							break;
					}
				}
				return {};
			} else if constexpr (std::is_same_v<T, DynamicCastNode>) {
				return canonicalizeType(e.target_type());
			} else if constexpr (std::is_same_v<T, OffsetofExprNode>) {
				// offsetof returns size_t; on LP64 that is unsigned long, on LLP64 unsigned long long.
				CanonicalTypeDesc desc;
				const TypeCategory size_t_base = (g_target_data_model == TargetDataModel::LLP64)
					? TypeCategory::UnsignedLongLong
					: TypeCategory::UnsignedLong;
				desc.type_index = nativeTypeIndex(size_t_base);
				return type_context_.intern(desc);
			} else if constexpr (std::is_same_v<T, NoexceptExprNode>) {
				// noexcept(expr) returns bool.
				CanonicalTypeDesc desc;
				desc.type_index = nativeTypeIndex(TypeCategory::Bool);
				return type_context_.intern(desc);
			} else if constexpr (std::is_same_v<T, TypeTraitExprNode>) {
				// Type trait intrinsics return bool (e.g., __is_integral(T)).
				CanonicalTypeDesc desc;
				desc.type_index = nativeTypeIndex(TypeCategory::Bool);
				return type_context_.intern(desc);
			} else if constexpr (std::is_same_v<T, NewExpressionNode>) {
				// [expr.new]: new T is T*. An array allocation points at the initial
				// element. Copy off get() before the helper imports the allocated type.
				const ASTNode& type_node = e.type_node();
				if (type_node.has_value() && type_node.template is<TypeSpecifierNode>()) {
					CanonicalTypeId base_id = canonicalizeType(type_node.template as<TypeSpecifierNode>());
					if (base_id) {
						const std::optional<CanonicalTypeDesc> result = canonicalNewExpressionType(type_context_.get(base_id), e.is_array());
						if (!result.has_value()) {
							return {};
						}
						return type_context_.intern(*result);
					}
				}
				return {};
			} else if constexpr (std::is_same_v<T, DeleteExpressionNode>) {
				// C++20 [expr.delete]: delete-expression is a void expression.
				CanonicalTypeDesc desc;
				desc.type_index = nativeTypeIndex(TypeCategory::Void);
				return type_context_.intern(desc);
			} else if constexpr (std::is_same_v<T, PseudoDestructorCallNode>) {
				CanonicalTypeDesc desc;
				desc.type_index = nativeTypeIndex(TypeCategory::Void);
				return type_context_.intern(desc);
			} else if constexpr (std::is_same_v<T, LambdaExpressionNode>) {
				// Lambda expression: its type is a unique closure class.
				// Look up the generated __lambda_N struct in getTypesByNameMap().
				const StringHandle lambda_name = e.generate_lambda_name();
				auto it = getTypesByNameMap().find(lambda_name);
				if (it != getTypesByNameMap().end() && it->second) {
					CanonicalTypeDesc desc;
					desc.type_index = nativeTypeIndex(TypeCategory::Struct);
					desc.type_index = it->second->type_index_;
					return type_context_.intern(desc);
				}
				return {};
			} else if constexpr (std::is_same_v<T, ThrowExpressionNode>) {
				// C++20 [expr.throw]: a throw-expression is of type void.
				CanonicalTypeDesc desc;
				desc.type_index = nativeTypeIndex(TypeCategory::Void);
				return type_context_.intern(desc);
			} else if constexpr (std::is_same_v<T, CallExprNode>) {
				const FunctionDeclarationNode* syntactic_callee =
					e.callee().function_declaration_or_null();
				if (isExpressionResultCall(e)) {
					if (const CanonicalTypeId result = inferExpressionResultCallType(e)) {
						return result;
					}
				}
				if (syntactic_callee &&
					syntactic_callee->decl_node().identifier_token().value() == "__builtin_bit_cast"sv &&
					e.arguments().size() == 2 && e.arguments()[0].template is<TypeSpecifierNode>()) {
					return canonicalizeType(e.arguments()[0].template as<TypeSpecifierNode>());
				}

				auto inferCallReturnType = [this, &e](const FunctionDeclarationNode* resolved_callable) -> CanonicalTypeId {
					if (!resolved_callable) {
						return {};
					}
					if (auto resolved_return_type = resolveCallReturnType(*resolved_callable, e)) {
						return canonicalizeType(*resolved_return_type);
					}
					return {};
				};

				ResolvedFunctionQueryResult op_call_query = getResolvedOpCallQuery(&e);
				if (const CanonicalTypeId resolved_type_id = inferCallReturnType(op_call_query.hasValue() ? op_call_query.function : nullptr)) {
					return resolved_type_id;
				}
				ResolvedFunctionQueryResult direct_call_query = getResolvedDirectCallQuery(&e);
				if (const CanonicalTypeId resolved_type_id = inferCallReturnType(direct_call_query.hasValue() ? direct_call_query.function : nullptr)) {
					return resolved_type_id;
				}

				tryResolveCallableOperator(e);
				op_call_query = getResolvedOpCallQuery(&e);
				if (const CanonicalTypeId resolved_type_id = inferCallReturnType(op_call_query.hasValue() ? op_call_query.function : nullptr)) {
					return resolved_type_id;
				}
				direct_call_query = getResolvedDirectCallQuery(&e);
				if (const CanonicalTypeId resolved_type_id = inferCallReturnType(direct_call_query.hasValue() ? direct_call_query.function : nullptr)) {
					return resolved_type_id;
				}

				const CallInfo call_info = CallInfo::from(e);
				if (const CanonicalTypeId resolved_type_id =
						inferCallReturnType(resolveCallArgAnnotationTarget(
							call_info,
							&e,
							TypeIndex{}))) {
					return resolved_type_id;
				}

				const FunctionDeclarationNode* builtin_call_decl =
					e.callee().function_declaration_or_null();
				if (std::optional<TypeCategory> builtin_return_type =
						builtin_call_decl
							? getBuiltinCallReturnCategory(
								builtin_call_decl->decl_node().identifier_token().value())
							: std::nullopt;
					builtin_return_type.has_value()) {
					CanonicalTypeDesc desc;
					desc.type_index = nativeTypeIndex(*builtin_return_type);
					return type_context_.intern(desc);
				}

				if (e.call_kind() == CalleeKind::IndirectCall) {
					if (auto return_type = tryGetIndirectCallReturnType(e); return_type.has_value()) {
						return canonicalizeType(*return_type);
					}
				}

				const DeclarationNode& decl = e.callee().declaration();
				const ASTNode ret_type_node = decl.type_node();
				if (ret_type_node.has_value() && ret_type_node.is<TypeSpecifierNode>()) {
					TypeSpecifierNode type_node = ret_type_node.as<TypeSpecifierNode>();
					auto try_resolve_self_return = [&](TypeIndex object_type_index) {
						if (!object_type_index.is_valid()) {
							return;
						}
						type_node = resolveTypeSpecifierForSelfReference(type_node, object_type_index);
					};
					if (e.has_receiver()) {
						if (const CanonicalTypeId receiver_type_id = inferExpressionType(e.receiver())) {
							const CanonicalTypeDesc& receiver_desc = type_context_.get(receiver_type_id);
							try_resolve_self_return(receiver_desc.type_index);
						}
					} else if (const MemberContext* call_member_ctx2 = getCurrentMemberContext()) {
						try_resolve_self_return(call_member_ctx2->type_index);
					}
					if (!isPlaceholderAutoType(type_node.type())) {
						return canonicalizeType(type_node);
					}
				}
				return {};
			}
			return {};
		},
						  expr);
	}

	// Handle old-style nodes stored directly (not wrapped in ExpressionNode)
	if (node.is<NumericLiteralNode>()) {
		CanonicalTypeDesc desc;
		desc.type_index = nativeTypeIndex(node.as<NumericLiteralNode>().type());
		return type_context_.intern(desc);
	}
	if (node.is<BoolLiteralNode>()) {
		CanonicalTypeDesc desc;
		desc.type_index = nativeTypeIndex(TypeCategory::Bool);
		return type_context_.intern(desc);
	}

	return {};
}

std::optional<TypeSpecifierNode> SemanticAnalysis::buildOverloadResolutionArgType(
	const ASTNode& arg,
	CanonicalTypeId* inferred_type_id) {
	markOverloadResolutionArgQueryAnalyzed(arg);

	auto applyExpressionValueCategory = [this, &arg](TypeSpecifierNode& type) {
		if (!arg.is<ExpressionNode>()) {
			return;
		}
		switch (inferExpressionValueCategory(arg)) {
			case ValueCategory::LValue:
				type.set_reference_qualifier(ReferenceQualifier::LValueReference);
				break;
			case ValueCategory::XValue:
				type.set_reference_qualifier(ReferenceQualifier::RValueReference);
				break;
			case ValueCategory::PRValue:
				type.set_reference_qualifier(ReferenceQualifier::None);
				break;
			default:
				throw InternalError("Unexpected expression value category for overload-resolution argument");
		}
	};
	auto storeArgType = [this, &arg](const TypeSpecifierNode& type) {
		cacheOverloadResolutionArgType(arg, type);
	};

	if (arg.is<ExpressionNode>()) {
		const auto& expr = arg.as<ExpressionNode>();
		if (const auto* ctor_call = std::get_if<ConstructorCallNode>(&expr)) {
			const TypeSpecifierNode& ctor_type = ctor_call->type_node();
			if (ctor_type.type_index().is_valid()) {
				const ResolvedAliasTypeInfo alias_info = resolveAliasTypeInfo(ctor_type.type_index());
				const TypeInfo* ctor_type_info = alias_info.terminal_type_info;
				if (!ctor_type_info) {
					ctor_type_info = tryGetTypeInfo(ctor_type.type_index());
				}
				if (ctor_type_info && ctor_type_info->isEnum()) {
					TypeIndex enum_type_index = alias_info.type_index.is_valid()
						? alias_info.type_index
						: ctor_type_info->type_index_;
					enum_type_index = enum_type_index.withCategory(TypeCategory::Enum);
					TypeSpecifierNode enum_arg_type(
						enum_type_index,
						ctor_type_info->sizeInBits(),
						ctor_type.token(),
						ctor_type.cv_qualifier(),
						ReferenceQualifier::None);
					applyExpressionValueCategory(enum_arg_type);
					storeArgType(enum_arg_type);
					if (inferred_type_id) {
						CanonicalTypeDesc desc;
						desc.type_index = enum_type_index;
						*inferred_type_id = type_context_.intern(desc);
					}
					return enum_arg_type;
				}
			}
		}
	}
	if (const CanonicalTypeId inferred_id = inferExpressionType(arg)) {
		CanonicalTypeId argument_type_id = inferred_id;
		if (const auto slot = getSlot(arg); slot.has_value() && slot->has_cast()) {
			const ImplicitCastInfo& cast = cast_info_table_[slot->cast_info_index.value - 1];
			if (cast.selected_conversion_function != nullptr && cast.source_type_id) {
				argument_type_id = cast.source_type_id;
			}
		}
		if (inferred_type_id)
			*inferred_type_id = argument_type_id;
		TypeSpecifierNode arg_type;
		bool has_resolved_static_member_type = false;
		if (arg.is<ExpressionNode>()) {
			const ExpressionNode& expr = arg.as<ExpressionNode>();
			if (const QualifiedIdentifierNode* qualified_identifier =
					std::get_if<QualifiedIdentifierNode>(&expr)) {
				const auto resolved = getResolvedQualifiedIdentifier(qualified_identifier);
				if (resolved.has_value() &&
					resolved->kind == ResolvedQualifiedIdentifierInfo::Kind::StaticMember) {
					arg_type = resolved->type;
					has_resolved_static_member_type = true;
				}
			}
		}
		if (!has_resolved_static_member_type) {
			const CanonicalTypeDesc& inferred_desc = type_context_.get(argument_type_id);
			if (inferred_desc.structural_type_id) {
				const CanonicalDeclaratorExport exported = exportCanonicalDeclarator(
					requireFrontendContext().canonicalTypes(),
					inferred_desc.structural_type_id);
				if (exported.status != CanonicalTypeImportStatus::Supported) {
					// Keep the canonical identity available to semantic consumers that
					// do not require a parser-facing flat type. Do not fail normalization
					// merely because this expression's type has multiple callable nodes.
					return std::nullopt;
				}
			}
			arg_type = materializeTypeSpecifier(inferred_desc);
		}
		applyExpressionValueCategory(arg_type);
		storeArgType(arg_type);
		return arg_type;
	}

	if (arg.is<ExpressionNode>()) {
		const auto& expr = arg.as<ExpressionNode>();
		if (const auto* ident = std::get_if<IdentifierNode>(&expr)) {
			std::optional<ASTNode> arg_symbol = symbols_.lookup(ident->name());
			if (arg_symbol.has_value()) {
				if (const DeclarationNode* arg_decl = get_decl_from_symbol(*arg_symbol)) {
					TypeSpecifierNode recovered_type =
						arg_decl->type_specifier_node();
					applyExpressionValueCategory(recovered_type);
					storeArgType(recovered_type);
					return recovered_type;
				}
			}
		}
	}

	if (inferred_type_id)
		*inferred_type_id = {};
	return std::nullopt;
}

bool SemanticAnalysis::tryCollectOverloadResolutionArgTypes(
	const ChunkedVector<ASTNode>& arguments,
	OverloadResolutionArgTypeVector& arg_types_out) {
	arg_types_out.clear();
	arg_types_out.reserve(arguments.size());
	for (const ASTNode& argument : arguments) {
		auto arg_type = buildOverloadResolutionArgType(argument, nullptr);
		if (!arg_type.has_value() || arg_type->category() == TypeCategory::Invalid) {
			arg_types_out.clear();
			return false;
		}
		arg_types_out.push_back(*arg_type);
	}
	return true;
}

bool SemanticAnalysis::tryCollectPointOfInstantiationOverloadResolutionArgTypes(
	const ChunkedVector<ASTNode>& arguments,
	OverloadResolutionArgTypeVector& arg_types_out) {
	arg_types_out.clear();
	arg_types_out.reserve(arguments.size());
	for (const ASTNode& argument : arguments) {
		auto arg_type = buildOverloadResolutionArgType(argument, nullptr);
		if (!arg_type.has_value() || arg_type->category() == TypeCategory::Invalid) {
			if (isAddressOfQualifiedIdentifierExpression(argument)) {
				arg_types_out.push_back(TypeSpecifierNode(
					TypeCategory::Invalid,
					TypeQualifier::None,
					0,
					Token{},
					CVQualifier::None));
				continue;
			}
			arg_types_out.clear();
			return false;
		}
		arg_types_out.push_back(*arg_type);
	}
	return true;
}

// --- Scoped enum diagnostic helper ---
// C++11+: scoped enums (enum class) do not allow implicit conversion to other types.

void SemanticAnalysis::diagnoseScopedEnumConversion(const ASTNode& expr_node,
													CanonicalTypeId target_type_id,
													const char* context_description,
													CanonicalTypeId expr_type_id) {
	if (!target_type_id || !expr_node.is<ExpressionNode>())
		return;
	if (!expr_type_id)
		expr_type_id = inferExpressionType(expr_node);
	if (!expr_type_id || expr_type_id == target_type_id)
		return;

	const CanonicalTypeDesc& from_desc = type_context_.get(expr_type_id);
	const CanonicalTypeDesc& to_desc = type_context_.get(target_type_id);

	// If the destination type is still unresolved, defer diagnostics so we don't
	// emit false-positive scoped-enum conversion errors with an empty target type.
	// We guard both explicit Invalid and unnamed categories separately because some
	// unresolved aliases can currently survive with a non-Invalid category but no
	// user-facing type name yet.
	const bool unnamed_target_category = getTypeName(to_desc.category()).empty();
	if (to_desc.category() == TypeCategory::Invalid || unnamed_target_category)
		return;

	if (from_desc.category() != TypeCategory::Enum)
		return;
	// Skip when both sides are the same enum type (same-type comparison/assignment is fine).
	if (to_desc.category() == TypeCategory::Enum && from_desc.type_index == to_desc.type_index)
		return;
	if (const TypeInfo* from_type_info = tryGetTypeInfo(from_desc.type_index)) {
		if (const EnumTypeInfo* ei = from_type_info->getEnumInfo()) {
			if (ei->is_scoped) {
				// Build target type name: use enum name if target is an enum, otherwise use primitive name.
				std::string target_name;
				if (to_desc.category() == TypeCategory::Enum) {
					if (const TypeInfo* target_type_info = tryGetTypeInfo(to_desc.type_index)) {
						if (const EnumTypeInfo* target_ei = target_type_info->getEnumInfo())
							target_name = StringTable::getStringView(target_ei->name);
					}
				}
				if (target_name.empty())
					target_name = getTypeName(to_desc.category());
				throw makeStructuredCompileError(
					context_.diagnostics(), DiagnosticId::ScopedEnumImplicitConversion,
					DiagnosticSeverity::Error, SourceLocation(),
					"cannot implicitly convert from scoped enum '" +
						std::string(StringTable::getStringView(ei->name)) + "' to '" +
						target_name + "'" + std::string(context_description) +
						"; use static_cast",
					{});
			}
		}
	}
}

// --- Scoped enum binary operand diagnostic ---
// C++20: scoped enums only support relational/equality operators between values
// of the same scoped enum type.  Any other binary operator usage is ill-formed.

static bool isScopedEnum(const CanonicalTypeDesc& desc) {
	if (desc.category() != TypeCategory::Enum)
		return false;
	if (const TypeInfo* type_info = tryGetTypeInfo(desc.type_index)) {
		if (const EnumTypeInfo* ei = type_info->getEnumInfo())
			return ei->is_scoped;
	}
	return false;
}

static std::string getScopedEnumName(const CanonicalTypeDesc& desc) {
	if (const TypeInfo* type_info = tryGetTypeInfo(desc.type_index)) {
		if (const EnumTypeInfo* ei = type_info->getEnumInfo())
			return std::string(StringTable::getStringView(ei->name));
	}
	return "scoped enum";
}

BinaryOperatorCallTarget SemanticAnalysis::ensureBinaryOperatorCallTarget(BinaryOperatorNode& binary) {
	FrontendContext& frontend = requireFrontendContext();
	if (binary.resolved_operator_call_target()) {
		return frontend.binaryOperatorCallTarget(binary.resolved_operator_call_target());
	}
	const FunctionDeclarationNode* function = binary.resolved_free_function_operator_overload();
	const bool is_member = binary.has_resolved_member_operator_overload();
	if (is_member && binary.resolved_member_operator_overload() != nullptr) {
		function = &binary.resolved_member_operator_overload()->function_decl.as<FunctionDeclarationNode>();
	}
	if (function == nullptr) {
		throw InternalError("binary operator call target: no selected declaration");
	}
	TypeId owner = binary.resolved_member_operator_owner();
	if (is_member && !owner) {
		// Compatibility operand selection can predate canonical alias publication.
		// Publish the exact selected declaring class here, before lowering.
		const FunctionDeclarationNode& owner_declaration =
			binary.resolved_member_operator_overload()->function_decl.as<FunctionDeclarationNode>();
		const TypeIndex owner_index = owner_declaration.access_owner_type_index();
		const TypeInfo* owner_info = tryGetTypeInfo(owner_index);
		if (owner_info == nullptr) {
			throw InternalError("binary operator call target: missing declaration owner");
		}
		const CanonicalTypeImport imported = importCanonicalClassTypeInfo(frontend.canonicalTypes(), *owner_info);
		if (imported.status != CanonicalTypeImportStatus::Supported) {
			throw InternalError("binary operator call target: declaring class cannot be published");
		}
		owner = imported.type;
		const bool negate_equality = binary.has_recorded_equality_rewrite_negate();
		binary.set_resolved_member_operator_overload(binary.resolved_member_operator_overload(), owner);
		binary.set_recorded_equality_rewrite_negate(negate_equality);
	}
	// Resolve injected self types once in the semantic context. The published owner
	// TypeId is authoritative; lowering derives its ABI TypeIndex at the call boundary.
	auto resolve_type = [&](const TypeSpecifierNode& original) {
		if (is_member) {
			return resolveBinaryOperatorTypeForSelfReference(original, owner);
		}
		TypeSpecifierNode resolved = original;
		for (const ASTNode* operand : {&binary.get_lhs(), &binary.get_rhs()}) {
			if (const CanonicalTypeId operand_id = inferExpressionType(*operand)) {
				const CanonicalTypeDesc& operand_type = type_context_.get(operand_id);
				if (is_struct_type(operand_type.category())) {
					resolved = resolveBinaryOperatorTypeForSelfReference(resolved, operand_type.type_index);
				}
			}
		}
		return resolved;
	};
	TypeSpecifierNode return_type = function->decl_node().type_specifier_node();
	if (isPlaceholderAutoType(return_type.category())) {
		if (const auto deduced = resolveCallableReturnType(*function)) {
			return_type = *deduced;
		} else {
			throw InternalError("binary operator call target: unresolved return type");
		}
	}
	return_type = resolve_type(return_type);
	BinaryOperatorCallTarget target;
	target.return_type = canonicalizeType(return_type);
	target.declaring_type = owner;
	if (is_member) {
		target.member_overload = binary.resolved_member_operator_overload();
	} else {
		target.free_function_overload = function;
	}
	std::vector<TypeSpecifierNode> parameters;
	for (const ASTNode& parameter_node : function->parameter_nodes()) {
		if (!parameter_node.is<DeclarationNode>() || parameters.size() == target.parameter_types.size()) {
			throw InternalError("binary operator call target: invalid parameter list");
		}
		TypeSpecifierNode parameter = resolve_type(parameter_node.as<DeclarationNode>().type_specifier_node());
		target.parameter_types[parameters.size()] = canonicalizeType(parameter);
		parameters.push_back(std::move(parameter));
	}
	if (parameters.size() != (is_member ? 1u : 2u)) {
		throw InternalError("binary operator call target: incorrect operand count");
	}
	if (const auto assignment = NameMangling::tryGenerateMsvcAssignmentName(*function); !assignment.empty()) {
		target.symbol = assignment;
	} else if (function->has_mangled_name()) {
		target.symbol = StringTable::getOrInternStringHandle(function->mangled_name());
	} else {
		const TypeInfo* owner_info = is_member ? tryFindCanonicalOverloadClassTypeInfo(frontend.canonicalTypes(), owner) : nullptr;
		if (is_member && owner_info == nullptr) {
			throw InternalError("binary operator call target: missing owner declaration bridge");
		}
		const StringHandle owner_name = owner_info != nullptr ? owner_info->name() : StringHandle{};
		target.symbol = StringTable::getOrInternStringHandle(NameMangling::generateMangledName(function->decl_node().identifier_token().value(),
			return_type, parameters, function->is_variadic(), owner_name, function->namespace_handle(), function->linkage(),
			function->is_const_member_function(), function->is_static(), function->function_reference_qualifier()).view());
	}
	binary.set_resolved_operator_call_target(frontend.publishBinaryOperatorCallTarget(target));
	return target;
}

bool SemanticAnalysis::tryResolveLateBinaryOperatorOverload(
	BinaryOperatorNode& bin_op,
	const CanonicalTypeDesc& lhs_desc,
	const CanonicalTypeDesc& rhs_desc) {
	if (bin_op.has_recorded_operator_overload_resolution()) {
		if (bin_op.has_resolved_operator_overload()) {
			return true;
		}
		if (bin_op.has_ambiguous_operator_overload()) {
			return false;
		}
	}

	const OverloadableOperator op_kind = bin_op.operator_kind();
	if (!isOverloadableBinaryOperator(op_kind)) {
		return false;
	}

	TypeSpecifierNode lhs_type_spec = materializeTypeSpecifier(lhs_desc);
	TypeSpecifierNode rhs_type_spec = materializeTypeSpecifier(rhs_desc);
	if (!isConcreteBinaryOperatorOperandType(lhs_type_spec) ||
		!isConcreteBinaryOperatorOperandType(rhs_type_spec) ||
		(!isUserDefinedBinaryOperatorOperandType(lhs_type_spec) &&
		 !isUserDefinedBinaryOperatorOperandType(rhs_type_spec))) {
		return false;
	}

	OperatorOverloadResult overload_result = op_kind == OverloadableOperator::Assign
		? findBinaryOperatorOverload(
			lhs_type_spec,
			rhs_type_spec,
			op_kind,
			&bin_op.get_rhs())
		: findBinaryOperatorOverloadWithFreeFunction(
			lhs_type_spec,
			rhs_type_spec,
			op_kind,
			gSymbolTable,
			&bin_op.get_lhs(),
			&bin_op.get_rhs());
	if (op_kind != OverloadableOperator::Assign && parser_ != nullptr) {
		if (const FunctionDeclarationNode* instantiated_overload =
				parser_->templateEngine().tryInstantiateOperatorTemplateForBinary(
					bin_op.op(),
					lhs_type_spec,
					rhs_type_spec,
					bin_op.get_lhs(),
					bin_op.get_rhs());
			instantiated_overload != nullptr &&
			(!overload_result.has_match ||
			 overload_result.is_ambiguous ||
			 (overload_result.is_free_function &&
			  isTemplateDerivedFreeFunctionTarget(overload_result.free_function_overload)))) {
			overload_result = OperatorOverloadResult(instantiated_overload);
		}

		// Class-owned operator templates are TemplateFunctionDeclarationNodes, so the
		// canonical concrete-overload walk cannot see them. Deduce from the right
		// operand and instantiate through the member-template path used by operator().
		const bool should_override = !overload_result.has_match || overload_result.is_ambiguous ||
			(overload_result.is_free_function && isTemplateDerivedFreeFunctionTarget(overload_result.free_function_overload));
		if (should_override) {
			const OperatorOverloadResult template_result = tryResolveBinaryOperatorTemplateOverload(bin_op, op_kind, lhs_desc, rhs_type_spec);
			if (template_result.has_match || template_result.is_ambiguous)
				overload_result = template_result;
		}
	}

	bool equality_rewrite_negate = false;
	if (!overload_result.has_match && !overload_result.is_ambiguous &&
		op_kind == OverloadableOperator::NotEqual) {
		OperatorOverloadResult eq_overload = findBinaryOperatorOverloadWithFreeFunction(
			lhs_type_spec,
			rhs_type_spec,
			OverloadableOperator::Equal,
			gSymbolTable,
			&bin_op.get_lhs(),
			&bin_op.get_rhs());
		if (eq_overload.has_match && !eq_overload.is_ambiguous) {
			overload_result = eq_overload;
			equality_rewrite_negate = true;
		}
	}

	if (overload_result.is_ambiguous) {
		bin_op.set_ambiguous_operator_overload();
		return false;
	}
	if (!overload_result.has_match) {
		bin_op.set_no_match_operator_overload();
		return false;
	}
	if (overload_result.is_free_function) {
		bin_op.set_resolved_free_function_operator_overload(overload_result.free_function_overload);
	} else {
		bin_op.set_resolved_member_operator_overload(overload_result.member_overload, overload_result.declaring_type);
	}
	bin_op.set_recorded_equality_rewrite_negate(equality_rewrite_negate);
	return true;
}

void SemanticAnalysis::diagnoseScopedEnumBinaryOperands(BinaryOperatorNode& bin_op,
														CanonicalTypeId lhs_type_id, CanonicalTypeId rhs_type_id) {
	if (bin_op.has_resolved_operator_overload())
		return;

	if (!lhs_type_id)
		lhs_type_id = inferExpressionType(bin_op.get_lhs());
	if (!rhs_type_id)
		rhs_type_id = inferExpressionType(bin_op.get_rhs());
	if (!lhs_type_id || !rhs_type_id)
		return;

	const CanonicalTypeDesc& lhs_desc = type_context_.get(lhs_type_id);
	const CanonicalTypeDesc& rhs_desc = type_context_.get(rhs_type_id);

	// C++20 two-phase semantics [temp.dep]/1: if either operand type is still
	// type-dependent (contains a dependent placeholder from an unresolved
	// template parameter), the binary expression is type-dependent and must
	// not be diagnosed until the template is instantiated with concrete
	// arguments.  This guards the common std::byte operator<< / operator<<=
	// constrained function template path where _IntType is still dependent
	// during overload probing or partial instantiation.
	if (typeIndexContainsDependentPlaceholder(lhs_desc.type_index) ||
		typeIndexContainsDependentPlaceholder(rhs_desc.type_index))
		return;

	if (tryResolveLateBinaryOperatorOverload(bin_op, lhs_desc, rhs_desc))
		return;

	const bool lhs_scoped = isScopedEnum(lhs_desc);
	const bool rhs_scoped = isScopedEnum(rhs_desc);
	if (!lhs_scoped && !rhs_scoped)
		return;

	const std::string_view op = bin_op.op();

	// Same scoped enum type: relational, equality, and three-way comparisons are valid.
	if (lhs_scoped && rhs_scoped &&
		lhs_desc.category() == rhs_desc.category() &&
		lhs_desc.type_index == rhs_desc.type_index) {
		const bool is_comparison =
			op == "==" || op == "!=" || op == "<" || op == ">" ||
			op == "<=" || op == ">=" || op == "<=>";
		if (is_comparison)
			return; // valid same-type scoped enum comparison
	}

	// All other binary ops with a scoped enum operand are ill-formed.
	const std::string enum_name = lhs_scoped
									  ? getScopedEnumName(lhs_desc)
									  : getScopedEnumName(rhs_desc);
	throw makeStructuredCompileError(
		context_.diagnostics(), DiagnosticId::ScopedEnumBinaryOperand,
		DiagnosticSeverity::Error, SourceLocation::fromToken(bin_op.get_token()),
		"invalid operands to binary expression involving scoped enum '" +
			enum_name + "' with operator '" + std::string(op) +
			"'; use static_cast for explicit conversion",
		{});
}

void SemanticAnalysis::checkStaticCastQualificationConversion(const StaticCastNode& cast_node) {
	if (cast_node.isCStyleCast()) {
		// [expr.cast]/4: a C-style cast may perform a const_cast, so the
		// implicit-conversion qualification rule does not constrain it.
		return;
	}
	const TypeSpecifierNode& target_type = cast_node.target_type();
	const bool reference_target = target_type.is_reference();
	const bool rvalue_reference_target = target_type.is_rvalue_reference();
	const TypeSpecifierQueryResult source_query = getExpressionTypeQuery(cast_node.expr());
	if (!source_query.hasValue() || !source_query.type.has_value()) {
		return;
	}
	const TypeSpecifierNode& source_type = *source_query.type;
	const auto is_dependent_or_unresolved = [](const TypeSpecifierNode& type) {
		const TypeCategory category = type.type();
		return category == TypeCategory::Invalid || category == TypeCategory::UserDefined || category == TypeCategory::Template ||
			isPlaceholderAutoType(category) || typeIndexContainsDependentPlaceholder(type.type_index());
	};
	if (is_dependent_or_unresolved(target_type) || is_dependent_or_unresolved(source_type)) {
		return;
	}
	// Sema's published source category is the authority; the query result carries
	// the operand's declared type, never a value-category reference marker.
	const ValueCategory source_category = expressionSourceValueCategory(cast_node.expr());
	const CastQualificationKind cast_kind = reference_target ? CastQualificationKind::Reference : CastQualificationKind::Value;
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction transaction(table);
	CastQualificationVerdict verdict = CastQualificationVerdict::NotApplicable;
	CVQualifier referent_cv = CVQualifier::None;
	const CanonicalTypeImport target_import = importCanonicalType(table, target_type);
	const CanonicalTypeImport source_import = importCanonicalType(table, source_type);
	if (target_import.status == CanonicalTypeImportStatus::Supported && source_import.status == CanonicalTypeImportStatus::Supported) {
		const std::optional<CastQualificationShape> target_shape = tryDecomposeCanonicalPointerChain(table, target_import.type);
		const std::optional<CastQualificationShape> source_shape = tryDecomposeCanonicalPointerChain(table, source_import.type);
		if (target_shape.has_value() && source_shape.has_value() && target_shape->terminal_type == source_shape->terminal_type) {
			verdict = classifyCastQualificationConversion(*source_shape, *target_shape, cast_kind);
			referent_cv = target_shape->depth == 0 ? target_shape->terminal_cv : target_shape->levels[0];
		}
	} else {
		const std::optional<IdentityCastQualificationShape> target_shape = tryDecomposeIdentityPointerChain(target_type);
		const std::optional<IdentityCastQualificationShape> source_shape = tryDecomposeIdentityPointerChain(source_type);
		if (target_shape.has_value() && source_shape.has_value() && canonicalIdentityTerminalsEqual(target_shape->identity, source_shape->identity)) {
			verdict = classifyCastQualificationConversion(*source_shape, *target_shape, cast_kind);
			referent_cv = target_shape->depth == 0 ? target_shape->terminal_cv : target_shape->levels[0];
		}
	}
	transaction.rollback();
	if (verdict == CastQualificationVerdict::Valid && reference_target && !rvalue_reference_target && source_category != ValueCategory::LValue) {
		// [expr.static.cast]/3 permits only lvalues to bind an rvalue reference
		// directly; the remaining [dcl.init.ref]/5.2 case is an lvalue reference
		// initialized by an rvalue, which requires a const and non-volatile
		// referent.
		const uint8_t referent_cv_bits = static_cast<uint8_t>(referent_cv);
		const bool const_referent = (referent_cv_bits & static_cast<uint8_t>(CVQualifier::Const)) != 0;
		const bool volatile_referent = (referent_cv_bits & static_cast<uint8_t>(CVQualifier::Volatile)) != 0;
		if (!const_referent || volatile_referent) {
			verdict = CastQualificationVerdict::Invalid;
		}
	}
	if (verdict != CastQualificationVerdict::Invalid) {
		return;
	}
	const std::string_view message = reference_target
		? "static_cast cannot drop cv-qualification when binding a reference or bind an lvalue reference to an rvalue whose referent is not const"
		: "static_cast cannot drop cv-qualification, change pointer depth, or add cv below the outermost pointer without const on every level outside it";
	throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::InvalidStaticCastQualificationConversion, DiagnosticSeverity::Error,
		SourceLocation::fromToken(cast_node.cast_token()), message, {});
}

// Lazy class-template conversion declarations can expose a canonical target
// before their return type is usable by canonical tail planning. Materialize
// exact-target candidates first, then let the selector rank and record a winner.
static void materializeExactTargetLazyConversionOperators(TypeIndex source_type_index, CVQualifier source_cv_qualifier, TypeIndex target_type_index,
	TypeCategory target_category, bool target_has_indirection, SemanticAnalysis& sema) {
	if (!source_type_index.is_valid() || target_has_indirection ||
		target_category == TypeCategory::MemberObjectPointer ||
		target_category == TypeCategory::MemberFunctionPointer) {
		return;
	}
	const TypeIndex canonical_target_type = canonicalize_conversion_target_type(target_type_index, target_category);
	if (!canonical_target_type.is_valid()) {
		return;
	}
	InlineVector<TypeIndex, FlashCpp::InlineVectorSpillFamily::OverloadResolution, 4> pending_types{source_type_index};
	TypeIndexSet visited_types;
	const uint8_t source_cv_bits = static_cast<uint8_t>(source_cv_qualifier);
	for (size_t pending_index = 0; pending_index < pending_types.size(); ++pending_index) {
		const TypeIndex current_type = pending_types[pending_index];
		if (!visited_types.insert(current_type)) {
			continue;
		}
		const TypeInfo* const type_info = tryGetTypeInfo(current_type);
		if (type_info == nullptr) {
			continue;
		}
		const StructTypeInfo* const struct_info = type_info->getStructInfo();
		if (struct_info == nullptr) {
			continue;
		}
		std::vector<const FunctionDeclarationNode*> matching_functions;
		for (const StructMemberFunction& member_function : struct_info->member_functions) {
			if (!member_function.is_conversion_operator() ||
				member_function.conversion_target_type != canonical_target_type ||
				member_function.is_explicit ||
				!member_function.function_decl.is<FunctionDeclarationNode>()) {
				continue;
			}
			const uint8_t member_cv_bits = static_cast<uint8_t>(member_function.cv_qualifier);
			if ((source_cv_bits & ~member_cv_bits) != 0) {
				continue;
			}
			matching_functions.push_back(&member_function.function_decl.as<FunctionDeclarationNode>());
		}
		for (const FunctionDeclarationNode* function_decl : matching_functions) {
			if (function_decl->needs_body_materialization() && struct_info->name.isValid()) {
				LazyMemberInstantiationRegistry::getInstance().markOdrUsed(
					struct_info->name,
					function_decl->decl_node().identifier_token().handle(),
					function_decl->is_const_member_function());
				LazyMemberInstantiationRegistry::getInstance().markOdrUsedAllInClass(struct_info->name);
				(void)sema.ensureMemberFunctionMaterialized(struct_info->name, *function_decl);
			}
		}
		for (const BaseClassSpecifier& base_class : struct_info->base_classes) {
			if (!base_class.is_deferred && base_class.type_index.is_valid()) {
				pending_types.push_back(base_class.type_index);
			}
		}
	}
}

// --- Core conversion annotation helper ---

std::optional<TemplateArgumentVector> SemanticAnalysis::deduceConversionTemplateArguments(
	const TemplateFunctionDeclarationNode& function_template, const TypeSpecifierNode& target_type) {
	const auto& function = function_template.function_decl_node();
	const auto& parameters = function_template.template_parameters();
	CanonicalTypeTable& types = requireFrontendContext().canonicalTypes();
	CanonicalTypeTransaction transaction(types);
	const auto pattern = importCanonicalFunctionTemplateTypePattern(function, function_template, function_template.template_decl_id(), std::nullopt);
	TypeSpecifierNode target = target_type;
	if (target.has_member_class() && !target.has_ordered_declarator()) {
		tryBindPublishedMemberClassEntity(target);
		if (target.has_member_class_entity() || target.has_member_class_type_id()) {
			promoteDeclaratorShapeToOrdered(target);
		}
	}
	tryBindPublishedTypeEntity(target);
	const auto target_import = tryImportSupportedCanonicalWithClassFallback(types, target, CanonicalTypeImportContext::Exact);
	if (!pattern.has_value() || !target_import.has_value() || types.hasDependentTypeComponents(*target_import)) {
		FLASH_LOG_FORMAT(Templates, Trace, "Conversion template import: {} pattern={} target={}", function.decl_node().identifier_token().value(),
			pattern.has_value(), target_import.has_value());
		return std::nullopt;
	}

	// [temp.deduct.conv]: compare the referents. In a value conversion an array
	// or function result decays, and top-level cv is ignored.
	const bool reference_target = target.is_reference();
	const TypeId declared_result = types.expandAliasTemplateDeductionPattern(types.node(pattern->function_type).child);
	const TypeId pattern_referent = canonicalTypeWithoutReference(types, declared_result);
	TypeId pattern_result = pattern_referent;
	TypeId target_result = canonicalTypeWithoutReference(types, types.resolveAliasTemplateSpecializations(*target_import));
	if (!reference_target) {
		const auto [pattern_type, cv] = stripCanonicalTopCv(types, pattern_result);
		const CanonicalTypeNode node = types.node(pattern_type);
		pattern_result = pattern_type;
		if (node.kind == CanonicalTypeKind::Array) {
			pattern_result = types.pointer(types.qualify(node.child, cv));
		} else if (node.kind == CanonicalTypeKind::Function) {
			pattern_result = types.pointer(pattern_type);
		}
	}
	if (!reference_target || pattern_referent == declared_result) {
		target_result = types.withoutTopLevelQualifiers(target_result);
		pattern_result = types.withoutTopLevelQualifiers(pattern_result);
	}
	const auto wrap_result = [&types](TypeId result) {
		// A pointer wrapper lets the deduction engine compare array or function
		// referents without forming a function that returns an array or function.
		return types.function(types.pointer(result), {}, false, CVQualifier::None, ReferenceQualifier::None, false,
			CanonicalCallingConvention::Default, CanonicalDllLinkage::None, ExprId{});
	};
	CanonicalFunctionTemplateTypePattern deduction_pattern{wrap_result(pattern_result), std::nullopt, std::nullopt, pattern->non_type_arguments};
	CanonicalFunctionTemplateTypePattern deduction_target{wrap_result(target_result), std::nullopt, std::nullopt, {}};
	CanonicalTemplateTypeDeduction deduction = deduceCanonicalFunctionTemplateType(types, deduction_pattern, deduction_target,
		function_template.template_decl_id());
	if (deduction.status == CanonicalTemplateDeductionStatus::Mismatch) {
		// The qualification alternative permits removing cv supplied by the
		// pattern, including a qualifier absent from the target (the eventual
		// standard conversion still has to succeed).
		const auto without_cv = [&types](TypeId result) {
			std::vector<CanonicalTypeNode> wrappers;
			for (;;) {
				result = types.withoutTopLevelQualifiers(result);
				const CanonicalTypeNode node = types.node(result);
				if (node.kind != CanonicalTypeKind::Pointer && node.kind != CanonicalTypeKind::Array) {
					break;
				}
				wrappers.push_back(node);
				result = node.child;
			}
			for (const CanonicalTypeNode& wrapper : wrappers | std::views::reverse) {
				if (wrapper.kind == CanonicalTypeKind::Pointer) {
					result = types.pointer(result);
				} else if (hasCanonicalTypeNodeFlag(wrapper.flags, CanonicalTypeNodeFlags::KnownArrayBound)) {
					result = types.array(result, wrapper.array_extent);
				} else {
					result = types.arrayOfUnknownBound(result);
				}
			}
			return result;
		};
		// This retry is only for cv carried by the pattern. An unqualified
		// pattern must retain cv deduced from the target.
		const TypeId unqualified_pattern = without_cv(pattern_result);
		if (unqualified_pattern != pattern_result) {
			deduction_pattern.function_type = wrap_result(unqualified_pattern);
			deduction_target.function_type = wrap_result(without_cv(target_result));
			deduction = deduceCanonicalFunctionTemplateType(types, deduction_pattern, deduction_target, function_template.template_decl_id());
		}
	}
	if (deduction.status != CanonicalTemplateDeductionStatus::Match) {
		FLASH_LOG_FORMAT(Templates, Trace, "Conversion template deduction failed: {} status={} pattern_kind={} target_kind={}",
			function.decl_node().identifier_token().value(), static_cast<int>(deduction.status), static_cast<int>(types.node(pattern_result).kind),
			static_cast<int>(types.node(target_result).kind));
		return std::nullopt;
	}

	Parser::CallArgDeductionInfo bindings;
	for (const CanonicalTemplateTypeBinding& binding : deduction.bindings) {
		const auto argument = Parser::tryMaterializeCanonicalTemplateTypeBinding(types, target, *target_import, binding.argument);
		if (!argument.has_value() || binding.parameter_index >= parameters.size()) {
			FLASH_LOG_FORMAT(Templates, Trace, "Conversion template binding could not be materialized for parameter {}", binding.parameter_index);
			return std::nullopt;
		}
		bindings.param_name_to_arg.emplace(parameters[binding.parameter_index].nameHandle(), *argument);
	}
	for (const CanonicalTemplateNonTypeBinding& binding : deduction.non_type_bindings) {
		if (!binding.argument.is_typed_value || binding.parameter_index >= parameters.size()) {
			return std::nullopt;
		}
		const CanonicalTypeNode value = types.node(binding.argument.typed_value);
		if (value.kind != CanonicalTypeKind::IntegralValue) {
			return std::nullopt;
		}
		const auto& parameter = parameters[binding.parameter_index];
		bindings.param_name_to_arg.emplace(parameter.nameHandle(),
			TemplateTypeArg::makeValue(std::bit_cast<int64_t>(value.array_extent), parameter.type_specifier_node().type_index()));
	}
	auto deduced = parser().deduceTemplateArgsFromCall(parameters, {}, bindings, SIZE_MAX, 0, function.namespace_handle());
	if (!deduced.has_value()) {
		return std::nullopt;
	}
	transaction.commit();
	return deduced;
}

struct SemanticAnalysis::ConversionFunctionTemplateCandidate {
	const TemplateFunctionDeclarationNode* declaration;
	TypeIndex owner_type;
	StringHandle owner_name;
	StringHandle name;
	CVQualifier cv;
	AccessSpecifier access;
	size_t depth;
	TypeId builtin_subscript_target{};
};

std::vector<SemanticAnalysis::ConversionFunctionTemplateCandidate> SemanticAnalysis::collectConversionFunctionTemplates(
	const TypeSpecifierNode& source_type, ValueCategory source_value_category) {
	std::vector<ConversionFunctionTemplateCandidate> candidates;
	const StructTypeInfo* source = structInfoFromWalkTypeIndex(source_type.type_index());
	if (!source || source_type.runtime_pointer_depth() != 0 || source_type.is_array_object()) {
		return candidates;
	}
	struct PendingClass {
		const StructTypeInfo* info;
		TypeIndex type;
		size_t depth;
	};
	std::vector<PendingClass> pending{{source, source_type.type_index(), 0}};
	StructInfoSet visited;
	const auto source_cv = static_cast<uint8_t>(source_type.cv_qualifier());
	for (size_t index = 0; index < pending.size(); ++index) {
		const PendingClass current = pending[index];
		if (!visited.insert(current.info)) {
			continue;
		}
		for (const BaseClassSpecifier& base : current.info->base_classes) {
			// Access applies to the selected receiver after ranking, so a
			// non-public base can still contribute candidates here.
			if (const TypeInfo* base_type = tryGetTypeInfo(canonicalize_type_alias(base.type_index).resolvedTypeIndex());
				base_type != nullptr && !base_type->isDependentPlaceholder() && base_type->getStructInfo() != nullptr) {
				pending.push_back({base_type->getStructInfo(), base_type->registeredTypeIndex().withCategory(TypeCategory::Struct), current.depth + 1});
			}
		}
		for (const StructMemberFunction& member : current.info->member_functions) {
			const auto* function_template = member.function_decl.get_if<TemplateFunctionDeclarationNode>();
			if (function_template == nullptr) {
				continue;
			}
			const bool allows_category = canonicalConversionOperatorAllowsValueCategory(member.ref_qualifier, source_value_category) ||
				(member.ref_qualifier == ReferenceQualifier::LValueReference && member.cv_qualifier == CVQualifier::Const);
			if (!allows_category || (source_cv & ~static_cast<uint8_t>(member.cv_qualifier)) != 0) {
				continue;
			}
			const FunctionDeclarationNode& function = function_template->function_decl_node();
			const StringHandle member_name = member.getName();
			if (member.operator_kind != OverloadableOperator::None || !member_name.view().starts_with("operator ") ||
				function.is_variadic() || !function.parameter_nodes().empty()) {
				continue;
			}
			candidates.push_back({function_template, current.type, current.info->name, member_name, member.cv_qualifier, member.access, current.depth});
		}
	}
	return candidates;
}

std::optional<UserDefinedConversionOperatorSelection> SemanticAnalysis::trySelectConversionFunctionTemplate(
	const TypeSpecifierNode& source_type, const TypeSpecifierNode& target_type, ConversionFunctionContext conversion_context,
	ValueCategory source_value_category, FunctionTemplateInstantiation instantiation) {
	if (!isParserAttached()) {
		return std::nullopt;
	}
	const auto templates = collectConversionFunctionTemplates(source_type, source_value_category);
	return selectConversionFunctionTemplate(templates, target_type, conversion_context, source_value_category, instantiation);
}

std::optional<UserDefinedConversionOperatorSelection> SemanticAnalysis::selectBestUserDefinedConversion(
	const TypeSpecifierNode& source_type, const TypeSpecifierNode& target_type, ConversionFunctionContext conversion_context,
	bool allow_explicit, ValueCategory source_value_category, FunctionTemplateInstantiation instantiation) {
	const auto non_template = trySelectUserDefinedConversionOperator(source_type, target_type, allow_explicit, source_value_category);
	if (non_template.has_value() && !non_template->ambiguous && non_template->function != nullptr &&
		non_template->trailing_standard_rank == ConversionRank::ExactMatch &&
		(!target_type.is_reference() || conversionOperatorResultBindsLvalueReference(*non_template, target_type))) {
		return non_template;
	}
	FrontendContext* context = frontendContext();
	bool use_template_selection = false;
	std::optional<UserDefinedConversionOperatorSelection> template_selection;
	auto decide_template_selection = [&]() {
		use_template_selection = false;
		if (!template_selection.has_value()) {
			return;
		}
		if (!non_template.has_value()) {
			use_template_selection = true;
			return;
		}
		if (non_template->ambiguous || non_template->function == nullptr) {
			return;
		}
		if (template_selection->ambiguous || template_selection->function == nullptr) {
			return;
		}
		const bool non_template_direct = conversionOperatorResultBindsLvalueReference(*non_template, target_type);
		const bool template_direct = conversionOperatorResultBindsLvalueReference(*template_selection, target_type);
		if (non_template_direct != template_direct) {
			use_template_selection = template_direct;
			return;
		}
		use_template_selection = template_selection->trailing_standard_rank < non_template->trailing_standard_rank;
	};
	if (context != nullptr && isParserAttached()) {
		const auto templates = collectConversionFunctionTemplates(source_type, source_value_category);
		if (!templates.empty()) {
			Parser::ScopedParserCheckpointDeferral checkpoint_deferral(parser());
			FrontendScratchTransaction transaction = context->beginScratchTransaction();
			Parser::ScopedParserCheckpointSuppression checkpoint_suppression(parser());
			template_selection = selectConversionFunctionTemplate(templates, target_type, conversion_context, source_value_category, instantiation);
			decide_template_selection();
			checkpoint_suppression.suppress();
			if (use_template_selection || !template_selection.has_value() || template_selection->ambiguous || template_selection->function == nullptr) {
				transaction.commit();
			}
		} else {
			decide_template_selection();
		}
	} else {
		if (isParserAttached()) {
			template_selection = trySelectConversionFunctionTemplate(source_type, target_type, conversion_context, source_value_category, instantiation);
		}
		decide_template_selection();
	}
	if (use_template_selection) {
		return template_selection;
	}
	return non_template;
}

std::optional<UserDefinedConversionOperatorSelection> SemanticAnalysis::selectBestUserDefinedConversionForOverloadResolution(
	const TypeSpecifierNode& source_type, const TypeSpecifierNode& target_type, ConversionFunctionContext conversion_context,
	bool allow_explicit, ValueCategory source_value_category, FunctionTemplateInstantiation instantiation) {
	return selectBestUserDefinedConversion(source_type, target_type, conversion_context, allow_explicit, source_value_category, instantiation);
}

std::optional<UserDefinedConversionOperatorSelection> SemanticAnalysis::selectConversionFunctionTemplate(
	std::span<const ConversionFunctionTemplateCandidate> templates, const TypeSpecifierNode& target_type,
	ConversionFunctionContext conversion_context, ValueCategory source_value_category, FunctionTemplateInstantiation instantiation) {
	if (templates.empty()) {
		return std::nullopt;
	}
	struct Candidate {
		UserDefinedConversionOperatorSelection selection;
		size_t template_index;
		size_t depth;
		bool direct_lvalue_binding;
	};
	const bool target_lvalue_reference = target_type.is_lvalue_reference();
	const bool target_accepts_temporary = target_type.is_rvalue_reference() || target_type.top_level_cv_qualifier() == CVQualifier::Const;
	auto evaluate_candidate = [&](const ConversionFunctionTemplateCandidate& member, size_t template_index,
		FunctionTemplateInstantiation candidate_instantiation, Candidate& candidate) -> bool {
		const auto& function_template = *member.declaration;
		const auto arguments = deduceConversionTemplateArguments(function_template, target_type);
		if (!arguments.has_value() || (functionTemplateHasAssociatedConstraints(function_template) &&
			!functionTemplateConstraintsProven(function_template,
				std::span<const TemplateParameterNode>(function_template.template_parameters()), *arguments, *arguments))) {
			return false;
		}
		CanonicalTypeTable& types = requireFrontendContext().canonicalTypes();
		const TypeInfo* owner_info = tryGetTypeInfo(member.owner_type);
		const std::optional<TypeId> owner_specialization = owner_info != nullptr ? tryResolveCanonicalMemberTemplateOwner(types, *owner_info) : std::nullopt;
		TypeId specialization_key{};
		if (owner_specialization.has_value()) {
			specialization_key = tryBuildCanonicalClassSpecializationKey(types, function_template.template_decl_id(),
				std::span<const TemplateParameterNode>(function_template.template_parameters()), *arguments, *owner_specialization).value_or(TypeId{});
		}
		const auto signature = parser().try_instantiate_member_function_template_explicit_candidate(member.owner_name.view(), member.name.view(),
			*arguments, candidate_instantiation, &function_template, source_value_category);
		const FunctionDeclarationNode* instantiated = signature.has_value() ? signature->get_if<FunctionDeclarationNode>() : nullptr;
		if (instantiated == nullptr || (conversion_context == ConversionFunctionContext::Implicit && instantiated->is_explicit())) {
			return false;
		}
		const TypeSpecifierNode& result = instantiated->decl_node().type_specifier_node();
		const bool direct_lvalue_binding = target_lvalue_reference && result.is_lvalue_reference();
		if (target_type.is_reference() && !direct_lvalue_binding && !target_accepts_temporary) {
			return false;
		}
		const auto tail = tryBuildCanonicalConversionFunctionTailPlan(result, target_type, source_value_category);
		if (!tail.has_value() || !tail->is_valid || tail->rank > ConversionRank::QualificationAdjustment) {
			FLASH_LOG_FORMAT(Templates, Trace, "Conversion template tail rejected: {} result={} target={}", member.name.view(),
				result.getReadableString(), target_type.getReadableString());
			return false;
		}
		UserDefinedConversionOperatorSelection selection;
		selection.function = instantiated;
		selection.conversion_template = &function_template;
		selection.compatibility_declaring_type_index = member.owner_type;
		selection.template_specialization = specialization_key;
		selection.trailing_standard_kind = tail->kind;
		selection.trailing_standard_rank = tail->rank;
		selection.member_cv_qualifier = member.cv;
		selection.access = member.access;
		candidate = {selection, template_index, member.depth, direct_lvalue_binding};
		return true;
	};
	FrontendContext& context = requireFrontendContext();
	std::optional<UserDefinedConversionOperatorSelection> ambiguous_selection;
	size_t winner_template_index = SIZE_MAX;
	{
		Parser::ScopedParserCheckpointDeferral checkpoint_deferral(parser());
		FrontendScratchTransaction transaction = context.beginScratchTransaction();
		Parser::ScopedParserCheckpointSuppression checkpoint_suppression(parser());
		std::vector<Candidate> candidates;
		candidates.reserve(templates.size());
		for (size_t index = 0; index < templates.size(); ++index) {
			Candidate candidate{};
			if (evaluate_candidate(templates[index], index, FunctionTemplateInstantiation::SignatureOnly, candidate)) {
				candidates.push_back(std::move(candidate));
			}
		}
		const auto is_better = [this, source_value_category](const Candidate& lhs, const Candidate& rhs) {
			if (lhs.direct_lvalue_binding != rhs.direct_lvalue_binding) {
				return lhs.direct_lvalue_binding;
			}
			if (lhs.depth != rhs.depth) {
				return lhs.depth < rhs.depth;
			}
			const uint8_t lhs_cv = static_cast<uint8_t>(lhs.selection.member_cv_qualifier);
			const uint8_t rhs_cv = static_cast<uint8_t>(rhs.selection.member_cv_qualifier);
			if (lhs_cv != rhs_cv) {
				return (lhs_cv & ~rhs_cv) == 0;
			}
			const auto& lhs_template = *lhs.selection.conversion_template;
			const auto& rhs_template = *rhs.selection.conversion_template;
			const ReferenceQualifier preferred_ref = source_value_category == ValueCategory::LValue ? ReferenceQualifier::LValueReference
				: ReferenceQualifier::RValueReference;
			const bool lhs_preferred_ref = lhs_template.function_decl_node().function_reference_qualifier() == preferred_ref;
			const bool rhs_preferred_ref = rhs_template.function_decl_node().function_reference_qualifier() == preferred_ref;
			if (lhs_preferred_ref != rhs_preferred_ref) {
				return lhs_preferred_ref;
			}
			if (lhs.selection.trailing_standard_rank != rhs.selection.trailing_standard_rank) {
				return lhs.selection.trailing_standard_rank < rhs.selection.trailing_standard_rank;
			}
			const CanonicalTemplatePartialOrdering ordering = compareFunctionTemplatePartialOrdering(lhs_template, rhs_template);
			if (ordering != CanonicalTemplatePartialOrdering::Equivalent) {
				return ordering == CanonicalTemplatePartialOrdering::FirstMoreSpecialized;
			}
			const bool lhs_constrained = functionTemplateHasAssociatedConstraints(lhs_template);
			const bool rhs_constrained = functionTemplateHasAssociatedConstraints(rhs_template);
			if (lhs_constrained != rhs_constrained) {
				return lhs_constrained;
			}
			return lhs_constrained && FlashCpp::detail::compareMemberTemplateConstraints(requireFrontendContext().canonicalTypes(), lhs_template,
				rhs_template) == FlashCpp::detail::ConstraintSubsumptionOrdering::FirstSubsumesSecond;
		};
		const Candidate* best = nullptr;
		bool is_ambiguous = false;
		for (const Candidate& candidate : candidates) {
			if (std::ranges::any_of(candidates, [&](const Candidate& other) { return &other != &candidate && is_better(other, candidate); })) {
				continue;
			}
			if (best != nullptr) {
				is_ambiguous = true;
				break;
			}
			best = &candidate;
		}
		if (best != nullptr && is_ambiguous) {
			ambiguous_selection = best->selection;
			ambiguous_selection->function = nullptr;
			ambiguous_selection->ambiguous = true;
			ambiguous_selection->template_specialization = TypeId{};
			ambiguous_selection->trailing_base_target = TypeId{};
		} else if (best != nullptr) {
			winner_template_index = best->template_index;
		}
		checkpoint_suppression.suppress();
		transaction.rollback();
	}
	if (ambiguous_selection.has_value()) {
		return ambiguous_selection;
	}
	if (winner_template_index == SIZE_MAX) {
		return std::nullopt;
	}
	// Candidate probes are speculative: re-evaluate only the winner in the
	// enclosing publication boundary so its signature or definition commits
	// together with its canonical specialization identity.
	Parser::ScopedParserCheckpointDeferral checkpoint_deferral(parser());
	FrontendScratchTransaction transaction = context.beginScratchTransaction();
	Parser::ScopedParserCheckpointSuppression checkpoint_suppression(parser());
	Candidate winner{};
	std::optional<UserDefinedConversionOperatorSelection> result;
	if (evaluate_candidate(templates[winner_template_index], winner_template_index, instantiation, winner)) {
		result = winner.selection;
	}
	checkpoint_suppression.suppress();
	if (result.has_value()) {
		transaction.commit();
	}
	return result;
}

std::optional<UserDefinedConversionOperatorSelection> SemanticAnalysis::selectBuiltinSubscriptConversionTemplate(
	const CanonicalTypeDesc& source, TypeId target, ValueCategory source_category, std::span<const ConversionFunctionTemplateCandidate> templates,
	FunctionTemplateInstantiation instantiation) {
	const TypeSpecifierNode target_syntax = materializeTypeSpecifier(adoptPublishedStructuralType(source, target));
	return selectConversionFunctionTemplate(templates, target_syntax, ConversionFunctionContext::Implicit, source_category, instantiation);
}

std::optional<SemanticAnalysis::BuiltinSubscriptConversion> SemanticAnalysis::selectBuiltinSubscriptConversion(const CanonicalTypeDesc& source,
	ValueCategory source_category, FunctionTemplateInstantiation instantiation) {
	const TypeInfo* source_info = tryGetTypeInfo(source.type_index);
	if (source_info == nullptr) {
		return std::nullopt;
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const CanonicalTypeImport imported = importCanonicalClassTypeInfo(table, *source_info);
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		return std::nullopt;
	}

	std::vector<BuiltinSubscriptConversion> candidates;
	{
		CanonicalTypeTransaction transaction(table);
		const TypeId source_type = table.qualify(imported.type, source.base_cv);
		const auto conversions = collectCanonicalConversionOperators(table, source_type, ConversionFunctionContext::Implicit, source_category);
		for (const auto& conversion : conversions) {
			if (const auto target = getBuiltinSubscriptConversionTarget(table, conversion.return_type)) {
				candidates.push_back({target->pointer_type, conversion.selection});
				candidates.back().selection.trailing_standard_kind = target->trailing_conversion;
			}
		}
		if (!candidates.empty()) {
			transaction.commit();
		}
	}

	std::vector<TypeId> template_targets;
	std::vector<ConversionFunctionTemplateCandidate> templates;
	if (isParserAttached()) {
		const TypeSpecifierNode source_syntax = materializeTypeSpecifier(source);
		templates = collectConversionFunctionTemplates(source_syntax, source_category);
		for (auto& member : templates) {
			// [temp.deduct.conv] needs a target type. A conversion whose return
			// type already denotes a pointer or array reference can supply one.
			CanonicalTypeTransaction transaction(table);
			const auto& function = member.declaration->function_decl_node();
			TypeSpecifierNode return_type = function.decl_node().type_specifier_node();
			tryBindPublishedTypeEntity(return_type);
			const auto return_id = tryImportSupportedCanonicalWithClassFallback(table, return_type, CanonicalTypeImportContext::Exact);
			if (!return_id || table.hasDependentTypeComponents(*return_id)) {
				continue;
			}
			const auto target = getBuiltinSubscriptConversionTarget(table, *return_id);
			if (!target) {
				continue;
			}
			member.builtin_subscript_target = target->pointer_type;
			if (std::ranges::find(template_targets, target->pointer_type) == template_targets.end()) {
				template_targets.push_back(target->pointer_type);
				transaction.commit();
			}
		}
	}

	std::vector<ConversionFunctionTemplateCandidate> templates_for_target;
	for (const TypeId target : template_targets) {
		// Keep the ordinary conversion when both provide the same pointer
		// operand type. Distinct operand types still compete for built-in [].
		if (std::ranges::any_of(candidates, [target](const BuiltinSubscriptConversion& candidate) { return candidate.pointer_type == target; })) {
			continue;
		}
		templates_for_target.clear();
		std::ranges::copy_if(templates, std::back_inserter(templates_for_target),
			[target](const auto& member) { return member.builtin_subscript_target == target; });
		if (auto selected = selectBuiltinSubscriptConversionTemplate(source, target, source_category, templates_for_target,
			FunctionTemplateInstantiation::SignatureOnly)) {
			candidates.push_back({target, *selected});
		}
	}

	std::optional<BuiltinSubscriptConversion> best;
	for (const BuiltinSubscriptConversion& candidate : candidates) {
		const auto candidate_cv = static_cast<uint8_t>(candidate.selection.member_cv_qualifier);
		// Prefer the better implicit object binding when that conversion
		// can also supply the other candidate's pointer through qualification.
		const bool dominated = std::ranges::any_of(candidates, [&](const BuiltinSubscriptConversion& other) {
			const auto other_cv = static_cast<uint8_t>(other.selection.member_cv_qualifier);
			if (other_cv == candidate_cv || (other_cv & ~candidate_cv) != 0 || other.selection.ambiguous) {
				return false;
			}
			CanonicalTypeTransaction transaction(table);
			const ConversionPlan plan = buildCanonicalStructuralConversionPlan(table, other.pointer_type, candidate.pointer_type);
			return plan.is_valid && (plan.kind == StandardConversionKind::None || plan.kind == StandardConversionKind::QualificationAdjustment);
		});
		if (!dominated) {
			if (best) {
				best->selection.ambiguous = true;
				return best;
			}
			best = candidate;
		}
	}
	if (best && !best->selection.ambiguous && best->selection.conversion_template && instantiation == FunctionTemplateInstantiation::Definition) {
		templates_for_target.clear();
		std::ranges::copy_if(templates, std::back_inserter(templates_for_target),
			[&best](const auto& member) { return member.declaration == best->selection.conversion_template; });
		const auto selected = selectBuiltinSubscriptConversionTemplate(source, best->pointer_type, source_category, templates_for_target,
			FunctionTemplateInstantiation::Definition);
		if (!selected || selected->ambiguous || selected->conversion_template != best->selection.conversion_template) {
			throw InternalError("Selected built-in subscript conversion template could not be materialized");
		}
		best->selection = *selected;
	}
	return best;
}

ArgumentConversionInfo SemanticAnalysis::buildCallArgumentConversion(const TypeSpecifierNode& argument_type, const TypeSpecifierNode& parameter_type,
	const ASTNode* argument_node) {
	const ArgumentConversionInfo conversion = buildArgumentConversionInfo(argument_type, parameter_type, argument_node);
	if (!is_struct_type(argument_type.category()) || argument_node == nullptr ||
		(conversion.is_valid && conversion.rank != ConversionRank::UserDefined) ||
		(conversion.is_valid && conversion.trailing_standard_rank == ConversionRank::ExactMatch && !parameter_type.is_reference())) {
		return conversion;
	}
	const ValueCategory source_category = argument_type.is_lvalue_reference() ? ValueCategory::LValue : inferExpressionValueCategory(*argument_node);
	const auto selected = selectBestUserDefinedConversion(argument_type, parameter_type, ConversionFunctionContext::Implicit, false, source_category,
		FunctionTemplateInstantiation::SignatureOnly);
	if (!selected.has_value()) {
		return conversion;
	}
	if (selected->ambiguous) {
		// [over.best.ics]/12: an ambiguous conversion sequence is treated as a
		// user-defined conversion sequence indistinguishable from any other
		// user-defined sequence. It stays viable; binding the selected argument
		// diagnoses it, and it ties against every other user-defined candidate.
		ArgumentConversionInfo ambiguous_sequence{ConversionRank::UserDefined, &parameter_type, true, ConversionRank::NoMatch};
		return ambiguous_sequence;
	}
	if (selected->function == nullptr) {
		return conversion;
	}
	ArgumentConversionInfo selected_info{ConversionRank::UserDefined, &parameter_type, true, selected->trailing_standard_rank};
	selected_info.user_defined_identity = makeUserDefinedConversionFunctionIdentity(*selected);
	if (!hasUserDefinedConversionIdentity(selected_info)) {
		selected_info.trailing_standard_rank = ConversionRank::NoMatch;
	} else {
		selected_info.derived_base_pointer_target = selected->trailing_base_target;
	}
	if (!conversion.is_valid) {
		return selected_info;
	}
	if (selected->conversion_template == nullptr) {
		return conversion;
	}
	const bool selected_direct = conversionOperatorResultBindsLvalueReference(*selected, parameter_type);
	if (selected_direct || selected->trailing_standard_rank < conversion.trailing_standard_rank) {
		return selected_info;
	}
	return conversion;
}

bool SemanticAnalysis::currentContextCanAccessMember(const StructTypeInfo& owner, AccessSpecifier access) const {
	if (access == AccessSpecifier::Public || context_.isAccessControlDisabled()) {
		return true;
	}
	const TypeIndex accessing_type_index = getCurrentAccessingTypeIndex();
	const TypeIndex owner_type_index = owner.own_type_index_.value_or(TypeIndex{});
	if (hasCurrentFunctionFriendAccess(owner)) {
		return true;
	}
	const StructTypeInfo* accessing_struct = accessing_type_index.is_valid() ? tryGetStructTypeInfo(accessing_type_index) : nullptr;
	for (const StructTypeInfo* current_class = accessing_struct; current_class != nullptr; current_class = current_class->getEnclosingClass()) {
		const TypeIndex current_type_index = current_class->own_type_index_.value_or(TypeIndex{});
		if (!current_type_index.is_valid()) {
			continue;
		}
		if (hasFriendClassAccess(owner, current_type_index)) {
			return true;
		}
		if (access == AccessSpecifier::Private && current_type_index == owner_type_index) {
			return true;
		}
		if (access == AccessSpecifier::Protected && owner_type_index.is_valid() && isDerivedFrom(current_type_index, owner_type_index, true)) {
			return true;
		}
	}
	return false;
}

bool SemanticAnalysis::receiverBaseIsAccessible(TypeIndex source_type_index, TypeIndex declaring_type_index) const {
	if (!source_type_index.is_valid() || !declaring_type_index.is_valid()) {
		return false;
	}
	if (source_type_index == declaring_type_index) {
		return true;
	}
	OverloadVector<TypeIndex, 4> pending;
	pending.push_back(source_type_index);
	TypeIndexSet visited;
	while (!pending.empty()) {
		const TypeIndex current_type_index = pending.back();
		pending.pop_back();
		if (!visited.insert(current_type_index)) {
			continue;
		}
		const StructTypeInfo* current = tryGetStructTypeInfo(current_type_index);
		if (current == nullptr) {
			continue;
		}
		for (const BaseClassSpecifier& base : current->base_classes) {
			if (!currentContextCanAccessMember(*current, base.access)) {
				continue;
			}
			if (base.type_index == declaring_type_index) {
				return true;
			}
			pending.push_back(base.type_index);
		}
	}
	return false;
}

static const StructTypeInfo* resolveUsingDeclarationTarget(const StructTypeInfo& owner, const ClassUsingDeclaration& declaration) {
	if (declaration.target_type_index.is_valid()) {
		return tryGetStructTypeInfo(declaration.target_type_index);
	}
	for (size_t base_index = 0; base_index < owner.base_classes.size(); ++base_index) {
		const BaseClassSpecifier& base = owner.base_classes[base_index];
		if (!classUsingDeclarationTargetsBase(declaration, base, base_index)) {
			continue;
		}
		if (const StructTypeInfo* target = tryGetStructTypeInfo(base.type_index)) {
			return target;
		}
	}
	OverloadVector<const StructTypeInfo*, 4> pending;
	for (const BaseClassSpecifier& base : owner.base_classes) {
		if (const StructTypeInfo* info = tryGetStructTypeInfo(base.type_index); info != nullptr) {
			pending.push_back(info);
		}
	}
	StructInfoSet visited;
	while (!pending.empty()) {
		const StructTypeInfo* current = pending.back();
		pending.pop_back();
		if (current == nullptr || !visited.insert(current)) {
			continue;
		}
		const TypeInfo* current_info = current->own_type_index_.has_value() ? tryGetTypeInfo(*current->own_type_index_) : nullptr;
		if (current->name == declaration.target_name ||
			(current_info != nullptr && current_info->baseTemplateName() == declaration.target_name)) {
			return current;
		}
		for (const BaseClassSpecifier& base : current->base_classes) {
			if (const StructTypeInfo* info = tryGetStructTypeInfo(base.type_index); info != nullptr) {
				pending.push_back(info);
			}
		}
	}
	return nullptr;
}

bool SemanticAnalysis::conversionIsExposedByUsingDeclaration(
	const StructTypeInfo& source, const StructTypeInfo& declaring, StringHandle member_name) const {
	if (!member_name.isValid()) {
		return false;
	}
	const TypeIndex declaring_type = declaring.own_type_index_.value_or(TypeIndex{});
	if (!declaring_type.is_valid()) {
		return false;
	}
	OverloadVector<const StructTypeInfo*, 4> pending;
	pending.push_back(&source);
	StructInfoSet visited;
	while (!pending.empty()) {
		const StructTypeInfo* current = pending.back();
		pending.pop_back();
		if (current == nullptr || !visited.insert(current)) {
			continue;
		}
		if (current->declaration_node != nullptr) {
			for (const ClassUsingDeclaration& using_declaration : current->declaration_node->class_using_declarations()) {
				if (using_declaration.member_name != member_name ||
					!currentContextCanAccessMember(*current, using_declaration.access)) {
					continue;
				}
				const StructTypeInfo* target = resolveUsingDeclarationTarget(*current, using_declaration);
				if (target == nullptr) {
					continue;
				}
				const TypeIndex target_type = target->own_type_index_.value_or(TypeIndex{});
				if (target_type == declaring_type || (target_type.is_valid() && isDerivedFrom(target_type, declaring_type, false))) {
					return true;
				}
			}
		}
		for (const BaseClassSpecifier& base : current->base_classes) {
			if (!currentContextCanAccessMember(*current, base.access)) {
				continue;
			}
			if (const StructTypeInfo* base_info = tryGetStructTypeInfo(base.type_index); base_info != nullptr) {
				pending.push_back(base_info);
			}
		}
	}
	return false;
}

bool SemanticAnalysis::checkSelectedConversionOperatorAccess(const ASTNode& expr_node, CanonicalTypeId target_type_id,
	const UserDefinedConversionOperatorSelection& selected_conversion, SemanticContextFlags context_flags, TypeIndex source_type_index) {
	if (selected_conversion.function == nullptr) {
		return false;
	}
	if (selected_conversion.function->is_deleted()) {
		const Token token = FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(expr_node).value_or(Token{});
		throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::DeletedFunctionCall, DiagnosticSeverity::Error,
			SourceLocation::fromToken(token), "Call to a deleted conversion function", {});
	}
	const TypeInfo* const declaring_type_info = selected_conversion.declaring_type
		? tryFindCanonicalOverloadClassTypeInfo(
			requireFrontendContext().canonicalTypes(), selected_conversion.declaring_type)
		: tryGetTypeInfo(selected_conversion.compatibility_declaring_type_index);
	const StructTypeInfo* const declaring_struct_info = declaring_type_info != nullptr ? declaring_type_info->getStructInfo() : nullptr;
	if (declaring_struct_info == nullptr || !declaring_struct_info->name.isValid()) {
		return false;
	}
	const StringHandle conversion_name = selected_conversion.function->decl_node().identifier_token().handle();
	// [class.access]: accessibility applies after overload ranking selected this
	// conversion function, so an inaccessible operator is diagnosed here rather
	// than dropped as a candidate.
	const Token access_token =
		FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(expr_node).value_or(Token{});
	checkMemberAccess(
		selected_conversion.access,
		*declaring_struct_info,
		access_token,
		conversion_name,
		false,
		declaring_struct_info->own_type_index_.value_or(TypeIndex{}),
		TypeIndex{});
	if (source_type_index.is_valid() && declaring_struct_info->own_type_index_.has_value()) {
		// [class.access.base]: the receiver conversion from the source object to
		// the declaring subobject is checked after ranking. An inaccessible base
		// still contributes candidates from a member context where it is usable,
		// and a using-declaration that exposes the member also exposes its base.
		const TypeIndex declaring_type_index = *declaring_struct_info->own_type_index_;
		if (source_type_index != declaring_type_index) {
			const DerivedBaseConversionInfo receiver_conversion = classifyDerivedBaseConversion(
				source_type_index, declaring_type_index, getCurrentAccessingTypeIndex());
			if (receiver_conversion.kind == DerivedBaseConversionKind::Inaccessible) {
				StringHandle conversion_member_name = conversion_name;
				for (const StructMemberFunction& member : declaring_struct_info->member_functions) {
					if (member.function_decl.is<FunctionDeclarationNode>() &&
						&member.function_decl.as<FunctionDeclarationNode>() == selected_conversion.function) {
						conversion_member_name = member.getName();
						break;
					}
				}
				const StructTypeInfo* source_struct_info = tryGetStructTypeInfo(source_type_index);
				const bool accessible =
					receiverBaseIsAccessible(source_type_index, declaring_type_index) ||
					(source_struct_info != nullptr &&
						conversionIsExposedByUsingDeclaration(*source_struct_info, *declaring_struct_info, conversion_member_name));
				if (!accessible) {
					throw makeStructuredCompileError(
						context_.diagnostics(),
						DiagnosticId::InaccessibleDerivedToBaseConversion,
						DiagnosticSeverity::Error,
						SourceLocation::fromToken(access_token),
						"Cannot convert to an inaccessible base class",
						{});
				}
			}
		}
	}
	if (selected_conversion.trailing_standard_kind == StandardConversionKind::DerivedToBase) {
		// [class.access.base]: the derived-to-base step of the selected conversion
		// must itself be accessible. Ranking keeps inaccessible paths viable so
		// access applies after selection; diagnose an inaccessible base here.
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		TypeSpecifierNode return_type = selected_conversion.function->decl_node().type_specifier_node();
		TypeSpecifierNode target_type = materializeTypeSpecifier(type_context_.get(target_type_id));
		tryBindPublishedTypeEntity(return_type);
		tryBindPublishedTypeEntity(target_type);
		const CanonicalTypeImport return_import = importCanonicalOverloadNominalType(table, return_type);
		const CanonicalTypeImport target_import = importCanonicalOverloadNominalType(table, target_type);
		if (return_import.status == CanonicalTypeImportStatus::Supported && target_import.status == CanonicalTypeImportStatus::Supported) {
			TypeId return_class = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, return_import.type)).first;
			TypeId target_class = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, target_import.type)).first;
			const bool is_pointer_tail = table.node(return_class).kind == CanonicalTypeKind::Pointer &&
				table.node(target_class).kind == CanonicalTypeKind::Pointer;
			if (is_pointer_tail) {
				return_class = stripCanonicalTopCv(table, table.node(return_class).child).first;
				target_class = stripCanonicalTopCv(table, table.node(target_class).child).first;
			}
			const std::optional<DerivedBaseConversionKind> base_conversion = classifyCanonicalDerivedBaseConversion(table, return_class, target_class);
			if (base_conversion == DerivedBaseConversionKind::Inaccessible) {
				throw makeStructuredCompileError(
					context_.diagnostics(),
					is_pointer_tail ? DiagnosticId::InaccessibleDerivedToBasePointerConversion : DiagnosticId::InaccessibleDerivedToBaseConversion,
					DiagnosticSeverity::Error,
					SourceLocation::fromToken(access_token),
					"Cannot convert to an inaccessible base class",
					{});
			}
		}
	}
	if (hasFlag(context_flags, SemanticContextFlags::UnevaluatedOperand)) {
		return true;
	}
	if (conversion_name.isValid()) {
		const bool conversion_is_const = hasCVQualifier(selected_conversion.member_cv_qualifier, CVQualifier::Const);
		LazyMemberInstantiationRegistry::getInstance().markOdrUsed(declaring_struct_info->name, conversion_name, conversion_is_const);
		LazyMemberInstantiationRegistry::getInstance().markOdrUsedAllInClass(declaring_struct_info->name);
	}
	if (selected_conversion.function->needs_body_materialization()) {
		ensureMemberFunctionMaterialized(declaring_struct_info->name, *selected_conversion.function);
	}
	return true;
}

const ConstructorDeclarationNode* selectTrailingBaseConstructor(
	const CanonicalTypeDesc& target_desc, const UserDefinedConversionOperatorSelection& selected_conversion) {
	if (selected_conversion.trailing_standard_kind != StandardConversionKind::DerivedToBase ||
		target_desc.category() != TypeCategory::Struct || target_desc.ref_qualifier != ReferenceQualifier::None ||
		!target_desc.pointer_levels.empty()) {
		return nullptr;
	}
	TypeInfo* target_type_info = target_desc.type_index.is_valid() ? tryGetTypeInfoMut(target_desc.type_index) : nullptr;
	StructTypeInfo* target_struct_info = target_type_info != nullptr ? target_type_info->getStructInfo() : nullptr;
	if (target_struct_info == nullptr) {
		throw InternalError("Sema-selected base-tail conversion has no target class declaration");
	}
	(void)synthesizeImplicitCopyConstructor(
		*target_struct_info, target_desc.type_index, *target_type_info, target_struct_info->name);
	const TypeSpecifierNode conversion_return_type = selected_conversion.function->decl_node().type_specifier_node();
	const bool prefer_move_ctor = !conversion_return_type.is_lvalue_reference();
	SemanticAnalysis* sema = requireFrontendContext().semanticAnalysis();
	if (sema == nullptr) {
		return nullptr;
	}
	SemanticConstructorSelectionDetails selection_details;
	const ConstructorDeclarationNode* same_type_ctor = sema->selectSameTypeConstructorForClass(*target_struct_info,
		prefer_move_ctor ? ValueCategory::XValue : ValueCategory::LValue,
		conversion_return_type.cv_qualifier(), Token{}, selection_details);
	return same_type_ctor;
}

bool SemanticAnalysis::annotateSelectedConversionOperator(const ASTNode& expr_node, CanonicalTypeId expr_type_id, CanonicalTypeId target_type_id,
	const UserDefinedConversionOperatorSelection& selected_conversion, SemanticContextFlags context_flags) {
	if (!checkSelectedConversionOperatorAccess(expr_node, target_type_id, selected_conversion, context_flags,
			type_context_.get(expr_type_id).type_index)) {
		return false;
	}
	ImplicitCastInfo cast_info;
	cast_info.source_type_id = expr_type_id;
	cast_info.target_type_id = target_type_id;
	cast_info.cast_kind = StandardConversionKind::UserDefined;
	cast_info.value_category_after = ValueCategory::PRValue;
	cast_info.selected_conversion_function = selected_conversion.function;
	cast_info.trailing_standard_conversion = selected_conversion.trailing_standard_kind;
	cast_info.trailing_constructor = selectTrailingBaseConstructor(type_context_.get(target_type_id), selected_conversion);
	const CastInfoIndex idx = allocateCastInfo(cast_info);
	SemanticSlot slot;
	slot.type_id = target_type_id;
	slot.cast_info_index = idx;
	slot.value_category = ValueCategory::PRValue;
	setSlot(expr_node, slot);
	stats_.slots_filled++;
	return true;
}

bool SemanticAnalysis::tryAnnotateExplicitConversionByTypeId(
	const ASTNode& slot_expression,
	const ASTNode& source_expression,
	const TypeSpecifierNode& target_type) {
	const CanonicalTypeId source_type_id = inferExpressionType(source_expression);
	if (!source_type_id) {
		return false;
	}
	const CanonicalTypeId target_type_id = canonicalizeType(target_type);
	if (!target_type_id) {
		return false;
	}
	if (type_context_.get(source_type_id).category() != TypeCategory::Struct) {
		return false;
	}
	const TypeSpecifierNode source_type = materializeTypeSpecifier(type_context_.get(source_type_id));
	const auto selected_conversion = selectBestUserDefinedConversion(source_type, target_type, ConversionFunctionContext::Explicit, true,
		inferExpressionValueCategory(source_expression), FunctionTemplateInstantiation::Definition);
	if (!selected_conversion.has_value() || selected_conversion->ambiguous || selected_conversion->function == nullptr) {
		return false;
	}
	if (!annotateSelectedConversionOperator(slot_expression, source_type_id, target_type_id, *selected_conversion, SemanticContextFlags::None)) {
		return false;
	}
	// A cast does not change the operand's own type. Keep the operand's slot type
	// as the source so re-inference (for example the constant evaluator) still
	// sees the class type; codegen reads the recorded cast info, not the slot type.
	SemanticSlot slot = getSlot(slot_expression).value_or(SemanticSlot{});
	slot.type_id = source_type_id;
	setSlot(slot_expression, slot);
	return true;
}

bool SemanticAnalysis::tryAnnotateConversionByTypeId(const ASTNode& expr_node, CanonicalTypeId target_type_id, CanonicalTypeId expr_type_id) {
	return annotateConversionImpl(expr_node, target_type_id, expr_type_id);
}

bool SemanticAnalysis::annotateConversionImpl(const ASTNode& expr_node, CanonicalTypeId target_type_id, CanonicalTypeId expr_type_id) {
	if (!target_type_id)
		return false;
	checkMemberFunctionAddressAccessForTarget(expr_node, target_type_id);
	if (!expr_node.is<ExpressionNode>())
		return false;

	if (!expr_type_id)
		expr_type_id = inferExpressionType(expr_node);
	if (!expr_type_id)
		return false;
	if (expr_type_id == target_type_id)
		return false; // exact match, no cast needed

	const CanonicalTypeDesc& from_desc = type_context_.get(expr_type_id);
	const CanonicalTypeDesc& to_desc = type_context_.get(target_type_id);
	const bool target_is_member_object_pointer = isMemberObjectPointerType(target_type_id);
	const bool target_is_member_function_pointer = isMemberFunctionPointerType(target_type_id);
	if (to_desc.category() == TypeCategory::FunctionPointer) {
		(void)parser().resolveFreeFunctionAddressForTarget(const_cast<ASTNode&>(expr_node), materializeTypeSpecifier(to_desc));
	}
	const ValueCategory source_value_category = inferExpressionValueCategory(expr_node);
	auto select_conversion_operator = [this, source_value_category](CanonicalTypeId source_type_id, const TypeSpecifierNode& target_type)
		-> std::optional<UserDefinedConversionOperatorSelection> {
		const TypeSpecifierNode source_type = materializeTypeSpecifier(type_context_.get(source_type_id));
		return selectBestUserDefinedConversion(source_type, target_type, ConversionFunctionContext::Implicit, false, source_value_category,
			FunctionTemplateInstantiation::Definition);
	};

	// C++20 [conv.ptr]: nullptr_t converts to any object, function, or member
	// pointer type. Lowering selects the target representation of the null value.
	if ((from_desc.category() == TypeCategory::Nullptr ||
		 isIntegerLiteralZeroNullPointerConstant(expr_node)) &&
		(!to_desc.pointer_levels.empty() ||
		 to_desc.category() == TypeCategory::FunctionPointer ||
		 isMemberFunctionPointerType(target_type_id) ||
		 isMemberObjectPointerType(target_type_id))) {
		SemanticSlot slot;
		slot.type_id = target_type_id;
		slot.cast_info_index = allocateNonUserDefinedCastInfo(expr_type_id, target_type_id, StandardConversionKind::PointerConversion);
		slot.value_category = ValueCategory::PRValue;
		setSlot(expr_node, slot);
		stats_.slots_filled++;
		return true;
	}

	// Plan standard conversions from canonical identities for projectable and
	// ordered types alike. A failed structural match still reaches sema's
	// specialized inheritance, reference, and user-defined conversion paths.
	const CanonicalTypeImport from_import = tryImportCanonicalTypeDesc(from_desc);
	const CanonicalTypeImport to_import = tryImportCanonicalTypeDesc(to_desc);
	if (from_import.status == CanonicalTypeImportStatus::Supported && to_import.status == CanonicalTypeImportStatus::Supported) {
		const ConversionPlan canonical_plan = buildCanonicalStructuralConversionPlan(
			requireFrontendContext().canonicalTypes(), from_import.type, to_import.type);
		if (canonical_plan.is_valid) {
			if (canonical_plan.kind == StandardConversionKind::None) {
				return false;
			}
			SemanticSlot canonical_slot;
			canonical_slot.type_id = target_type_id;
			canonical_slot.cast_info_index = allocateNonUserDefinedCastInfo(expr_type_id, target_type_id, canonical_plan.kind);
			canonical_slot.value_category = ValueCategory::PRValue;
			setSlot(expr_node, canonical_slot);
			stats_.slots_filled++;
			return true;
		}
		CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
		const TypeId source_member_pointer = canonical_types.withoutTopLevelQualifiers(from_import.type);
		const TypeId target_member_pointer = canonical_types.withoutTopLevelQualifiers(to_import.type);
		const CanonicalTypeKind source_member_kind = canonical_types.node(source_member_pointer).kind;
		const CanonicalTypeKind target_member_kind = canonical_types.node(target_member_pointer).kind;
		if ((source_member_kind == CanonicalTypeKind::MemberObjectPointer || source_member_kind == CanonicalTypeKind::MemberFunctionPointer) &&
			source_member_kind == target_member_kind) {
			const std::optional<ConversionPlan> member_plan =
				tryBuildCanonicalMemberPointerConversionPlan(canonical_types, from_import.type, to_import.type);
			if (member_plan.has_value()) {
				if (!member_plan->is_valid) {
					if (!canonical_types.hasDependentTypeComponents(from_import.type) &&
						!canonical_types.hasDependentTypeComponents(to_import.type)) {
						const TypeSpecifierNode source_type = materializeTypeSpecifier(from_desc);
						const TypeSpecifierNode target_type = materializeTypeSpecifier(to_desc);
						const Token source_token = FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(expr_node).value_or(Token{});
						throw makeStructuredCompileError(
							context_.diagnostics(),
							DiagnosticId::NoMatchingConversion,
							DiagnosticSeverity::Error,
							SourceLocation::fromToken(source_token),
							"no viable conversion from '" + readableConversionType(source_type, from_desc) + "' to '" +
								readableConversionType(target_type, to_desc) + "'",
							{});
					}
				} else if (member_plan->kind == StandardConversionKind::None) {
					return false;
				} else {
					SemanticSlot member_slot;
					member_slot.type_id = target_type_id;
					member_slot.cast_info_index = allocateNonUserDefinedCastInfo(expr_type_id, target_type_id, member_plan->kind);
					member_slot.value_category = ValueCategory::PRValue;
					setSlot(expr_node, member_slot);
					stats_.slots_filled++;
					return true;
				}
			}
		}
		const TypeId source_function = canonicalFunctionPointerTarget(canonical_types, from_import.type);
		const TypeId target_function = canonicalFunctionPointerTarget(canonical_types, to_import.type);
		if (source_function && target_function &&
			!canonical_types.hasDependentTypeComponents(from_import.type) &&
			!canonical_types.hasDependentTypeComponents(to_import.type)) {
			const CanonicalTypeNode source_node = canonical_types.node(source_function);
			const CanonicalTypeNode target_node = canonical_types.node(target_function);
			if (hasCanonicalTypeNodeFlag(target_node.flags, CanonicalTypeNodeFlags::NoexceptFunction) &&
				!hasCanonicalTypeNodeFlag(source_node.flags, CanonicalTypeNodeFlags::NoexceptFunction)) {
				const Token source_token =
					FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(expr_node).value_or(Token{});
				throw makeStructuredCompileError(
					context_.diagnostics(),
					DiagnosticId::InvalidFunctionPointerNoexceptConversion,
					DiagnosticSeverity::Error,
					SourceLocation::fromToken(source_token),
					"Function pointer conversion cannot add noexcept",
					{});
			}
		}
	}
	// Non-Supported import statuses deliberately reach the compatibility logic
	// below; the standard TypeId planner must not turn an unmigrated type into
	// an apparent conversion failure.

	// C++20 [conv.array] p1: Array-to-pointer decay.
	// An lvalue or rvalue of type "array of N T" or "array of unknown bound of T" can be
	// converted to a prvalue of type "pointer to T".
	//
	// Two source shapes arise from the way sema infers types:
	//
	//   (a) String-literal source: inferExpressionType returns const char[N] directly.
	//       from_desc: pointer_levels=[], array_dimensions=[N], category=Char
	//
//   (b) Identifier-array source: applyDeclarationArrayBoundsToTypeSpec adds
//       array dimensions to the TypeSpecifierNode before canonicalising.
//       from_desc: pointer_levels=[], array_dimensions=[N], category=<elem>

	//
	// In both shapes the target descriptor is a plain pointer: pointer_levels=[1],
	// array_dimensions=[], same element category.
	//
	// Both cases are handled here and annotated with StandardConversionKind::ArrayToPointer
	// so that codegen can emit an AddressOf instruction instead of inspecting the raw
	// DeclarationNode::is_array() flag. For multidimensional arrays, the target retains
	// the inner dimensions (e.g. int[2][3] decays to int (*)[3]).
	const bool remaining_array_dimensions_match =
		!from_desc.array_dimensions.empty() &&
		from_desc.array_dimensions.size() == to_desc.array_dimensions.size() + 1 &&
		std::ranges::equal(
			from_desc.array_dimensions.begin() + 1,
			from_desc.array_dimensions.end(),
			to_desc.array_dimensions.begin(),
			to_desc.array_dimensions.end());
	const bool direct_array_decay =
		to_desc.category() == from_desc.category() &&
		to_desc.pointer_levels.size() == from_desc.pointer_levels.size() + 1 &&
		remaining_array_dimensions_match;
	const bool decay_followed_by_void_pointer_conversion =
		to_desc.category() == TypeCategory::Void &&
		from_desc.pointer_levels.empty() &&
		to_desc.pointer_levels.size() == 1;
	if (!from_desc.array_dimensions.empty() && !to_desc.pointer_levels.empty() && (direct_array_decay || decay_followed_by_void_pointer_conversion)) {
		ImplicitCastInfo cast_info;
		cast_info.source_type_id = expr_type_id;
		cast_info.target_type_id = target_type_id;
		cast_info.cast_kind = StandardConversionKind::ArrayToPointer;
		cast_info.value_category_after = ValueCategory::PRValue;
		const CastInfoIndex idx = allocateCastInfo(cast_info);
		SemanticSlot slot;
		slot.type_id = target_type_id;
		slot.cast_info_index = idx;
		slot.value_category = ValueCategory::PRValue;
		setSlot(expr_node, slot);
		stats_.slots_filled++;
		return true;
	}

	// C++20 [conv.ptr] permits a pointer to a public derived class to convert
	// to a pointer to its base class.  Check this before looking for a
	// user-defined conversion operator: a pointer-to-struct descriptor has the
	// same category shape as an operator returning a struct pointer, but an
	// inheritance conversion is a standard conversion and must win here.
	if (from_desc.category() == TypeCategory::Struct &&
		to_desc.category() == TypeCategory::Struct &&
		!from_desc.pointer_levels.empty() &&
		!to_desc.pointer_levels.empty() &&
		from_desc.array_dimensions.empty() &&
		to_desc.array_dimensions.empty() &&
		from_desc.pointer_levels.size() == 1 &&
		to_desc.pointer_levels.size() == 1 &&
		from_desc.type_index.is_valid() &&
		to_desc.type_index.is_valid() &&
		from_desc.type_index != to_desc.type_index) {
		const DerivedBaseConversionInfo base_conversion = classifyDerivedBaseConversion(from_desc.type_index, to_desc.type_index);
		if (base_conversion.kind == DerivedBaseConversionKind::Ambiguous)
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::AmbiguousDerivedToBasePointerConversion,
				DiagnosticSeverity::Error,
				SourceLocation(),
				"Ambiguous derived-to-base pointer conversion",
				{});
		if (base_conversion.kind == DerivedBaseConversionKind::Inaccessible)
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::InaccessibleDerivedToBasePointerConversion,
				DiagnosticSeverity::Error,
				SourceLocation(),
				"Cannot convert to an inaccessible base class",
				{});
		if (base_conversion.kind == DerivedBaseConversionKind::UniquePublicNonVirtual || base_conversion.kind == DerivedBaseConversionKind::PublicVirtual) {
			ImplicitCastInfo cast_info;
			cast_info.source_type_id = expr_type_id;
			cast_info.target_type_id = target_type_id;
			cast_info.cast_kind = StandardConversionKind::DerivedToBase;
			cast_info.value_category_after = ValueCategory::PRValue;
			const CastInfoIndex idx = allocateCastInfo(cast_info);
			SemanticSlot slot;
			slot.type_id = target_type_id;
			slot.cast_info_index = idx;
			slot.value_category = ValueCategory::PRValue;
			setSlot(expr_node, slot);
			stats_.slots_filled++;
			return true;
		}
	}

	const bool target_is_object_pointer = isStructPointerConversionResult(to_desc);
	const bool target_is_array_reference = to_import.status == CanonicalTypeImportStatus::Supported &&
		to_desc.ref_qualifier != ReferenceQualifier::None &&
		nodeUnderQualifiersAndReferences(requireFrontendContext().canonicalTypes(), to_import.type).kind == CanonicalTypeKind::Array;
	if (from_desc.category() == TypeCategory::Struct && from_desc.pointer_levels.empty() && from_desc.array_dimensions.empty() &&
		!isCanonicalArrayOrPointer(requireFrontendContext().canonicalTypes(), from_desc.structural_type_id) &&
		!target_is_member_object_pointer && (target_is_object_pointer || target_is_array_reference)) {
		const TypeSpecifierNode source_type = materializeTypeSpecifier(from_desc);
		const TypeSpecifierNode target_type = materializeTypeSpecifier(to_desc);
		const auto selected = selectBestUserDefinedConversion(source_type, target_type, ConversionFunctionContext::Implicit, false,
			source_value_category, FunctionTemplateInstantiation::Definition);
		if (selected.has_value()) {
			return !selected->ambiguous && annotateSelectedConversionOperator(expr_node, expr_type_id, target_type_id, *selected, SemanticContextFlags::None);
		}
	}

	if (from_desc.category() == TypeCategory::Struct &&
		!target_is_member_object_pointer &&
		!to_desc.pointer_levels.empty() &&
		to_desc.array_dimensions.empty()) {
		// Run sema-owned conversion-operator selection once and record the
		// chosen function on the cast info. Codegen consumes this selection
		// directly rather than re-running lookup.
		const FunctionDeclarationNode* pointer_conversion = findStructPointerConversionOperator(from_desc, to_desc, *this);
		if (!pointer_conversion) {
			const TypeSpecifierNode pointer_source_type = materializeTypeSpecifier(from_desc);
			const TypeSpecifierNode pointer_target_type = materializeTypeSpecifier(to_desc);
			if (const auto template_selection = trySelectConversionFunctionTemplate(
					pointer_source_type, pointer_target_type, ConversionFunctionContext::Implicit, inferExpressionValueCategory(expr_node),
					FunctionTemplateInstantiation::Definition);
				template_selection.has_value()) {
				return !template_selection->ambiguous &&
					annotateSelectedConversionOperator(expr_node, expr_type_id, target_type_id, *template_selection, SemanticContextFlags::None);
			}
			FLASH_LOG(General, Debug,
					  "SemanticAnalysis: skipping UserDefined pointer annotation — "
					  "selection of struct-to-pointer conversion operator failed");
			return false;
		}

		ImplicitCastInfo cast_info;
		cast_info.source_type_id = expr_type_id;
		cast_info.target_type_id = target_type_id;
		cast_info.cast_kind = StandardConversionKind::UserDefined;
		cast_info.value_category_after = ValueCategory::PRValue;
		cast_info.selected_conversion_function = pointer_conversion;
		const CastInfoIndex idx = allocateCastInfo(cast_info);

		SemanticSlot slot;
		slot.type_id = target_type_id;
		slot.cast_info_index = idx;
		slot.value_category = ValueCategory::PRValue;
		setSlot(expr_node, slot);
		stats_.slots_filled++;
		return true;
	}

	// C++20 [conv] permits a public derived class object to initialize a base
	// class object by value.  This must select and invoke the base copy/move
	// constructor; a raw byte slice would skip user-defined special-member logic.
	if (from_desc.category() == TypeCategory::Struct &&
		to_desc.category() == TypeCategory::Struct &&
		from_desc.pointer_levels.empty() &&
		to_desc.pointer_levels.empty() &&
		from_desc.type_index.is_valid() &&
		to_desc.type_index.is_valid() &&
		from_desc.type_index != to_desc.type_index) {
		const bool has_reference_qualifier = from_desc.ref_qualifier != ReferenceQualifier::None || to_desc.ref_qualifier != ReferenceQualifier::None;
		if (!has_reference_qualifier &&
			tryAnnotateCopyInitConvertingConstructor(expr_node, target_type_id, " in derived-to-base conversion", expr_type_id)) {
			return true;
		}

		const DerivedBaseConversionInfo base_conversion =
			classifyDerivedBaseConversion(
				from_desc.type_index,
				to_desc.type_index,
				getCurrentMemberContext() != nullptr
					? getCurrentMemberContext()->type_index
					: TypeIndex{});
		const Token derived_base_source_token =
			FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(expr_node).value_or(Token{});
		if (base_conversion.kind == DerivedBaseConversionKind::Ambiguous)
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::AmbiguousDerivedToBaseConversion,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(derived_base_source_token),
				"Ambiguous derived-to-base conversion",
				{});
		if (base_conversion.kind == DerivedBaseConversionKind::Inaccessible)
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::InaccessibleDerivedToBaseConversion,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(derived_base_source_token),
				"Cannot convert to an inaccessible base class",
				{});
		if (base_conversion.kind != DerivedBaseConversionKind::UniquePublicNonVirtual && base_conversion.kind != DerivedBaseConversionKind::PublicVirtual) {
			// The source is not a base subobject of the target, but a conversion
			// operator returning the target (or a class derived from it) is still a
			// valid user-defined conversion, possibly with a derived-to-base tail.
			const TypeIndex source_type_index = from_desc.type_index;
			const CVQualifier source_cv = from_desc.base_cv;
			const TypeIndex target_type_index = to_desc.type_index;
			const TypeCategory target_category = target_is_member_function_pointer ? TypeCategory::MemberFunctionPointer : to_desc.category();
			const bool target_has_indirection = !to_desc.pointer_levels.empty() || !to_desc.array_dimensions.empty();
			materializeExactTargetLazyConversionOperators(source_type_index, source_cv, target_type_index, target_category, target_has_indirection, *this);
			const TypeSpecifierNode nominal_target = materializeTypeSpecifier(type_context_.get(target_type_id));
			const auto selected_conversion = select_conversion_operator(expr_type_id, nominal_target);
			if (selected_conversion.has_value() && !selected_conversion->ambiguous) {
				return annotateSelectedConversionOperator(expr_node, expr_type_id, target_type_id, *selected_conversion, SemanticContextFlags::None);
			}
			return false;
		}

		// Reference conversions do not construct a new Base object, so the
		// selected offset is consumed by reference binding in codegen.
		if (!has_reference_qualifier)
			return false;
		ImplicitCastInfo cast_info;
		cast_info.source_type_id = expr_type_id;
		cast_info.target_type_id = target_type_id;
		cast_info.cast_kind = StandardConversionKind::DerivedToBase;
		cast_info.value_category_after = ValueCategory::PRValue;
		const CastInfoIndex idx = allocateCastInfo(cast_info);
		SemanticSlot slot;
		slot.type_id = target_type_id;
		slot.cast_info_index = idx;
		slot.value_category = ValueCategory::PRValue;
		setSlot(expr_node, slot);
		stats_.slots_filled++;
		return true;
	}

	if (from_desc.category() == TypeCategory::Struct &&
		(is_builtin_type(to_desc.category()) ||
			to_desc.category() == TypeCategory::Enum ||
			target_is_member_object_pointer ||
			target_is_member_function_pointer) &&
		from_desc.pointer_levels.empty() &&
		from_desc.array_dimensions.empty() &&
		(target_is_member_object_pointer || target_is_member_function_pointer ||
		 to_desc.pointer_levels.empty()) &&
		to_desc.array_dimensions.empty() &&
		from_desc.ref_qualifier == ReferenceQualifier::None &&
		to_desc.ref_qualifier == ReferenceQualifier::None) {
		const TypeIndex source_type_index = from_desc.type_index;
		const CVQualifier source_cv = from_desc.base_cv;
		const TypeIndex target_type_index = to_desc.type_index;
		const TypeCategory target_category = target_is_member_function_pointer ? TypeCategory::MemberFunctionPointer : to_desc.category();
		const bool target_has_indirection = !to_desc.pointer_levels.empty() || !to_desc.array_dimensions.empty();
		materializeExactTargetLazyConversionOperators(source_type_index, source_cv, target_type_index, target_category, target_has_indirection, *this);
		const TypeSpecifierNode target_type = materializeTypeSpecifier(type_context_.get(target_type_id));
		const auto selected_conversion = select_conversion_operator(expr_type_id, target_type);
		if (selected_conversion.has_value() && !selected_conversion->ambiguous) {
			return annotateSelectedConversionOperator(expr_node, expr_type_id, target_type_id, *selected_conversion, SemanticContextFlags::None);
		}
		if (selected_conversion.has_value() && selected_conversion->ambiguous) {
			const Token source_token = FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(expr_node).value_or(Token{});
			const TypeSpecifierNode source_type = materializeTypeSpecifier(from_desc);
			throwAmbiguousConversionDiagnostic(context_.diagnostics(), source_token, source_type, from_desc, target_type, to_desc, false);
		}
		if ((target_is_member_object_pointer || target_is_member_function_pointer) && !selected_conversion.has_value()) {
			if (from_import.status != CanonicalTypeImportStatus::Supported || to_import.status != CanonicalTypeImportStatus::Supported) {
				return false;
			}
			CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
			if (canonical_types.hasDependentTypeComponents(from_import.type) || canonical_types.hasDependentTypeComponents(to_import.type)) {
				return false;
			}
			const TypeSpecifierNode source_type = materializeTypeSpecifier(type_context_.get(expr_type_id));
			const auto explicit_conversion = selectBestUserDefinedConversion(
				source_type, target_type, ConversionFunctionContext::Explicit, true, source_value_category,
				FunctionTemplateInstantiation::Definition);
			if (explicit_conversion.has_value() && !explicit_conversion->ambiguous && explicit_conversion->function != nullptr &&
				explicit_conversion->function->is_explicit()) {
				const StringHandle conversion_name = explicit_conversion->function->decl_node().identifier_token().handle();
				throw makeStructuredCompileError(
					context_.diagnostics(),
					DiagnosticId::ExplicitConversionFunctionCopyInitialization,
					DiagnosticSeverity::Error,
					SourceLocation::fromToken(FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(expr_node).value_or(Token{})),
					"conversion function '" + std::string(StringTable::getStringView(conversion_name)) +
						"' is explicit and cannot be used for copy-initialization",
					{});
			}
			const Token source_token = FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(expr_node).value_or(Token{});
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::NoMatchingConversion,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(source_token),
				"no viable conversion from '" + readableConversionType(source_type, from_desc) + "' to '" +
					readableConversionType(target_type, to_desc) + "'",
				{});
		}
		return false;
	}

	// Same base type but different canonical IDs (differ only in qualifiers or type_index,
	// e.g. two UserDefined aliases, const vs non-const, etc.): no primitive conversion needed.
	if (from_desc.category() == to_desc.category())
		return false;

	// C++20 [conv.bool]: an object pointer or function pointer prvalue converts
	// to bool, and an array lvalue reaches bool through [conv.array] decay
	// first. The target representation determines the null comparison. nullptr_t
	// itself is not a [conv.bool] source.
	const bool boolean_target = to_desc.category() == TypeCategory::Bool && to_desc.pointer_levels.empty() && to_desc.array_dimensions.empty();
	const bool boolean_convertible_source =
		!from_desc.pointer_levels.empty() ||
		!from_desc.array_dimensions.empty() ||
		from_desc.category() == TypeCategory::FunctionPointer ||
		isMemberObjectPointerType(expr_type_id) ||
		isMemberFunctionPointerType(expr_type_id);
	if (boolean_target && boolean_convertible_source) {
		ImplicitCastInfo cast_info;
		cast_info.source_type_id = expr_type_id;
		cast_info.target_type_id = target_type_id;
		cast_info.cast_kind = StandardConversionKind::BooleanConversion;
		cast_info.value_category_after = ValueCategory::PRValue;
		const CastInfoIndex idx = allocateCastInfo(cast_info);
		SemanticSlot slot;
		slot.type_id = target_type_id;
		slot.cast_info_index = idx;
		slot.value_category = ValueCategory::PRValue;
		setSlot(expr_node, slot);
		stats_.slots_filled++;
		return true;
	}

	// Bail out if either side is not a plain primitive scalar (or enum/struct source).
	// Enum source types are allowed: C++20 permits implicit enum->primitive conversions
	// (integral promotion, integral/floating conversion, boolean conversion).
	// Enum as *target* is rejected: C++11+ forbids implicit conversion TO enum.
	// Struct source is allowed when target is primitive: user-defined conversion operator.
	// is_unresolved_type: sources where sema cannot determine a concrete scalar conversion.
	auto is_unresolved_type = [](TypeCategory t) {
		return t == TypeCategory::UserDefined || t == TypeCategory::Invalid || isPlaceholderAutoType(t);
	};
	auto is_non_primitive_target = [](TypeCategory t) { return is_struct_type(t) || t == TypeCategory::Invalid || isPlaceholderAutoType(t); };
	if (!from_desc.pointer_levels.empty() || !to_desc.pointer_levels.empty())
		return false;
	// Array source → incompatible scalar target: this is always ill-formed.
	// E.g. `int c = "test"` (const char[5] → int) or `int x = arr` (int[3] → int).
	// Array source → pointer target: valid array-to-pointer decay; this path is now
	// guarded by the ArrayToPointer block above, so reaching here with array_dimensions
	// means the target is incompatible (non-pointer).
	if (!from_desc.array_dimensions.empty()) {
		if (to_desc.array_dimensions.empty()) {
			// Diagnose the ill-formed conversion with a clang-compatible message.
			const TypeSpecifierNode from_ts = materializeTypeSpecifier(from_desc);
			const TypeSpecifierNode to_ts = materializeTypeSpecifier(to_desc);
			const std::string message = std::string("cannot initialize a variable of type '") +
				to_ts.getReadableString() +
				"' with an lvalue of type '" +
				from_ts.getReadableString() + "'";
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::InvalidArrayToScalarInitialization,
				DiagnosticSeverity::Error,
				SourceLocation(),
				message,
				{});
		}
		return false; // array → array: handled elsewhere
	}
	if (!to_desc.array_dimensions.empty())
		return false;
	// Allow Struct source for user-defined conversion operators (Struct->primitive).
	// Reject Struct->Struct (handled elsewhere) and primitive->Struct (converting constructors).
	if (from_desc.category() == TypeCategory::Struct && to_desc.category() == TypeCategory::Struct)
		return false;
	// UserDefined/TypeAlias → non-struct primitive: attempt alias-chain resolution.
	// Handles patterns like `__underlying_type(Enum) → int`, `typedef int` aliases,
	// and member-type aliases (e.g. `conditional_t<...>::type`) that codegen sees as
	// UserDefined but that sema can bottom out to a concrete primitive via
	// canonicalize_type_alias.  We annotate with the RESOLVED primitive source_type_id
	// so codegen's return/arg/init handlers enter the !is_struct_type branch and call
	// generateTypeConversion(primitive, target), setting sema_applied_conversion=true
	// and eliminating the codegen-side type-alias return fallback.
	if ((from_desc.category() == TypeCategory::UserDefined ||
		 from_desc.category() == TypeCategory::TypeAlias) &&
		from_desc.pointer_levels.empty() && from_desc.array_dimensions.empty() &&
		from_desc.ref_qualifier == ReferenceQualifier::None &&
		to_desc.pointer_levels.empty() && to_desc.array_dimensions.empty() &&
		!is_struct_type(to_desc.category()) && !is_non_primitive_target(to_desc.category()) &&
		from_desc.type_index.is_valid() && tryGetTypeInfo(from_desc.type_index) != nullptr) {
		const CanonicalTypeAlias resolved = canonicalize_type_alias(from_desc.type_index);
		const TypeCategory resolved_cat = resolved.typeEnum();
		if (!is_unresolved_type(resolved_cat) && !is_struct_type(resolved_cat) && resolved_cat != TypeCategory::Invalid) {
			const CanonicalTypeAlias to_canonical = canonicalize_type_alias(to_desc.type_index);
			const ConversionPlan alias_plan = buildConversionPlan(resolved_cat, to_canonical.typeEnum());
			if (alias_plan.is_valid && alias_plan.rank != ConversionRank::UserDefined) {
				TypeIndex resolved_tidx = resolved.resolvedTypeIndex();
				if (!resolved_tidx.is_valid())
					resolved_tidx = nativeTypeIndex(resolved_cat);
				CanonicalTypeDesc prim_desc;
				prim_desc.type_index = resolved_tidx;
				const CanonicalTypeId resolved_from_id = type_context_.intern(prim_desc);
				if (resolved_from_id) {
					ImplicitCastInfo cast_info;
					cast_info.source_type_id = resolved_from_id;
					cast_info.target_type_id = target_type_id;
					cast_info.cast_kind = alias_plan.kind;
					cast_info.value_category_after = ValueCategory::PRValue;
					const CastInfoIndex idx = allocateCastInfo(cast_info);
					SemanticSlot slot;
					slot.type_id = target_type_id;
					slot.cast_info_index = idx;
					slot.value_category = ValueCategory::PRValue;
					setSlot(expr_node, slot);
					stats_.slots_filled++;
					FLASH_LOG(General, Debug,
							  "SemanticAnalysis: annotated UserDefined alias conversion (",
							  static_cast<int>(from_desc.category()), " resolved to ",
							  static_cast<int>(resolved_cat), " -> ",
							  static_cast<int>(to_desc.category()), ")");
					return true;
				}
			}
		}
	}
	if (from_desc.category() != TypeCategory::Struct && is_unresolved_type(from_desc.category()))
		return false;
	if (is_non_primitive_target(to_desc.category()))
		return false;
	// Primitive->enum is forbidden (C++11+), but struct->enum IS allowed
	// via a user-defined conversion operator (e.g. `operator Color() const`).
	// Fall through to the UserDefined rank check below in that case.
	if (to_desc.category() == TypeCategory::Enum && from_desc.category() != TypeCategory::Struct)
		return false; // no implicit conversion TO enum from non-struct
	// C++11+: scoped enums (enum class) do not allow implicit conversion to other types.
	// Silently reject here; callers that need a diagnostic (variable init, return, assignment)
	// check isScopedEnum() and throw CompileError themselves.
	if (from_desc.category() == TypeCategory::Enum) {
		if (const TypeInfo* from_type_info = tryGetTypeInfo(from_desc.type_index)) {
			if (const EnumTypeInfo* ei = from_type_info->getEnumInfo()) {
				if (ei->is_scoped)
					return false;
			}
		}
	}
	// A reference to a struct type still participates in user-defined conversion
	// operator selection (e.g. `int x = const_cast<const T&>(obj)` or
	// `int x = static_cast<T&&>(obj)` where T has `operator int()`).
	// For references to primitive types (e.g. `int x = const_cast<char&>(expr)`),
	// strip the reference qualifier: lvalue-to-rvalue loading is implicit, and
	// there may still be a further primitive-to-primitive conversion needed
	// (e.g. char& → char, then char → int). We annotate the remaining conversion
	// by treating the source as its underlying non-reference primitive type.
	if (from_desc.ref_qualifier != ReferenceQualifier::None && from_desc.category() != TypeCategory::Struct) {
		// Re-derive the from type without the reference qualifier so we can
		// check whether a primitive->primitive conversion annotation is needed.
		CanonicalTypeDesc from_stripped = from_desc;
		from_stripped.ref_qualifier = ReferenceQualifier::None;
		const CanonicalTypeId stripped_from_id = type_context_.intern(from_stripped);
		if (!stripped_from_id || stripped_from_id == target_type_id)
			return false; // No conversion needed after stripping reference.
		// Recurse with the non-reference source type. Use the same key (the
		// outer ExpressionNode) so codegen finds the slot under the cast node.
		const CanonicalTypeDesc& stripped_desc = type_context_.get(stripped_from_id);
		if (stripped_desc.category() == to_desc.category())
			return false; // Same category after stripping — no cast needed.
		const CanonicalTypeAlias from_canonical2 = canonicalize_type_alias(stripped_desc.type_index);
		const TypeCategory stripped_resolved_category = from_canonical2.typeEnum();
		const CanonicalTypeAlias to_canonical2 = canonicalize_type_alias(to_desc.type_index);
		const ConversionPlan plan2 = buildConversionPlan(stripped_resolved_category, to_canonical2.typeEnum());
		if (!plan2.is_valid)
			return false;
		TypeIndex stripped_resolved_tidx = from_canonical2.resolvedTypeIndex();
		if (!stripped_resolved_tidx.is_valid())
			stripped_resolved_tidx = nativeTypeIndex(stripped_resolved_category);
		if (plan2.rank == ConversionRank::UserDefined) {
			if (stripped_resolved_category != TypeCategory::Struct || !stripped_resolved_tidx.is_valid()) return false;
			const TypeCategory target_category = target_is_member_function_pointer ? TypeCategory::MemberFunctionPointer : to_desc.category();
			const bool target_has_indirection = !to_desc.pointer_levels.empty() || !to_desc.array_dimensions.empty();
			materializeExactTargetLazyConversionOperators(stripped_resolved_tidx, stripped_desc.base_cv, to_desc.type_index, target_category,
				target_has_indirection, *this);
			const TypeSpecifierNode target_type = materializeTypeSpecifier(type_context_.get(target_type_id));
			const auto selected_conversion = select_conversion_operator(stripped_from_id, target_type);
			if (!selected_conversion.has_value() || selected_conversion->ambiguous || selected_conversion->function == nullptr) return false;
			return annotateSelectedConversionOperator(expr_node, expr_type_id, target_type_id, *selected_conversion, SemanticContextFlags::None);
		}
		CanonicalTypeDesc stripped_resolved_desc;
		stripped_resolved_desc.type_index = stripped_resolved_tidx;
		const CanonicalTypeId stripped_resolved_from_id = type_context_.intern(stripped_resolved_desc);
		if (!stripped_resolved_from_id)
			return false;
		ImplicitCastInfo cast_info2;
		cast_info2.source_type_id = stripped_resolved_from_id;
		cast_info2.target_type_id = target_type_id;
		cast_info2.cast_kind = plan2.kind;
		cast_info2.value_category_after = ValueCategory::PRValue;
		const CastInfoIndex idx2 = allocateCastInfo(cast_info2);
		SemanticSlot slot2;
		slot2.type_id = target_type_id;
		slot2.cast_info_index = idx2;
		slot2.value_category = ValueCategory::PRValue;
		setSlot(expr_node, slot2);
		stats_.slots_filled++;
		FLASH_LOG(General, Debug, "SemanticAnalysis: annotated ref-stripped conversion ",
				  static_cast<int>(stripped_desc.category()), " -> ",
				  static_cast<int>(to_desc.category()), " (kind=", static_cast<int>(plan2.kind), ")");
		return true;
	}

	const CanonicalTypeAlias from_canonical = canonicalize_type_alias(from_desc.type_index);
	const CanonicalTypeAlias to_canonical = canonicalize_type_alias(to_desc.type_index);
	const ConversionPlan plan = buildConversionPlan(from_canonical.typeEnum(), to_canonical.typeEnum());
	if (!plan.is_valid)
		return false;
	// Allow UserDefined rank only when the resolved source is Struct (conversion operator case).
	// Reject UserDefined for non-struct sources (converting constructors are separate).
	if (plan.rank == ConversionRank::UserDefined && from_canonical.typeEnum() != TypeCategory::Struct)
		return false;

	// A residual conversion from a resolved struct source still uses the same canonical
	// operator selection as the specialized class, scalar, and pointer paths.
	// Do not record an existential UserDefined rank: codegen must consume the selected
	// declaration, including cv ranking and any standard conversion tail.
	if (plan.rank == ConversionRank::UserDefined) {
		const TypeIndex source_type_index = from_desc.category() == TypeCategory::Struct ? from_desc.type_index : from_canonical.resolvedTypeIndex();
		if (!source_type_index.is_valid()) return false;
		const CVQualifier source_cv = from_desc.base_cv;
		const TypeIndex target_type_index = to_desc.type_index;
		const TypeCategory target_category = target_is_member_function_pointer ? TypeCategory::MemberFunctionPointer : to_desc.category();
		const bool target_has_indirection = !to_desc.pointer_levels.empty() || !to_desc.array_dimensions.empty();
		materializeExactTargetLazyConversionOperators(source_type_index, source_cv, target_type_index, target_category, target_has_indirection, *this);
		const TypeSpecifierNode target_type = materializeTypeSpecifier(type_context_.get(target_type_id));
		const auto selected_conversion = select_conversion_operator(expr_type_id, target_type);
		if (!selected_conversion.has_value() || selected_conversion->ambiguous) {
			if (selected_conversion.has_value() && selected_conversion->ambiguous) {
				const Token source_token = FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(expr_node).value_or(Token{});
				const TypeSpecifierNode source_type = materializeTypeSpecifier(from_desc);
				throwAmbiguousConversionDiagnostic(context_.diagnostics(), source_token, source_type, from_desc,
					target_type, to_desc, to_desc.ref_qualifier != ReferenceQualifier::None);
			}
			FLASH_LOG(General, Debug, "SemanticAnalysis: skipping UserDefined annotation — " "conversion operator selection failed or was ambiguous");
			return false;
		}
		return annotateSelectedConversionOperator(expr_node, expr_type_id, target_type_id, *selected_conversion, SemanticContextFlags::None);
	}

	ImplicitCastInfo cast_info;
	cast_info.source_type_id = expr_type_id;
	cast_info.target_type_id = target_type_id;
	cast_info.cast_kind = plan.kind;
	cast_info.value_category_after = ValueCategory::PRValue;

	const CastInfoIndex idx = allocateCastInfo(cast_info);

	SemanticSlot slot;
	slot.type_id = target_type_id;
	slot.cast_info_index = idx;
	slot.value_category = ValueCategory::PRValue;

	setSlot(expr_node, slot);
	stats_.slots_filled++;

	FLASH_LOG(General, Debug, "SemanticAnalysis: annotated conversion ",
			  static_cast<int>(from_desc.category()), " -> ",
			  static_cast<int>(to_desc.category()),
			  " (kind=", static_cast<int>(plan.kind), ")");
	return true;
}

TypeId SemanticAnalysis::structuralTypeIdForStruct(const StructTypeInfo& struct_info) const {
	if (!struct_info.own_type_index_.has_value()) {
		return TypeId{};
	}
	const TypeInfo* type_info = tryGetTypeInfo(*struct_info.own_type_index_);
	if (type_info == nullptr) {
		return TypeId{};
	}
	const CanonicalTypeImport imported = importCanonicalClassTypeInfo(requireFrontendContext().canonicalTypes(), *type_info);
	return imported.status == CanonicalTypeImportStatus::Supported ? imported.type : TypeId{};
}

TypeId SemanticAnalysis::canonicalOwnerTypeIdForDeclaration(const FunctionDeclarationNode& function) {
	const TypeIndex owner_index = function.access_owner_type_index();
	if (!owner_index.is_valid()) {
		return TypeId{};
	}
	const TypeInfo* owner_info = tryGetTypeInfo(owner_index);
	if (owner_info == nullptr) {
		return TypeId{};
	}
	const CanonicalTypeImport imported = importCanonicalClassTypeInfo(requireFrontendContext().canonicalTypes(), *owner_info);
	return imported.status == CanonicalTypeImportStatus::Supported ? imported.type : TypeId{};
}

void SemanticAnalysis::recordOdrUsedSpecialMember(TypeId owner_type_id, const StructTypeInfo& struct_info,
	SpecialMemberKind kind, ASTNode declaration) {
	if (!owner_type_id) {
		return;
	}
	// Reserve enough low bits for every special-member kind so extending the
	// enumeration cannot silently alias another kind's key.
	static_assert(static_cast<uint8_t>(SpecialMemberKind::MoveAssignment) < (1u << 4));
	const uint64_t key = odrUsedSpecialMemberKey(owner_type_id, kind);
	if (!odr_used_special_member_keys_.insert(key).second) {
		return;
	}
	OdrUsedSpecialMember entry;
	entry.owner_type_id = owner_type_id;
	entry.kind = kind;
	entry.owner_name = struct_info.name;
	entry.namespace_handle = struct_info.namespace_handle;
	entry.declaration = std::move(declaration);
	odr_used_special_members_.push_back(std::move(entry));
}

void SemanticAnalysis::markOdrUsedObjectDestructor(const TypeSpecifierNode& type) {
	if ((type.category() == TypeCategory::Struct || type.category() == TypeCategory::UserDefined) &&
		type.runtime_pointer_depth() == 0 && type.reference_qualifier() == ReferenceQualifier::None) {
		markOdrUsedClassDestructor(tryGetTypeInfo(type.type_index()));
	}
}

void SemanticAnalysis::markOdrUsedClassDestructor(const TypeInfo* info) {
	const auto* owner = tryResolveStructOwnerTypeInfo(info);
	if (owner == nullptr) {
		return;
	}
	const StructWalkOptions options{StructWalkFlags::ManualChildEdges | StructWalkFlags::SkipInvalidChildren, StructWalkOrder::MembersFirst};
	auto& registry = LazyMemberInstantiationRegistry::getInstance();
	walkStructSubobjects(owner->getStructInfo(), options, [&](const StructTypeInfo& current, StructWalkQueue& queue) {
		if (current.isDestructorDeleted()) {
			return StructWalkAction::SkipSubtree;
		}
		if (const auto* member = current.findDestructor()) {
			const auto& destructor = member->function_decl.as<DestructorDeclarationNode>();
			if (destructor.has_lazy_member_registry_key() && !destructor.is_materialized()) {
				registry.markOdrUsed(LazyMemberKey::exact(current.name, destructor));
			}
		}
		for (const auto& base : current.base_classes) {
			if (base.is_deferred && !base.type_index.is_valid()) {
				continue;
			}
			const auto* base_info = tryGetStructTypeInfo(base.type_index);
			if (base_info == nullptr && tryGetTypeInfo(base.type_index) == nullptr) {
				throw InternalError("Destructor base lookup is missing type metadata");
			}
			// A registered base type can still be waiting for its layout during normalization.
			queue.enqueue(base_info, StructWalkEdge::Base);
		}
		if (!current.is_union) {
			for (const auto& member : current.members) {
				if (member.pointer_depth != 0 || member.is_reference() || member.anonymous_union_group_index.has_value()) {
					continue;
				}
				queue.enqueue(tryGetStructTypeInfo(member.type_index), StructWalkEdge::Member);
			}
		}
		return StructWalkAction::Continue;
	});
}

void SemanticAnalysis::markOdrUsedImplicitSpecialMember(const StructTypeInfo& struct_info, const ConstructorDeclarationNode& ctor) {
	if (!ctor.is_implicit() || ctor.parameter_nodes().empty()) {
		return;
	}
	const ASTNode& first_parameter = ctor.parameter_nodes().front();
	if (!first_parameter.is<DeclarationNode>()) {
		return;
	}
	const TypeSpecifierNode& parameter_type = first_parameter.as<DeclarationNode>().type_specifier_node();
	const SpecialMemberKind kind = parameter_type.is_rvalue_reference() ? SpecialMemberKind::MoveConstructor : SpecialMemberKind::CopyConstructor;
	recordOdrUsedSpecialMember(structuralTypeIdForStruct(struct_info), struct_info, kind, ASTNode(&ctor));
}

void SemanticAnalysis::markOdrUsedImplicitAssignment(TypeId owner_type_id, const StructMemberFunction& assignment) {
	if (!owner_type_id || !assignment.function_decl.is<FunctionDeclarationNode>()) {
		return;
	}
	const FunctionDeclarationNode& function = assignment.function_decl.as<FunctionDeclarationNode>();
	if (!function.is_implicit()) {
		return;
	}
	SpecialMemberKind kind;
	switch (assignment.operator_kind) {
	case OverloadableOperator::CopyAssign:
		kind = SpecialMemberKind::CopyAssignment;
		break;
	case OverloadableOperator::MoveAssign:
		kind = SpecialMemberKind::MoveAssignment;
		break;
	default:
		return;
	}
	const TypeInfo* owner_info = tryFindCanonicalOverloadClassTypeInfo(requireFrontendContext().canonicalTypes(), owner_type_id);
	if (owner_info == nullptr || owner_info->getStructInfo() == nullptr) {
		return;
	}
	recordOdrUsedSpecialMember(owner_type_id, *owner_info->getStructInfo(), kind, ASTNode(&function));
}

void SemanticAnalysis::markOdrUsedSameTypeConstructor(const StructTypeInfo& struct_info, bool prefer_move, CVQualifier source_cv) {
	SemanticConstructorSelectionDetails selection_details;
	const ConstructorDeclarationNode* selected = selectSameTypeConstructorForClass(struct_info,
		prefer_move ? ValueCategory::XValue : ValueCategory::LValue,
		source_cv, Token{}, selection_details);
	if (selected == nullptr) {
		return;
	}
	markOdrUsedImplicitSpecialMember(struct_info, *selected);
}

// [over.match.ctor]/[over.ics.ref]: select the constructor a same-class glvalue
// initializer binds to for the published-initializer path. The argument keeps
// its expression value category, so a const lvalue cannot bind to `T&` and an
// xvalue prefers `T&&`. Inherited/base constructors are not in this candidate
// set; copy/move constructors are not inherited ([class.inhctor]/1).
const ConstructorDeclarationNode* SemanticAnalysis::selectSameTypeInitializationConstructor(
	const StructTypeInfo& struct_info, const TypeSpecifierNode& source_type, ValueCategory source_category, bool include_implicit,
	const Token& source_token, SemanticConstructorSelectionDetails& selection_details) {
	return rankSameTypeConstructorCandidates(struct_info, source_type, source_category, include_implicit, source_token, selection_details);
}

const ConstructorDeclarationNode* SemanticAnalysis::rankSameTypeConstructorCandidates(
	const StructTypeInfo& struct_info, TypeSpecifierNode argument_type, ValueCategory source_category, bool include_implicit,
	const Token& source_token, SemanticConstructorSelectionDetails& selection_details) {
	switch (source_category) {
		case ValueCategory::LValue:
			argument_type.set_reference_qualifier(ReferenceQualifier::LValueReference);
			break;
		case ValueCategory::XValue:
			argument_type.set_reference_qualifier(ReferenceQualifier::RValueReference);
			break;
		case ValueCategory::PRValue:
			argument_type.set_reference_qualifier(ReferenceQualifier::None);
			break;
		default:
			throw InternalError("Unexpected value category for same-type initialization");
	}
	auto cvBitCount = [](const TypeSpecifierNode& type) {
		uint8_t cv = static_cast<uint8_t>(type.cv_qualifier());
		uint8_t count = 0;
		while (cv != 0) {
			count += (cv & 1u);
			cv >>= 1;
		}
		return count;
	};
	struct SameTypeCandidate {
		const ConstructorDeclarationNode* declaration = nullptr;
		const TypeSpecifierNode* parameter = nullptr;
		AccessSpecifier access = AccessSpecifier::Public;
		ConversionRank rank = ConversionRank::NoMatch;
		uint8_t cv_bits = 0;
		bool rvalue_ref = false;
		bool is_template = false;
		bool is_deleted = false;
	};
	SameTypeCandidate best;
	bool have_best = false;
	bool ambiguous = false;
	auto consider = [&](const SameTypeCandidate& candidate) {
		if (candidate.declaration == nullptr || candidate.rank == ConversionRank::NoMatch) {
			return;
		}
		if (!have_best) {
			best = candidate;
			have_best = true;
			ambiguous = false;
			return;
		}
		if (candidate.rank != best.rank) {
			if (candidate.rank < best.rank) {
				best = candidate;
				ambiguous = false;
			}
			return;
		}
		bool candidate_wins = false;
		bool best_wins = false;
		// [over.ics.rank]/3.2.3: an rvalue binding to an rvalue reference beats
		// an lvalue reference; then the less cv-qualified referent wins. A
		// non-template wins over a template specialization on equal conversion.
		if (source_category != ValueCategory::LValue && candidate.rvalue_ref != best.rvalue_ref) {
			candidate_wins = candidate.rvalue_ref;
			best_wins = best.rvalue_ref;
		} else if (candidate.cv_bits != best.cv_bits) {
			candidate_wins = candidate.cv_bits < best.cv_bits;
			best_wins = best.cv_bits < candidate.cv_bits;
		} else if (candidate.is_template != best.is_template) {
			candidate_wins = !candidate.is_template;
			best_wins = !best.is_template;
		}
		if (candidate_wins) {
			best = candidate;
			ambiguous = false;
		} else if (!best_wins) {
			ambiguous = true;
		}
	};
	auto addCandidate = [&](const ConstructorDeclarationNode& ctor, AccessSpecifier access, bool is_deleted) {
		const auto& parameters = ctor.parameter_nodes();
		if (parameters.empty() || !parameters[0].is<DeclarationNode>() || countMinRequiredArgs(ctor) > 1) {
			return;
		}
		const TypeSpecifierNode& parameter = parameters[0].as<DeclarationNode>().type_specifier_node();
		if ((!parameter.is_reference() && !parameter.is_rvalue_reference()) || parameter.runtime_pointer_depth() != 0 ||
			parameter.is_array() || !struct_info.isOwnTypeIndex(parameter.type_index())) {
			return;
		}
		// Only a deleted copy/move special member suppresses its compiler-generated
		// twin. A deleted `S(S*&)`, `S(S (&)[2])` or `S(S&, int)` is an ordinary
		// constructor: it stays in the overload set but must not hide a viable
		// defaulted copy. The classifier's `kind` is a spelling summary that an
		// alias can leave unset, so match the declaration's actual special-member
		// shape here: one required argument, no pack, no pointer or array, and a
		// reference to the class itself with the same cv and reference kind. The
		// implicit candidate's own deleted state comes from subobjects; it must
		// not disable suppression of the twin of a user-declared deleted copy.
		if (ctor.is_implicit()) {
			for (const StructTypeInfo::DeletedConstructor& deleted : struct_info.deleted_constructors) {
				if (deleted.declaration == nullptr || deleted.declaration->parameter_nodes().empty() ||
					deleted.declaration->is_variadic() || countMinRequiredArgs(*deleted.declaration) != 1) {
					continue;
				}
				const ASTNode& first_param = deleted.declaration->parameter_nodes()[0];
				if (!first_param.is<DeclarationNode>()) {
					continue;
				}
				const TypeSpecifierNode& deleted_param = first_param.as<DeclarationNode>().type_specifier_node();
				if (deleted_param.runtime_pointer_depth() != 0 || deleted_param.is_array() ||
					deleted_param.is_rvalue_reference() != parameter.is_rvalue_reference() ||
					deleted_param.cv_qualifier() != parameter.cv_qualifier() ||
					!struct_info.isOwnTypeIndex(deleted_param.type_index())) {
					continue;
				}
				return;
			}
		}
		const TypeConversionResult conversion = can_convert_type(argument_type, parameter);
		if (!conversion.is_valid) {
			return;
		}
		SameTypeCandidate candidate;
		candidate.declaration = &ctor;
		candidate.parameter = &parameter;
		candidate.access = access;
		candidate.rank = conversion.rank;
		candidate.cv_bits = cvBitCount(parameter);
		candidate.rvalue_ref = parameter.is_rvalue_reference();
		candidate.is_template = ctor.has_template_parameters() || ctor.template_specialization_source() != nullptr;
		candidate.is_deleted = is_deleted;
		consider(candidate);
	};
	const size_t member_count_before_templates = struct_info.member_functions.size();
	bool has_constructor_template = false;
	for (const StructMemberFunction& member : struct_info.member_functions) {
		if (!member.is_constructor || !member.function_decl.is<ConstructorDeclarationNode>()) {
			continue;
		}
		const ConstructorDeclarationNode& ctor = member.function_decl.as<ConstructorDeclarationNode>();
		if (ctor.has_template_parameters()) {
			has_constructor_template = true;
			continue;
		}
		if (!include_implicit && (ctor.is_implicit() || ctor.is_explicitly_defaulted())) {
			continue;
		}
		// Copy-initialization never considers explicit constructors ([over.match.ctor]).
		if (ctor.is_explicit()) {
			continue;
		}
		addCandidate(ctor, member.access, ctor.is_deleted());
	}
	// Deleted copy/move declarations are not in member_functions; they still
	// participate in overload resolution and win like any other candidate.
	for (const StructTypeInfo::DeletedConstructor& deleted : struct_info.deleted_constructors) {
		if (deleted.declaration == nullptr || deleted.declaration->is_explicit()) {
			continue;
		}
		addCandidate(*deleted.declaration, deleted.access, true);
	}
	if (has_constructor_template) {
		bool template_ambiguous = false;
		const ConstructorDeclarationNode* materialized = parser().templateEngine().materializeMatchingConstructorTemplate(
			struct_info.getName(), struct_info, std::span<const TypeSpecifierNode>(&argument_type, 1), nullptr, template_ambiguous,
			TemplateEngine::ConstructorArgumentValidation::AlreadyRanked);
		if (template_ambiguous) {
			throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::AmbiguousConstructorCall, DiagnosticSeverity::Error,
				SourceLocation::fromToken(source_token), "Ambiguous same-type constructor selection", {});
		}
		if (materialized != nullptr) {
			bool already_considered = false;
			size_t member_index = 0;
			for (const StructMemberFunction& member : struct_info.member_functions) {
				if (member_index++ >= member_count_before_templates) {
					break;
				}
				if (member.function_decl.raw_pointer() == static_cast<const void*>(materialized)) {
					already_considered = true;
					break;
				}
			}
			if (!already_considered) {
				AccessSpecifier template_access = AccessSpecifier::Public;
				for (const StructMemberFunction& member : struct_info.member_functions) {
					if (member.function_decl.raw_pointer() == static_cast<const void*>(materialized->template_specialization_source())) {
						template_access = member.access;
						break;
					}
				}
				addCandidate(*materialized, template_access, false);
			}
		}
	}
	if (ambiguous) {
		throw makeStructuredCompileError(
			context_.diagnostics(), DiagnosticId::AmbiguousConstructorCall, DiagnosticSeverity::Error,
			SourceLocation::fromToken(source_token), "Ambiguous same-type constructor selection", {});
	}
	if (!have_best) {
		selection_details = SemanticConstructorSelectionDetails{};
		return nullptr;
	}
	selection_details.winner = best.declaration;
	selection_details.ics = makeConstructorSelectionIcs(*best.parameter, source_category, best.rank, false, 0);
	selection_details.flags = makeConstructorSelectionFlags(*best.declaration, best.is_deleted, false, false);
	if (best.is_template) {
		selection_details.flags = selection_details.flags | ConstructorSelectionWinnerFlags::WinnerIsTemplate;
	}
	if (best.access != AccessSpecifier::Public) {
		selection_details.flags = selection_details.flags | ConstructorSelectionWinnerFlags::WinnerIsNonPublic;
	}
	selection_details.access = best.access;
	return best.declaration;
}

bool SemanticAnalysis::tryAnnotateSameTypeCopyInitConstructor(const ASTNode& expr_node, CanonicalTypeId arg_type_id, CanonicalTypeId param_type_id,
	const TypeSpecifierNode& arg_type, const TypeSpecifierNode& param_type, bool allow_implicit_special_member, ValueCategory source_category) {
	if (!expr_node.is<ExpressionNode>() || !arg_type_id || !param_type_id) {
		return false;
	}
	// A cast already on this expression means a converting constructor or
	// conversion operator was selected for it. Its slot's type is then the
	// conversion target, not the source class, so this is not a same-class
	// copy-initialization (and the earlier annotation must be left intact).
	if (const auto slot = getSlot(expr_node); slot.has_value() && slot->has_cast()) {
		return false;
	}
	const CanonicalTypeDesc& source_desc = type_context_.get(arg_type_id);
	const CanonicalTypeDesc& target_desc = type_context_.get(param_type_id);
	if (!is_struct_type(source_desc.category()) || !is_struct_type(target_desc.category()) ||
		!source_desc.type_index.is_valid() || !target_desc.type_index.is_valid() ||
		arg_type.is_array() || param_type.is_array() ||
		arg_type.runtime_pointer_depth() != 0 || param_type.runtime_pointer_depth() != 0 ||
		!isLogicallySameStructType(source_desc.type_index, target_desc.type_index)) {
		return false;
	}
	if (source_category == ValueCategory::PRValue) {
		return false;
	}
	const TypeInfo* const target_type_info = tryGetTypeInfo(target_desc.type_index);
	const StructTypeInfo* const struct_info = target_type_info != nullptr ? target_type_info->getStructInfo() : nullptr;
	if (struct_info == nullptr) {
		return false;
	}
	const Token source_token = FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(expr_node).value_or(Token{});
	SemanticConstructorSelectionDetails selection_details;
	const ConstructorDeclarationNode* const selected =
		selectSameTypeInitializationConstructor(*struct_info, arg_type, source_category, allow_implicit_special_member, source_token, selection_details);
	if (selected == nullptr) {
		// The ranked set here is non-explicit same-type reference constructors in
		// member_functions, retained deleted declarations, and materialized
		// constructor templates. Explicit constructors and inherited/base
		// constructors are outside this selector, so this diagnostic is scoped
		// to the published path.
		if (sameTypeVolatileSourceHasNoViableCandidate(*struct_info, arg_type.cv_qualifier(), source_category)) {
			throwNoMatchingSameTypeConstructor(context_, *struct_info, source_token);
		}
		bool has_declared_same_type_constructor = struct_info->isCopyConstructorDeleted() || struct_info->isMoveConstructorDeleted();
		for (const StructMemberFunction& member : struct_info->member_functions) {
			if (!member.is_constructor || !member.function_decl.is<ConstructorDeclarationNode>()) {
				continue;
			}
			const auto& ctor = member.function_decl.as<ConstructorDeclarationNode>();
			if (ctor.parameter_nodes().empty() || !ctor.parameter_nodes()[0].is<DeclarationNode>()) {
				continue;
			}
			const TypeSpecifierNode& parameter_type = ctor.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
			if ((parameter_type.is_reference() || parameter_type.is_rvalue_reference()) &&
				struct_info->isOwnTypeIndex(parameter_type.type_index())) {
				has_declared_same_type_constructor = true;
				break;
			}
		}
		if (allow_implicit_special_member && has_declared_same_type_constructor) {
			throwNoMatchingSameTypeConstructor(context_, *struct_info, source_token);
		}
		return false;
	}
	const ConstructorDeclarationNode& ctor = *selected;
	if (ctor.parameter_nodes().empty()) {
		return false;
	}
	if (!allow_implicit_special_member && (ctor.is_implicit() || ctor.is_explicitly_defaulted())) {
		return false;
	}
	if (hasFlag(selection_details.flags, ConstructorSelectionWinnerFlags::WinnerIsDeleted)) {
		const bool is_move = sameTypeConstructorParameter(ctor).is_rvalue_reference();
		const std::string_view message = StringBuilder()
			.append("Call to deleted ")
			.append(is_move ? "move" : "copy")
			.append(" constructor of '")
			.append(StringTable::getStringView(struct_info->getName()))
			.append("'")
			.commit();
		throw makeStructuredCompileError(context_.diagnostics(), is_move ? DiagnosticId::DeletedMoveConstructor : DiagnosticId::DeletedCopyConstructor,
			DiagnosticSeverity::Error, SourceLocation::fromToken(source_token), message, {});
	}
	// Access follows the selected declaration, not a class-wide flag.
	checkMemberAccess(selection_details.access, *struct_info, source_token, ctor.name(), false, target_desc.type_index, TypeIndex{});
	ImplicitCastInfo cast_info;
	cast_info.source_type_id = arg_type_id;
	cast_info.target_type_id = param_type_id;
	cast_info.cast_kind = StandardConversionKind::UserDefined;
	cast_info.value_category_after = ValueCategory::PRValue;
	cast_info.selected_constructor = &ctor;
	const CastInfoIndex cast_info_index = allocateCastInfo(cast_info);
	SemanticSlot slot = getSlot(expr_node).value_or(SemanticSlot{});
	slot.type_id = param_type_id;
	slot.cast_info_index = cast_info_index;
	slot.value_category = ValueCategory::PRValue;
	setSlot(expr_node, slot);
	stats_.slots_filled++;
	// Publishing an implicit special member also marks it ODR-used; the call is a
	// no-op for user-provided constructors, which are emitted from their body.
	markOdrUsedImplicitSpecialMember(*struct_info, ctor);
	TypeId owner_type_id = structuralTypeIdForStruct(*struct_info);
	publishInitializerConstructor(expr_node, selection_details, arg_type_id, param_type_id, source_category, owner_type_id,
		SourceLocation::fromToken(source_token));
	return true;
}

bool SemanticAnalysis::tryAnnotateLocalInitSameTypeConstructor(const ASTNode& expr_node, CanonicalTypeId init_type_id, CanonicalTypeId target_type_id,
	bool allow_implicit_special_member, ValueCategory source_category) {
	if (type_context_.get(target_type_id).ref_qualifier != ReferenceQualifier::None) {
		return false;
	}
	// Materializing the type specifiers here keeps the two large locals off the
	// recursive normalization path; the shared annotation logic still reads the
	// type specifier shape instead of a flat pointer/array projection.
	TypeSpecifierNode source_type = materializeTypeSpecifier(type_context_.get(init_type_id));
	source_type.set_reference_qualifier(ReferenceQualifier::None);
	TypeSpecifierNode target_type = materializeTypeSpecifier(type_context_.get(target_type_id));
	target_type.set_reference_qualifier(ReferenceQualifier::None);
	return tryAnnotateSameTypeCopyInitConstructor(expr_node, init_type_id, target_type_id, source_type, target_type, allow_implicit_special_member,
		source_category);
}

bool SemanticAnalysis::tryAnnotateCopyInitConvertingConstructor(const ASTNode& expr_node,
																CanonicalTypeId target_type_id,
																const char* context_description,
																CanonicalTypeId expr_type_id) {
	if (!target_type_id)
		return false;
	if (!expr_node.is<ExpressionNode>())
		return false;

	if (!expr_type_id)
		expr_type_id = inferExpressionType(expr_node);
	if (!expr_type_id || expr_type_id == target_type_id)
		return false;

	const CanonicalTypeDesc& from_desc = type_context_.get(expr_type_id);
	const CanonicalTypeDesc& to_desc = type_context_.get(target_type_id);

	if (!to_desc.type_index.is_valid())
		return false;
	if (!from_desc.pointer_levels.empty() || !to_desc.pointer_levels.empty())
		return false;
	if (!to_desc.array_dimensions.empty())
		return false;
	// Same-type copy/move initialization (modulo CV/ref qualifiers) is handled by
	// the implicit copy/move constructor and never requires picking a converting
	// constructor — even if all user-written converting ctors are explicit.
	// Without this short-circuit, sources whose canonical id only differs by a
	// const qualifier (e.g. accessing a member through a const `this`) reach the
	// converting-ctor scan below and incorrectly trip the explicit-ctor error.
	if (isLogicallySameStructType(from_desc.type_index, to_desc.type_index)) {
		const TypeInfo* same_type_info = tryGetTypeInfo(to_desc.type_index);
		if (same_type_info && same_type_info->getStructInfo()) {
			// [dcl.init]/17.6.1: a prvalue of the same class initializes the
			// destination directly, so guaranteed copy elision does not ODR-use a
			// copy/move constructor.
			const ValueCategory source_category = inferExpressionValueCategory(expr_node);
			if (source_category != ValueCategory::PRValue) {
				markOdrUsedSameTypeConstructor(*same_type_info->getStructInfo(), source_category != ValueCategory::LValue, CVQualifier::None);
			}
			return false;
		}
	}
	if (from_desc.ref_qualifier != ReferenceQualifier::None || to_desc.ref_qualifier != ReferenceQualifier::None)
		return false;
	if (from_desc.category() == TypeCategory::UserDefined ||
		from_desc.category() == TypeCategory::Invalid || isPlaceholderAutoType(from_desc.category())) {
		return false;
	}
	const TypeInfo* to_type_info = tryGetTypeInfo(to_desc.type_index);
	if (!to_type_info)
		return false;

	const StructTypeInfo* struct_info = to_type_info->getStructInfo();
	if (!struct_info)
		return false;
	const bool is_struct_object_derived_to_base =
		from_desc.category() == TypeCategory::Struct &&
		to_desc.category() == TypeCategory::Struct &&
		from_desc.type_index.is_valid() &&
		to_desc.type_index.is_valid() &&
		from_desc.type_index != to_desc.type_index;
	if (!is_struct_object_derived_to_base && !struct_info->hasAnyConstructor())
		return false;

	auto arg_type_opt = buildOverloadResolutionArgType(expr_node, nullptr);
	if (!arg_type_opt.has_value())
		return false;

	const TypeSpecifierNode& arg_type = *arg_type_opt;
	const ConstructorDeclarationNode* best_non_explicit = nullptr;
	const ConstructorDeclarationNode* best_any = nullptr;
	ConversionRank best_non_explicit_rank = ConversionRank::NoMatch;
	ConversionRank best_any_rank = ConversionRank::NoMatch;
	bool ambiguous_non_explicit = false;
	bool found_explicit_viable = false;

	for (const auto& member_func : struct_info->member_functions) {
		if (!member_func.is_constructor || !member_func.function_decl.is<ConstructorDeclarationNode>()) {
			continue;
		}

		const auto& ctor_decl = member_func.function_decl.as<ConstructorDeclarationNode>();
		if (isImplicitCopyOrMoveConstructorCandidate(*struct_info, ctor_decl)) {
			continue;
		}

		const auto& parameters = ctor_decl.parameter_nodes();
		if (parameters.empty() || countMinRequiredArgs(ctor_decl) > 1) {
			continue;
		}
		if (!parameters[0].is<DeclarationNode>()) {
			continue;
		}

		const ASTNode& param_type_node = parameters[0].as<DeclarationNode>().type_node();
		if (!param_type_node.is<TypeSpecifierNode>()) {
			continue;
		}
		const auto& param_type = param_type_node.as<TypeSpecifierNode>();
		if (!isCanonicalCtorTemplateArgumentsViable(ctor_decl, std::span<const TypeSpecifierNode>(&arg_type, 1))) {
			continue;
		}

		const TypeConversionResult conversion = can_convert_type(arg_type, param_type);
		if (!conversion.is_valid)
			continue;
		// A converting-constructor candidate already contributes the single permitted
		// user-defined conversion in the implicit conversion sequence. The source
		// argument must therefore reach the constructor's first parameter using only
		// standard conversions/reference binding, not another converting constructor.
		if (conversion.rank == ConversionRank::UserDefined)
			continue;

		if (!best_any || conversion.rank < best_any_rank) {
			best_any = &ctor_decl;
			best_any_rank = conversion.rank;
		}

		if (ctor_decl.is_explicit()) {
			found_explicit_viable = true;
			continue;
		}

		if (!best_non_explicit || conversion.rank < best_non_explicit_rank) {
			best_non_explicit = &ctor_decl;
			best_non_explicit_rank = conversion.rank;
			ambiguous_non_explicit = false;
		} else if (conversion.rank == best_non_explicit_rank) {
			ambiguous_non_explicit = true;
		}
	}

	if (ambiguous_non_explicit) {
		throw makeStructuredCompileError(
			context_.diagnostics(),
			DiagnosticId::AmbiguousConstructorCall,
			DiagnosticSeverity::Error,
			SourceLocation(),
			"Ambiguous constructor call",
			{});
	}
	if (!best_non_explicit) {
		if (is_struct_object_derived_to_base) {
			const DerivedBaseConversionInfo base_conversion =
				classifyDerivedBaseConversion(
					from_desc.type_index,
					to_desc.type_index,
					getCurrentMemberContext() != nullptr
						? getCurrentMemberContext()->type_index
						: TypeIndex{});
			const Token derived_base_source_token =
				FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(expr_node).value_or(Token{});
			if (base_conversion.kind == DerivedBaseConversionKind::Ambiguous) {
				throw makeStructuredCompileError(
					context_.diagnostics(),
					DiagnosticId::AmbiguousDerivedToBaseConversion,
					DiagnosticSeverity::Error,
					SourceLocation::fromToken(derived_base_source_token),
					"Ambiguous derived-to-base conversion",
					{});
			}
			if (base_conversion.kind == DerivedBaseConversionKind::Inaccessible) {
				throw makeStructuredCompileError(
					context_.diagnostics(),
					DiagnosticId::InaccessibleDerivedToBaseConversion,
					DiagnosticSeverity::Error,
					SourceLocation::fromToken(derived_base_source_token),
					"Cannot convert to an inaccessible base class",
					{});
			}
			if (base_conversion.kind == DerivedBaseConversionKind::UniquePublicNonVirtual ||
				base_conversion.kind == DerivedBaseConversionKind::PublicVirtual) {
				const bool prefer_move_ctor = !arg_type.is_lvalue_reference();
				SemanticConstructorSelectionDetails selection_details;
				const ConstructorDeclarationNode* same_type_ctor = selectSameTypeConstructorForClass(*struct_info,
					prefer_move_ctor ? ValueCategory::XValue : ValueCategory::LValue,
					arg_type.cv_qualifier(), FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(expr_node).value_or(Token{}), selection_details);
				if (same_type_ctor != nullptr && !hasFlag(selection_details.flags, ConstructorSelectionWinnerFlags::WinnerIsDeleted)) {
					ImplicitCastInfo cast_info;
					cast_info.source_type_id = expr_type_id;
					cast_info.target_type_id = target_type_id;
					cast_info.cast_kind = StandardConversionKind::DerivedToBase;
					cast_info.value_category_after = ValueCategory::PRValue;
					cast_info.selected_constructor = same_type_ctor;
					markOdrUsedImplicitSpecialMember(*struct_info, *cast_info.selected_constructor);

					const CastInfoIndex idx = allocateCastInfo(cast_info);
					SemanticSlot slot;
					slot.type_id = target_type_id;
					slot.cast_info_index = idx;
					slot.value_category = ValueCategory::PRValue;
					setSlot(expr_node, slot);
					stats_.slots_filled++;
					return true;
				}
			}
		}
		if (found_explicit_viable || best_any) {
			// Special case: don't error for integer -> comparison category conversions.
			// In deferred template bodies, inferExpressionType may not fully resolve
			// built-in <=> results as comparison category types, so semantic analysis
			// can see "int -> strong_ordering" instead of the final target type.
			// Codegen still produces the correct comparison category object.
			const StructTypeInfo* target_struct = to_type_info->getStructInfo();
			if (is_integer_type(from_desc.category()) && target_struct && toSizeT(target_struct->total_size) == 1) {
				const std::string_view target_name = StringTable::getStringView(to_type_info->name());
				if (isExactComparisonCategoryType(to_type_info->type_index_)) {
					FLASH_LOG(General, Debug, "Suppressed explicit-ctor error for comparison category type '",
							  target_name, "' from integer type", context_description);
					return false;
				}
			}
			FLASH_LOG(General, Error, "Cannot use copy initialization with explicit constructor for target type '",
					  StringTable::getStringView(to_type_info->name()), "' from type category ",
					  static_cast<int>(from_desc.category()), context_description);
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::ExplicitConstructorCopyInitialization,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(expr_node).value_or(Token{})),
				"Cannot use copy initialization with explicit constructor",
				{});
		}
		return false;
	}

	const auto& selected_params = best_non_explicit->parameter_nodes();
	if (selected_params.empty() || !selected_params[0].is<DeclarationNode>()) {
		return false;
	}
	const ASTNode& selected_param_type_node = selected_params[0].as<DeclarationNode>().type_node();
	if (!selected_param_type_node.is<TypeSpecifierNode>()) {
		return false;
	}

	const CanonicalTypeId param_type_id = canonicalizeType(selected_param_type_node.as<TypeSpecifierNode>());
	if (!param_type_id) {
		return false;
	}

	diagnoseScopedEnumConversion(expr_node, param_type_id, context_description, expr_type_id);
	const TypeSpecifierNode& selected_param_type = selected_param_type_node.as<TypeSpecifierNode>();
	auto& constructor_ref_bindings = call_ref_bindings_[&expr_node.as<ExpressionNode>()];
	journalPointerCacheWrite(&expr_node.as<ExpressionNode>());
	constructor_ref_bindings.clear();
	constructor_ref_bindings.resize(1);
	if (selected_param_type.is_reference() || selected_param_type.is_rvalue_reference()) {
		if (auto binding = buildCallArgReferenceBinding(expr_node, selected_param_type, " in converting constructor argument")) {
			constructor_ref_bindings.front() = *binding;
		}
	}

	ImplicitCastInfo cast_info;
	cast_info.source_type_id = expr_type_id;
	cast_info.target_type_id = target_type_id;
	const DerivedBaseConversionInfo selected_base_conversion =
		is_struct_object_derived_to_base
			? classifyDerivedBaseConversion(
				from_desc.type_index,
				to_desc.type_index,
				getCurrentMemberContext() != nullptr
					? getCurrentMemberContext()->type_index
					: TypeIndex{})
			: DerivedBaseConversionInfo{};
	const bool selected_same_type_ctor =
		is_struct_object_derived_to_base &&
		(selected_base_conversion.kind == DerivedBaseConversionKind::UniquePublicNonVirtual ||
		 selected_base_conversion.kind == DerivedBaseConversionKind::PublicVirtual) &&
		isSameTypeCopyOrMoveConstructorCandidate(*struct_info, *best_non_explicit);
	cast_info.cast_kind = selected_same_type_ctor
		? StandardConversionKind::DerivedToBase
		: StandardConversionKind::UserDefined;
	cast_info.value_category_after = ValueCategory::PRValue;
	cast_info.selected_constructor = best_non_explicit;

	const CastInfoIndex idx = allocateCastInfo(cast_info);

	SemanticSlot slot;
	slot.type_id = target_type_id;
	slot.cast_info_index = idx;
	slot.value_category = ValueCategory::PRValue;

	setSlot(expr_node, slot);
	stats_.slots_filled++;

	FLASH_LOG(General, Debug,
			  "SemanticAnalysis: annotated copy-init converting constructor for target struct type index ",
			  to_desc.type_index.index());
	return true;
}

// --- Return conversion annotation ---

bool SemanticAnalysis::isLogicallySameStructType(TypeIndex lhs_type_index, TypeIndex rhs_type_index) const {
	if (!lhs_type_index.is_valid() || !rhs_type_index.is_valid()) {
		return false;
	}
	if (!is_struct_type(lhs_type_index.category()) || !is_struct_type(rhs_type_index.category())) {
		return false;
	}
	if (lhs_type_index == rhs_type_index) {
		return true;
	}
	const TypeInfo* lhs_type_info = tryGetTypeInfo(lhs_type_index);
	const TypeInfo* rhs_type_info = tryGetTypeInfo(rhs_type_index);
	return lhs_type_info && rhs_type_info && lhs_type_info->name() == rhs_type_info->name();
}

bool SemanticAnalysis::isSameTypeConstructorCallInitialization(
	const ASTNode& expr_node,
	CanonicalTypeId target_type_id) {
	if (!target_type_id || !expr_node.is<ConstructorCallNode>()) {
		return false;
	}
	const CanonicalTypeId expr_type_id = inferExpressionType(expr_node);
	if (!expr_type_id) {
		return false;
	}
	if (expr_type_id == target_type_id) {
		return true;
	}
	const CanonicalTypeDesc& expr_desc = type_context_.get(expr_type_id);
	const CanonicalTypeDesc& target_desc = type_context_.get(target_type_id);
	return isLogicallySameStructType(expr_desc.type_index, target_desc.type_index);
}

void SemanticAnalysis::tryAnnotateVariableInitializationConversion(
	const ASTNode& init_expr,
	CanonicalTypeId target_type_id,
	const char* context_description,
	bool allow_deferral) {
	if (!target_type_id) {
		return;
	}
	if (isSameTypeConstructorCallInitialization(init_expr, target_type_id)) {
		return;
	}

	const CanonicalTypeId init_type_id = inferExpressionType(init_expr);
	// Both lvalues and xvalues select a same-type copy/move constructor. Publish
	// that selection so lowering never has to reconstruct it from an initializer's
	// overload-argument reference marker. Prvalues keep guaranteed copy elision.
	const ValueCategory init_category = inferExpressionValueCategory(init_expr);
	if (init_type_id && init_category != ValueCategory::PRValue &&
		tryAnnotateLocalInitSameTypeConstructor(init_expr, init_type_id, target_type_id, true, init_category)) {
		return;
	}
	if (tryAnnotateCopyInitConvertingConstructor(init_expr, target_type_id, context_description, init_type_id)) {
		return;
	}
	const void* init_expr_key = init_expr.is<ExpressionNode>()
									? static_cast<const void*>(&init_expr.as<ExpressionNode>())
									: nullptr;

	auto queuePendingCopyInitAnnotationRetry = [&]() {
		if (!allow_deferral || !init_expr_key) {
			return;
		}

		for (const auto& pending : pending_copy_init_annotations_) {
			if (pending.target_type_id != target_type_id || !pending.init_expr.is<ExpressionNode>()) {
				continue;
			}
			const void* pending_key = static_cast<const void*>(&pending.init_expr.as<ExpressionNode>());
			if (pending_key == init_expr_key) {
				return;
			}
		}

		pending_copy_init_annotations_.push_back({init_expr, target_type_id});
	};

	if (!init_type_id) {
		queuePendingCopyInitAnnotationRetry();
		return;
	}

	// Constructors for heavily-templated standard-library types can be materialized
	// only after lazy-member drain. If copy-init annotation did not produce a cast
	// slot yet, retry once after deferred semantic roots/auto-return resolution.
	if (allow_deferral && init_expr_key) {
		const CanonicalTypeDesc& target_desc = type_context_.get(target_type_id);
		const TypeInfo* target_type_info = target_desc.type_index.is_valid()
											   ? tryGetTypeInfo(target_desc.type_index)
											   : nullptr;
		if (target_type_info && target_type_info->getStructInfo() && init_type_id != target_type_id) {
			const auto existing_slot = getSlot(init_expr);
			if (!existing_slot.has_value() || !existing_slot->has_cast()) {
				queuePendingCopyInitAnnotationRetry();
			}
		}
	}

	if (auto existing_slot = init_expr_key ? getSlot(init_expr) : std::optional<SemanticSlot>{};
		existing_slot.has_value() && existing_slot->has_cast()) {
		return;
	}

	const bool annotated_conversion = tryAnnotateConversionByTypeId(init_expr, target_type_id, init_type_id);
	const CanonicalTypeDesc& source_desc = type_context_.get(init_type_id);
	const CanonicalTypeDesc& target_desc = type_context_.get(target_type_id);
	if (!annotated_conversion && source_desc.category() == TypeCategory::Struct && source_desc.pointer_levels.empty() &&
		source_desc.array_dimensions.empty() && target_desc.pointer_levels.empty() && target_desc.array_dimensions.empty()) {
		const TypeSpecifierNode source_type = materializeTypeSpecifier(source_desc);
		const TypeSpecifierNode target_type = materializeTypeSpecifier(target_desc);
		const auto explicit_conversion = selectBestUserDefinedConversion(source_type, target_type, ConversionFunctionContext::Explicit, true,
			inferExpressionValueCategory(init_expr), FunctionTemplateInstantiation::Definition);
		if (explicit_conversion.has_value() && !explicit_conversion->ambiguous &&
			explicit_conversion->function != nullptr && explicit_conversion->function->is_explicit()) {
			const Token source_token = FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(init_expr).value_or(Token{});
			const StringHandle conversion_name = explicit_conversion->function->decl_node().identifier_token().handle();
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::ExplicitConversionFunctionCopyInitialization,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(source_token),
				"conversion function '" + std::string(StringTable::getStringView(conversion_name)) +
					"' is explicit and cannot be used for copy-initialization",
				{});
		}
		// A class object that cannot reach a reference target through any viable
		// conversion function is ill-formed. Report it here instead of leaving the
		// reference uninitialized: [dcl.init.ref] rejects a conversion result that
		// is reference-related to the target referent but loses cv-qualification.
		if (target_desc.ref_qualifier != ReferenceQualifier::None) {
			TypeSpecifierNode target_value_type = target_type;
			target_value_type.set_reference_qualifier(ReferenceQualifier::None);
			const ConversionPlan value_plan = buildConversionPlan(source_type, target_value_type, &init_expr);
			if (value_plan.is_valid && value_plan.rank == ConversionRank::UserDefined && !buildConversionPlan(source_type, target_type, &init_expr).is_valid) {
				const Token source_token = FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(init_expr).value_or(Token{});
				throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::NoMatchingConversion, DiagnosticSeverity::Error,
					SourceLocation::fromToken(source_token), "no viable conversion from '" + readableConversionType(source_type, source_desc) + "' to '" +
						readableConversionType(target_type, target_desc) + "'", {});
			}
		}
	}
	diagnoseScopedEnumConversion(init_expr, target_type_id, context_description, init_type_id);
}

void SemanticAnalysis::tryAnnotateReturnConversion(const ASTNode& expr_node, const SemanticContext& ctx) {
	if (!ctx.current_function_return_type_id) {
		return;
	}
	if (isSameTypeConstructorCallInitialization(expr_node, *ctx.current_function_return_type_id)) {
		return;
	}
	// A named object that is not an elidable local cannot skip constructor
	// selection; returning it must run its same-type copy/move constructor.
	// Publish the selected constructor so lowering consumes a semantic fact
	// instead of deciding from an unqualified symbol lookup.
	if (expr_node.is<ExpressionNode>()) {
		if (const auto* identifier = std::get_if<IdentifierNode>(&expr_node.as<ExpressionNode>())) {
			const CanonicalTypeId source_type_id = inferExpressionType(expr_node);
			if (!namesNrvoCandidate(*identifier) && source_type_id) {
				// [class.copy.elision]/3: for a by-value parameter, overload
				// resolution is first performed as if the object were an rvalue,
				// then as an lvalue. Reference parameters declare no object and
				// only take the lvalue phase.
				if (currentFunctionParameterIsByValue(*identifier) &&
					tryAnnotateLocalInitSameTypeConstructor(expr_node, source_type_id, *ctx.current_function_return_type_id, false,
						ValueCategory::XValue)) {
					return;
				}
				if (tryAnnotateLocalInitSameTypeConstructor(expr_node, source_type_id, *ctx.current_function_return_type_id, false,
						ValueCategory::LValue)) {
					return;
				}
			}
		}
	}
	const CanonicalTypeId return_source_type_id = inferExpressionType(expr_node);
	if (return_source_type_id) {
		const CanonicalTypeDesc& return_source_desc = type_context_.get(return_source_type_id);
		const CanonicalTypeDesc& return_target_desc = type_context_.get(*ctx.current_function_return_type_id);
		if (return_target_desc.ref_qualifier == ReferenceQualifier::None &&
			inferExpressionValueCategory(expr_node) != ValueCategory::PRValue &&
			is_struct_type(return_source_desc.category()) && is_struct_type(return_target_desc.category()) &&
			return_source_desc.type_index.is_valid() && return_target_desc.type_index.is_valid() &&
			isLogicallySameStructType(return_source_desc.type_index, return_target_desc.type_index)) {
			const TypeInfo* return_target_info = tryGetTypeInfo(return_target_desc.type_index);
			if (return_target_info != nullptr && return_target_info->getStructInfo() != nullptr &&
				sameTypeVolatileSourceHasNoViableCandidate(*return_target_info->getStructInfo(), return_source_desc.base_cv,
					inferExpressionValueCategory(expr_node))) {
				throwNoMatchingSameTypeConstructor(context_, *return_target_info->getStructInfo(),
					FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(expr_node).value_or(Token{}));
			}
		}
	}
	if (!tryAnnotateCopyInitConvertingConstructor(expr_node, *ctx.current_function_return_type_id, " in return statement", {})) {
		tryAnnotateConversionByTypeId(expr_node, *ctx.current_function_return_type_id, {});
		diagnoseScopedEnumConversion(expr_node, *ctx.current_function_return_type_id,
										 " in return statement");
	}
}

std::optional<TypeSpecifierNode> SemanticAnalysis::resolveBinaryOperatorOverloadResultType(
	const ExpressionNode& expression_node,
	const BinaryOperatorNode& binary,
	const TypeSpecifierNode* lhs_type,
	const TypeSpecifierNode* rhs_type) const {
	if (std::get_if<BinaryOperatorNode>(&expression_node) != &binary) {
		throw InternalError("binary operator result query: expression node and operator do not match");
	}
	const auto declaration_result = resolveBinaryOperatorOverloadResultTypeFromDeclaration(binary, lhs_type, rhs_type);
	if (declaration_result.has_value()) {
		// Keep the selected declaration's TypeSpecifierNode so decltype retains
		// alias spelling and reference shape. The published canonical type is
		// intentionally not compared here: alias, auto-return, and owner-based
		// self-reference paths legitimately produce different canonical shapes.
		return declaration_result;
	}
	const auto slot = getSlotBySyntaxHandle(&expression_node);
	if (slot.has_value() && slot->expression_result_id) {
		const SemanticExprInfo* published = findUsablePublishedResult(slot->expression_result_id, SemanticExprFlags::IsOperatorResultPublished);
		if (published != nullptr && published->type_id) {
			return materializeTypeSpecifier(type_context_.get(published->type_id));
		}
	}
	return std::nullopt;
}

std::optional<TypeSpecifierNode> SemanticAnalysis::resolveBinaryOperatorOverloadResultTypeFromDeclaration(
	const BinaryOperatorNode& binary,
	const TypeSpecifierNode* lhs_type,
	const TypeSpecifierNode* rhs_type) const {
	if (binary.has_resolved_member_operator_overload()) {
		const StructMemberFunction* member_overload = binary.resolved_member_operator_overload();
		if (member_overload == nullptr || !member_overload->function_decl.is<FunctionDeclarationNode>()) {
			return std::nullopt;
		}
		const ASTNode& type_node = member_overload->function_decl.as<FunctionDeclarationNode>().decl_node().type_node();
		if (!type_node.is<TypeSpecifierNode>()) {
			return std::nullopt;
		}
		TypeSpecifierNode return_type = type_node.as<TypeSpecifierNode>();
		if (lhs_type != nullptr && lhs_type->type_index().is_valid()) {
			return_type = resolveBinaryOperatorTypeForSelfReference(return_type, lhs_type->type_index());
		}
		return return_type;
	}
	if (binary.has_resolved_free_function_operator_overload()) {
		const FunctionDeclarationNode* free_overload = binary.resolved_free_function_operator_overload();
		if (free_overload == nullptr) {
			return std::nullopt;
		}
		const ASTNode& type_node = free_overload->decl_node().type_node();
		if (!type_node.is<TypeSpecifierNode>()) {
			return std::nullopt;
		}
		TypeSpecifierNode return_type = type_node.as<TypeSpecifierNode>();
		if (lhs_type != nullptr && lhs_type->type_index().is_valid()) {
			return_type = resolveBinaryOperatorTypeForSelfReference(return_type, lhs_type->type_index());
		}
		if (rhs_type != nullptr && rhs_type->type_index().is_valid()) {
			return_type = resolveBinaryOperatorTypeForSelfReference(return_type, rhs_type->type_index());
		}
		return return_type;
	}
	return std::nullopt;
}

void SemanticAnalysis::publishResolvedBinaryOperatorResult(const ExpressionNode& node, const BinaryOperatorNode& bin_op) {
	const auto slot = getSlotBySyntaxHandle(&node);
	if (!slot.has_value() || !slot->expression_result_id) {
		return;
	}
	SemanticExprInfo* found = beginExpressionRecordMutation(slot->expression_result_id);
	if (found == nullptr) {
		return;
	}
	SemanticExprInfo& published = *found;
	auto invalidate = [&]() {
		published.flags = clearFlag(published.flags, SemanticExprFlags::IsOperatorResultPublished);
	};
	if (!slot->type_id || slot->type_id.value > type_context_.size()) {
		invalidate();
		return;
	}
	if (!bin_op.has_resolved_member_operator_overload() && !bin_op.has_resolved_free_function_operator_overload()) {
		invalidate();
		return;
	}
	// Export the result sema already inferred from the selected overload. Do not
	// re-resolve the declaration here: inferExpressionType and the call-target
	// path own self-reference, auto returns, and canonical owner substitution.
	published.type_id = slot->type_id;
	published.value_category = slot->value_category;
	published.source_value_category = inferExpressionValueCategory(ASTNode(&node));
	// normalizeExpression already copied the slot's cast into the record. A
	// conversion annotation after normalization owns that cast, so clearing it
	// here would leave a reachable but stale result for the operator expression.
	published.flags = published.flags | SemanticExprFlags::IsOperatorResultPublished;
}

namespace {
bool isSpaceshipRewritableComparison(OverloadableOperator op) {
	return op == OverloadableOperator::Equal || op == OverloadableOperator::NotEqual ||
		op == OverloadableOperator::Less || op == OverloadableOperator::Greater ||
		op == OverloadableOperator::LessEqual || op == OverloadableOperator::GreaterEqual;
}

}

void SemanticAnalysis::publishComparisonRewriteResult(const ExpressionNode& node, const BinaryOperatorNode& bin_op) {
	FrontendContext& frontend = requireFrontendContext();
	const auto slot = getSlotBySyntaxHandle(&node);
	if (!slot.has_value() || !slot->expression_result_id) {
		return;
	}
	const ExprId id = slot->expression_result_id;
	auto invalidate = [&]() {
		frontend.comparisonRewriteFacts().erase(id);
		if (SemanticExprInfo* published = beginExpressionRecordMutation(id); published != nullptr) {
			published->flags = clearFlag(published->flags, SemanticExprFlags::IsComparisonRewritePublished);
		}
	};
	// TODO(C++20): [class.compare.default]/5 implicitly declares == only for a
	// defaulted <=>. The six-op rewrite stays here for the existing corpus with
	// a user-provided <=> until boundary 5 ranks one combined candidate set;
	// that engine will also handle a reversed candidate with a better ICS than
	// the non-synthesized candidate we prefer here.
	const OverloadableOperator op_kind = bin_op.operator_kind();
	if (!isSpaceshipRewritableComparison(op_kind) || bin_op.has_resolved_operator_overload() ||
		!bin_op.get_lhs().is<ExpressionNode>() || !bin_op.get_rhs().is<ExpressionNode>()) {
		invalidate();
		return;
	}
	const CanonicalTypeId lhs_id = inferExpressionType(bin_op.get_lhs());
	const CanonicalTypeId rhs_id = inferExpressionType(bin_op.get_rhs());
	if (!lhs_id || !rhs_id) {
		invalidate();
		return;
	}
	const CanonicalTypeDesc& lhs_desc = type_context_.get(lhs_id);
	const CanonicalTypeDesc& rhs_desc = type_context_.get(rhs_id);
	if (!is_struct_type(lhs_desc.category()) && !is_struct_type(rhs_desc.category())) {
		invalidate();
		return;
	}
	const TypeSpecifierNode lhs_spec = materializeTypeSpecifier(lhs_desc);
	const TypeSpecifierNode rhs_spec = materializeTypeSpecifier(rhs_desc);
	auto find_candidate = [&](const TypeSpecifierNode& left, const TypeSpecifierNode& right, const ASTNode& left_node, const ASTNode& right_node) {
		return findBinaryOperatorOverloadWithFreeFunction(left, right, OverloadableOperator::Spaceship, gSymbolTable, &left_node, &right_node);
	};
	OperatorOverloadResult selection = find_candidate(lhs_spec, rhs_spec, bin_op.get_lhs(), bin_op.get_rhs());
	bool reversed = false;
	if (!selection.has_match && !selection.is_ambiguous) {
		selection = find_candidate(rhs_spec, lhs_spec, bin_op.get_rhs(), bin_op.get_lhs());
		reversed = selection.has_match;
	}
	if (selection.is_ambiguous) {
		throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::AmbiguousOperatorOverload, DiagnosticSeverity::Error,
			SourceLocation::fromToken(bin_op.get_token()), "Ambiguous overload for rewritten comparison", {});
	}
	if (!selection.has_match) {
		invalidate();
		return;
	}
	const FunctionDeclarationNode* function = selection.is_free_function
		? selection.free_function_overload
		: (selection.member_overload != nullptr && selection.member_overload->function_decl.is<FunctionDeclarationNode>()
			? &selection.member_overload->function_decl.as<FunctionDeclarationNode>() : nullptr);
	if (function == nullptr || function->is_template_pattern() || isTemplateDerivedFreeFunctionTarget(function)) {
		// Member `<=>`, rewritten candidates that need a template, and other
		// boundary-5 shapes stay unsupported instead of being guessed here.
		invalidate();
		return;
	}
	if (function->is_deleted()) {
		throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::DeletedOperatorFunction, DiagnosticSeverity::Error,
			SourceLocation::fromToken(bin_op.get_token()), "Call to deleted function 'operator<=>'", {});
	}
	if (!selection.is_free_function) {
		TypeIndex owner_index = selection.compatibility_declaring_type_index;
		if (!owner_index.is_valid() && selection.declaring_type) {
			const TypeInfo* owner_info = tryFindCanonicalOverloadClassTypeInfo(frontend.canonicalTypes(), selection.declaring_type);
			if (owner_info != nullptr) {
				owner_index = owner_info->registeredTypeIndex();
			}
		}
		const TypeInfo* owner_info = tryGetTypeInfo(owner_index);
		const StructTypeInfo* owner_struct = owner_info != nullptr ? owner_info->getStructInfo() : nullptr;
		if (owner_struct == nullptr) {
			throw InternalError("comparison rewrite: member spaceship owner is unpublished");
		}
		checkMemberAccess(selection.member_overload->access, *owner_struct, bin_op.get_token(),
			StringTable::getOrInternStringHandle("operator<=>"), false, TypeIndex{}, TypeIndex{});
	}

	const ASTNode& spaceship_lhs = reversed ? bin_op.get_rhs() : bin_op.get_lhs();
	const ASTNode& spaceship_rhs = reversed ? bin_op.get_lhs() : bin_op.get_rhs();
	const Token& source_token = bin_op.get_token();
	Token spaceship_token(Token::Type::Operator, "<=>"sv, source_token.line(), source_token.column(), source_token.file_index());
	ASTNode spaceship_expr = ASTNode::emplace_node<ExpressionNode>(
		BinaryOperatorNode(spaceship_token, spaceship_lhs, spaceship_rhs));
	BinaryOperatorNode& spaceship_binary = std::get<BinaryOperatorNode>(spaceship_expr.as<ExpressionNode>());
	if (selection.is_free_function) {
		spaceship_binary.set_resolved_free_function_operator_overload(function);
	} else {
		spaceship_binary.set_resolved_member_operator_overload(selection.member_overload, selection.declaring_type);
	}
	(void)ensureBinaryOperatorCallTarget(spaceship_binary);
	const BinaryOperatorCallTargetId spaceship_target = spaceship_binary.resolved_operator_call_target();
	if (!spaceship_target) {
		throw InternalError("comparison rewrite: selected spaceship has no call target");
	}
	const BinaryOperatorCallTarget& target = frontend.binaryOperatorCallTarget(spaceship_target);
	const CanonicalTypeId category_id = target.return_type;
	if (!category_id || category_id.value > type_context_.size()) {
		throw InternalError("comparison rewrite: unpublished category type");
	}
	const CanonicalTypeDesc& category_desc = type_context_.get(category_id);

	SemanticComparisonRewriteFact fact;
	fact.spaceship_target = spaceship_target;
	fact.comparison_op = op_kind;
	fact.category_type = category_id;
	fact.flags = reversed
		? static_cast<uint8_t>(SemanticComparisonRewriteFact::Reversed | SemanticComparisonRewriteFact::Synthesized)
		: SemanticComparisonRewriteFact::None;
	if (!is_struct_type(category_desc.category())) {
		fact.flags = static_cast<uint8_t>(fact.flags | SemanticComparisonRewriteFact::CategoryBuiltin);
	} else {
		const TypeSpecifierNode category_spec = materializeTypeSpecifier(category_desc);
		const TypeSpecifierNode zero_spec(TypeCategory::Int, TypeQualifier::None, SizeInBits{32}, source_token, CVQualifier::None);
		const bool category_first = !reversed;
		const TypeSpecifierNode& comparison_left = category_first ? category_spec : zero_spec;
		const TypeSpecifierNode& comparison_right = category_first ? zero_spec : category_spec;
		const ASTNode& comparison_left_node = category_first ? spaceship_expr : bin_op.get_lhs();
		const ASTNode& comparison_right_node = category_first ? bin_op.get_rhs() : spaceship_expr;
		OperatorOverloadResult comparison = findBinaryOperatorOverloadWithFreeFunction(
			comparison_left, comparison_right, op_kind, gSymbolTable, &comparison_left_node, &comparison_right_node);
		if (comparison.is_ambiguous || !comparison.has_match) {
			throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::OperatorOverloadNotFound, DiagnosticSeverity::Error,
				SourceLocation::fromToken(bin_op.get_token()), "Comparison category has no operator for literal 0", {});
		}
		const FunctionDeclarationNode* comparison_function = comparison.is_free_function
			? comparison.free_function_overload
			: (comparison.member_overload != nullptr && comparison.member_overload->function_decl.is<FunctionDeclarationNode>()
				? &comparison.member_overload->function_decl.as<FunctionDeclarationNode>() : nullptr);
		if (comparison_function == nullptr || isTemplateDerivedFreeFunctionTarget(comparison_function)) {
			throw InternalError("comparison rewrite: unsupported category comparison template");
		}
		ASTNode comparison_expr = ASTNode::emplace_node<ExpressionNode>(
			BinaryOperatorNode(bin_op.get_token(), comparison_left_node, comparison_right_node));
		BinaryOperatorNode& comparison_binary = std::get<BinaryOperatorNode>(comparison_expr.as<ExpressionNode>());
		if (comparison.is_free_function) {
			comparison_binary.set_resolved_free_function_operator_overload(comparison_function);
		} else {
			comparison_binary.set_resolved_member_operator_overload(comparison.member_overload, comparison.declaring_type);
		}
		(void)ensureBinaryOperatorCallTarget(comparison_binary);
		fact.comparison_target = comparison_binary.resolved_operator_call_target();
		if (!fact.comparison_target) {
			throw InternalError("comparison rewrite: category comparison has no call target");
		}
	}

	CanonicalTypeDesc bool_desc;
	bool_desc.type_index = nativeTypeIndex(TypeCategory::Bool);
	fact.result_type = type_context_.intern(bool_desc);
	frontend.comparisonRewriteFacts().publish(id, fact);
	if (SemanticExprInfo* published = beginExpressionRecordMutation(id); published != nullptr) {
		published->flags = published->flags | SemanticExprFlags::IsComparisonRewritePublished;
	}
}

const SemanticComparisonRewriteFact* SemanticAnalysis::getPublishedComparisonRewrite(const ExpressionNode& node) const {
	const auto slot = getSlotBySyntaxHandle(&node);
	if (!slot.has_value() || !slot->expression_result_id) {
		return nullptr;
	}
	const SemanticComparisonRewriteFact* fact = requireFrontendContext().comparisonRewriteFacts().find(slot->expression_result_id);
	if (fact == nullptr) {
		return nullptr;
	}
	return findUsablePublishedResult(slot->expression_result_id, SemanticExprFlags::IsComparisonRewritePublished) != nullptr ? fact : nullptr;
}

std::optional<TypeSpecifierNode> SemanticAnalysis::resolveBuiltinAssignmentOrCommaResultType(
	const BinaryOperatorNode& binary,
	const TypeSpecifierNode* lhs_type,
	const TypeSpecifierNode* rhs_type) const {
	if (binary.has_resolved_operator_overload() || binary.has_ambiguous_operator_overload()) {
		return std::nullopt;
	}
	// This is a type query used during parsing, not an error check. Invalid
	// assignment shapes (const/void/array LHS, mismatched compound operands)
	// intentionally still receive the structural result type so decltype and
	// deduction can continue; the evaluated form is diagnosed during
	// normalization, which owns modifiable-lvalue and conversion checks.
	const std::string_view op = binary.op();
	if (op == ",") {
		// [expr.comma]/1: the type and value category are those of the RHS.
		return rhs_type != nullptr ? std::optional<TypeSpecifierNode>(*rhs_type) : std::nullopt;
	}
	if (tok::isAssignmentOp(op)) {
		// [expr.ass]/1: the result is an lvalue referring to the LHS.
		return lhs_type != nullptr ? std::optional<TypeSpecifierNode>(*lhs_type) : std::nullopt;
	}
	return std::nullopt;
}

// --- Binary operation facts ---

// The single policy for the operation types of a binary expression. Publication
// stores its answer; codegen-synthesized expressions resolve it on demand from
// the operand types codegen registered with sema. Each returned field is a type
// the C++20 grammar distinguishes, so none substitutes for another:
// - operand_common_type: [expr.arith.conv], the promoted LHS for [expr.shift],
//   the composite pointer type of [expr.eq]/[expr.rel], or the class type of a
//   same-type class comparison.
// - rhs_conversion_type: the independent [expr.shift] RHS promotion.
// - compound_back_conversion_type: the [expr.ass]/7 conversion back to E1.
std::optional<SemanticBinaryOperationFacts> SemanticAnalysis::resolveBinaryOperationFacts(
	const BinaryOperatorNode& bin_op, CanonicalTypeId lhs_id, const CanonicalTypeDesc& lhs_desc, const CanonicalTypeDesc& rhs_desc) {
	const std::string_view op = bin_op.op();
	const bool is_shift = tok::isShiftOp(op) || tok::isShiftAssignmentOp(op);
	const bool is_compound_assignment = isCompoundAssignmentOp(op);
	auto pointerLike = [](const CanonicalTypeDesc& desc) {
		return descriptorHasProjectablePointerOrArray(desc) || desc.function_signature.has_value() ||
			desc.category() == TypeCategory::FunctionPointer ||
			desc.category() == TypeCategory::MemberObjectPointer ||
			desc.category() == TypeCategory::MemberFunctionPointer;
	};
	auto isNullPointerConstant = [](const ASTNode& operand, const CanonicalTypeDesc& desc) {
		if (desc.category() == TypeCategory::Nullptr) {
			return true;
		}
		if (!operand.is<ExpressionNode>()) {
			return false;
		}
		const ExpressionNode& expression = operand.as<ExpressionNode>();
		if (const auto* identifier = std::get_if<IdentifierNode>(&expression)) {
			return identifier->name() == "nullptr";
		}
		if (const auto* literal = std::get_if<NumericLiteralNode>(&expression)) {
			const NumericLiteralValue value = literal->value();
			const auto* integer = std::get_if<unsigned long long>(&value);
			return integer != nullptr && *integer == 0;
		}
		return false;
	};
	const bool is_comparison = op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=";
	if (is_comparison) {
		CanonicalTypeDesc operation_type;
		bool has_operation_type = false;
		if (pointerLike(lhs_desc) || pointerLike(rhs_desc)) {
			const std::optional<CanonicalTypeDesc> common_pointer = tryGetConditionalPointerType(
				lhs_desc, rhs_desc, isNullPointerConstant(bin_op.get_lhs(), lhs_desc), isNullPointerConstant(bin_op.get_rhs(), rhs_desc));
			if (common_pointer.has_value()) {
				operation_type = *common_pointer;
				has_operation_type = true;
			} else if (pointerLike(lhs_desc) && pointerLike(rhs_desc)) {
				// The comparison reads both pointer representations and emits no
				// conversion, so a derived-to-base adjustment that the conditional
				// helper cannot represent is still a valid comparison operand type.
				operation_type = lhs_desc;
				has_operation_type = true;
			}
		} else if (lhs_desc.category() == TypeCategory::Nullptr && rhs_desc.category() == TypeCategory::Nullptr) {
			operation_type = lhs_desc;
			has_operation_type = true;
		} else if ((lhs_desc.category() == TypeCategory::Nullptr && isNullPointerConstant(bin_op.get_rhs(), rhs_desc)) ||
			(rhs_desc.category() == TypeCategory::Nullptr && isNullPointerConstant(bin_op.get_lhs(), lhs_desc))) {
			// [expr.eq]/2: nullptr compares equal to any null pointer constant.
			// The nullptr operand supplies the comparison's composite type.
			operation_type = lhs_desc.category() == TypeCategory::Nullptr ? lhs_desc : rhs_desc;
			has_operation_type = true;
		} else if (lhs_desc.category() == TypeCategory::Struct && rhs_desc.category() == TypeCategory::Struct &&
			lhs_desc.type_index == rhs_desc.type_index) {
			operation_type = lhs_desc;
			has_operation_type = true;
		}
		if (has_operation_type) {
			// A callable or member pointer's flat declarator projection spells the
			// pointee category plus one pointer level. Lowering compares pointer
			// representations, so the operation category is the pointer's own class,
			// never the pointee's floating or record category.
			auto pointer_operation_category = [&]() -> std::optional<TypeCategory> {
				if (lhs_desc.category() == TypeCategory::MemberObjectPointer || rhs_desc.category() == TypeCategory::MemberObjectPointer) {
					return TypeCategory::MemberObjectPointer;
				}
				if (lhs_desc.category() == TypeCategory::MemberFunctionPointer ||
					rhs_desc.category() == TypeCategory::MemberFunctionPointer) {
					return TypeCategory::MemberFunctionPointer;
				}
				CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
				for (const CanonicalTypeDesc* operand : {&lhs_desc, &rhs_desc}) {
					if (!operand->structural_type_id) {
						continue;
					}
					const CanonicalTypeKind kind = nodeUnderQualifiersAndReferences(table, operand->structural_type_id).kind;
					if (kind == CanonicalTypeKind::MemberObjectPointer) {
						return TypeCategory::MemberObjectPointer;
					}
					if (kind == CanonicalTypeKind::MemberFunctionPointer) {
						return TypeCategory::MemberFunctionPointer;
					}
				}
				if (lhs_desc.category() == TypeCategory::FunctionPointer || rhs_desc.category() == TypeCategory::FunctionPointer ||
					operation_type.function_signature.has_value()) {
					return TypeCategory::FunctionPointer;
				}
				return std::nullopt;
			}();
			if (pointer_operation_category.has_value()) {
				operation_type = CanonicalTypeDesc{};
				operation_type.type_index = nativeTypeIndex(*pointer_operation_category);
			}
			SemanticBinaryOperationFacts facts;
			facts.operand_common_type = type_context_.intern(operation_type);
			return facts;
		}
	}
	if (is_compound_assignment && pointerLike(lhs_desc)) {
		// Pointer compound assignment performs the operation on the pointer and a
		// scaled integer offset. The operation type is the integer arithmetic type
		// that scale/add use, matching [expr.add] rather than the pointee category.
		SemanticBinaryOperationFacts facts;
		CanonicalTypeDesc operation_desc;
		operation_desc.type_index = nativeTypeIndex(TypeCategory::Int);
		facts.operand_common_type = type_context_.intern(operation_desc);
		if (is_shift) {
			CanonicalTypeDesc rhs_desc_promoted;
			rhs_desc_promoted.type_index = nativeTypeIndex(promote_integer_type(rhs_desc.category()));
			facts.rhs_conversion_type = type_context_.intern(rhs_desc_promoted);
		}
		return facts;
	}
	auto promotedCategory = [](const CanonicalTypeDesc& desc) {
		if (desc.category() == TypeCategory::Enum) {
			return promote_integer_type(resolveEnumUnderlyingTypeCategory(desc.type_index));
		}
		return promote_integer_type(desc.category());
	};
	auto is_scalar_operand = [](const CanonicalTypeDesc& desc) {
		// A primitive arithmetic type's TypeCategory is its canonical identity;
		// by construction it carries no structural TypeId.
		if (is_standard_arithmetic_type(desc.category())) {
			return true;
		}
		// Enum identity is nominal. A valid TypeIndex resolves the underlying type;
		// an enum without one cannot be promoted and stays unpublished.
		return desc.category() == TypeCategory::Enum && desc.type_index.is_valid();
	};
	// An unresolved nominal operand (template placeholder) carries no arithmetic
	// rank. When the other operand is a concrete arithmetic type, that type is the
	// operation type; a real class operand with an operator was cleared as an
	// overload above, and builtin arithmetic on a class is ill-formed.
	auto is_opaque_nominal = [](TypeCategory category) {
		return category == TypeCategory::UserDefined || category == TypeCategory::TypeAlias ||
			category == TypeCategory::Template;
	};
	const bool lhs_is_operand = is_scalar_operand(lhs_desc) ||
		(is_opaque_nominal(lhs_desc.category()) && is_standard_arithmetic_type(rhs_desc.category()));
	const bool rhs_is_operand = is_scalar_operand(rhs_desc) ||
		(is_opaque_nominal(rhs_desc.category()) && is_standard_arithmetic_type(lhs_desc.category()));
	if (!lhs_is_operand || !rhs_is_operand) {
		return std::nullopt;
	}
	const TypeCategory promoted_lhs = promotedCategory(lhs_desc);
	const TypeCategory promoted_rhs = promotedCategory(rhs_desc);
	const TypeCategory common = is_shift ? promoted_lhs : get_common_type(promoted_lhs, promoted_rhs);
	if (common == TypeCategory::Invalid) {
		return std::nullopt;
	}
	SemanticBinaryOperationFacts facts;
	CanonicalTypeDesc common_desc;
	common_desc.type_index = nativeTypeIndex(common);
	facts.operand_common_type = type_context_.intern(common_desc);
	if (is_shift) {
		CanonicalTypeDesc rhs_desc_promoted;
		rhs_desc_promoted.type_index = nativeTypeIndex(promoted_rhs);
		facts.rhs_conversion_type = type_context_.intern(rhs_desc_promoted);
	}
	if (is_compound_assignment) {
		// [expr.ass]/7: the operation result converts back to E1's type. The LHS
		// operand slot may already have been rewritten to the operation common
		// type, so recover E1's own type from the source of the annotated
		// conversion. Without an annotated conversion the operand type is
		// unchanged and lhs_id is E1's type.
		CanonicalTypeId left_type_id = lhs_id;
		if (bin_op.get_lhs().is<ExpressionNode>()) {
			const auto lhs_slot = getSlotBySyntaxHandle(&bin_op.get_lhs().as<ExpressionNode>());
			if (lhs_slot.has_value() && lhs_slot->cast_info_index) {
				left_type_id = cast_info_table_[lhs_slot->cast_info_index.value - 1].source_type_id;
			}
		}
		const CanonicalTypeDesc& left_desc = type_context_.get(left_type_id);
		if (common != left_desc.category()) {
			// E1's own category, not its enum arithmetic type, is the conversion
			// target; an enum left operand converts back to the enum type.
			CanonicalTypeDesc lhs_back_desc;
			lhs_back_desc.type_index = left_desc.type_index;
			facts.compound_back_conversion_type = type_context_.intern(lhs_back_desc);
		}
	}
	return facts;
}

void SemanticAnalysis::publishBinaryOperationFacts(const ExpressionNode& node, const BinaryOperatorNode& bin_op) {
	const auto slot = getSlotBySyntaxHandle(&node);
	if (!slot.has_value() || !slot->expression_result_id) {
		return;
	}
	const ExprId id = slot->expression_result_id;
	auto& facts_table = requireFrontendContext().binaryOperationFacts();
	// Re-normalization can change the operator shape. An early return must
	// invalidate facts published for the previous shape.
	auto clear = [&]() { facts_table.erase(id); };
	if (!slot->has_type()) {
		clear();
		return;
	}
	const std::string_view op = bin_op.op();
	const bool is_compound_assignment = isCompoundAssignmentOp(op);
	// Simple assignment, comma, spaceship, logical operators, and overloaded
	// operators have their own result rules. A compound assignment still performs
	// a builtin binary operation, so it publishes the operand facts of E1 op E2
	// together with the [expr.ass]/7 back-conversion instead of being cleared.
	if ((tok::isAssignmentOp(op) && !is_compound_assignment) || tok::isLogicalOp(op) || op == "," || op == "<=>" ||
		bin_op.has_resolved_operator_overload()) {
		clear();
		return;
	}
	const CanonicalTypeId lhs_id = inferExpressionType(bin_op.get_lhs());
	const CanonicalTypeId rhs_id = inferExpressionType(bin_op.get_rhs());
	if (!lhs_id || !rhs_id) {
		clear();
		return;
	}
	const std::optional<SemanticBinaryOperationFacts> facts = resolveBinaryOperationFacts(
		bin_op, lhs_id, type_context_.get(lhs_id), type_context_.get(rhs_id));
	if (!facts.has_value()) {
		clear();
		return;
	}
	facts_table.getOrCreate(id) = *facts;
}

std::optional<SemanticBinaryOperationFacts> SemanticAnalysis::getPublishedBinaryOperationFacts(const ExpressionNode& node) {
	const auto slot = getSlotBySyntaxHandle(&node);
	if (slot.has_value() && slot->expression_result_id) {
		const SemanticBinaryOperationFacts* facts = requireFrontendContext().binaryOperationFacts().find(slot->expression_result_id);
		if (facts != nullptr) {
			return *facts;
		}
	}
	// A missing fact is re-resolved from the operand types for the forms whose
	// operation type is a builtin conversion. Re-normalization and codegen-
	// synthesized expressions can reach lowering after the publication visit, and
	// the operand types are still the semantic authority.
	const auto* bin_op = std::get_if<BinaryOperatorNode>(&node);
	if (bin_op == nullptr) {
		return std::nullopt;
	}
	const std::string_view op = bin_op->op();
	const bool is_shift = tok::isShiftOp(op) || tok::isShiftAssignmentOp(op);
	const bool resolves_operand_type = op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=" ||
		tok::isArithmeticBinaryOp(op) || tok::isBitwiseBinaryOp(op) || is_shift;
	if (!resolves_operand_type) {
		return std::nullopt;
	}
	const CanonicalTypeId inferred_lhs_id = inferExpressionType(bin_op->get_lhs());
	const CanonicalTypeId inferred_rhs_id = inferExpressionType(bin_op->get_rhs());
	// Slot ids can outlive a speculative rollback, so validate before indexing
	// the canonical arena. An invalid id means the expression has no authority.
	const CanonicalTypeDesc* lhs_desc = type_context_.find(inferred_lhs_id);
	const CanonicalTypeDesc* rhs_desc = type_context_.find(inferred_rhs_id);
	if (lhs_desc == nullptr || rhs_desc == nullptr) {
		// An unscoped enumerator can be the one operand sema cannot type on its
		// own. Its enum sibling supplies the nominal type that [conv.prom] then
		// promotes, so the comparison still resolves to the integer operation.
		const CanonicalTypeDesc* known_desc = lhs_desc != nullptr ? lhs_desc : rhs_desc;
		if (known_desc == nullptr || known_desc->category() != TypeCategory::Enum) {
			return std::nullopt;
		}
		const CanonicalTypeId known_id = lhs_desc != nullptr ? inferred_lhs_id : inferred_rhs_id;
		return resolveBinaryOperationFacts(*bin_op, known_id, *known_desc, *known_desc);
	}
	return resolveBinaryOperationFacts(*bin_op, inferred_lhs_id, *lhs_desc, *rhs_desc);
}

const SemanticNewExpressionFact* SemanticAnalysis::getPublishedNewExpressionFacts(const ExpressionNode& node) const {
	const auto slot = getSlotBySyntaxHandle(&node);
	if (slot.has_value() && slot->expression_result_id) {
		return requireFrontendContext().newExpressionFacts().find(slot->expression_result_id);
	}
	return nullptr;
}

void SemanticAnalysis::publishNewExpressionFacts(const ExpressionNode& node, const NewExpressionNode& new_expression) {
	const auto slot = getSlotBySyntaxHandle(&node);
	if (!slot.has_value() || !slot->expression_result_id) {
		throw InternalError("new-expression fact: expression has no published ExprId");
	}
	const ExprId id = slot->expression_result_id;
	auto& facts = requireFrontendContext().newExpressionFacts();
	facts.erase(id);

	if (!new_expression.type_node().has_value() || !new_expression.type_node().is<TypeSpecifierNode>()) {
		throw InternalError("new-expression fact: type node is not a type specifier");
	}
	const CanonicalTypeId base_id = canonicalizeType(new_expression.type_node().as<TypeSpecifierNode>());
	if (!base_id) {
		throw InternalError("new-expression fact: allocated type has no canonical identity");
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const TypeId allocated_type = resolveUnaryOperandStructuralType(type_context_.get(base_id));
	if (!allocated_type) {
		throw InternalError("new-expression fact: allocated type has no structural identity");
	}
	const TypeId object_type = canonicalReferentType(table, allocated_type);

	TypeId leaf_type = object_type;
	for (;;) {
		const CanonicalTypeNode current = table.node(leaf_type);
		if (current.child && (current.kind == CanonicalTypeKind::Qualified || current.kind == CanonicalTypeKind::Array)) {
			leaf_type = current.child;
			continue;
		}
		break;
	}

	uint64_t extent_product = 1;
	if (table.node(shapeAfterTopCvAndReference(table, object_type)).kind == CanonicalTypeKind::Array) {
		const CanonicalArrayExtents extents = requireCanonicalArrayExtents(table, object_type);
		for (const size_t extent : extents.view()) {
			if (extent == 0) {
				throw InternalError("new-expression fact: array alias extent is not a constant");
			}
			if (extent_product > std::numeric_limits<uint32_t>::max() / extent) {
				throw InternalError("new-expression fact: array alias extent is not representable");
			}
			extent_product *= extent;
		}
	}

	std::optional<size_t> leaf_bytes = tryGetCanonicalObjectSizeBytes(table, leaf_type);
	if (!leaf_bytes.has_value()) {
		// A class-template specialization has no canonical Record entity, so the
		// canonical size query cannot read its layout. The instantiated class's
		// TypeInfo is the layout authority for that shape; use the shared
		// alias-resolving size query on the new-type-id. This is a size-only
		// bridge: array extents still come from the canonical spine above.
		const TypeSpecifierNode& syntax = new_expression.type_node().as<TypeSpecifierNode>();
		if (!syntax.has_ordered_declarator()) {
			const int syntax_size_bits = queryConcreteAliasResolvedTypeSizeBits(syntax).size_bits;
			if (syntax_size_bits > 0) {
				leaf_bytes = static_cast<size_t>(syntax_size_bits) / 8;
			}
		}
	}
	if (!leaf_bytes.has_value() || *leaf_bytes == 0 || *leaf_bytes > std::numeric_limits<uint32_t>::max() / 8) {
		throw InternalError("new-expression fact: leaf object size is not representable");
	}
	const uint32_t leaf_size_bits = static_cast<uint32_t>(*leaf_bytes) * 8;
	if (leaf_size_bits > static_cast<uint32_t>(std::numeric_limits<int>::max()) / static_cast<uint32_t>(extent_product)) {
		throw InternalError("new-expression fact: allocated object size is not representable");
	}

	SemanticNewExpressionFact fact;
	fact.expression = id;
	fact.leaf_type_id = leaf_type;
	fact.leaf_size_bits = leaf_size_bits;
	fact.alias_extent_count = static_cast<uint32_t>(extent_product);
	if (new_expression.is_array()) {
		fact.flags = fact.flags | SemanticNewExpressionFlags::IsArray;
		if (new_expression.size_expr().has_value()) {
			ConstExpr::EvaluationContext eval_ctx(symbols_, *this);
			const ConstExpr::EvalResult bound = ConstExpr::Evaluator::evaluate(*new_expression.size_expr(), eval_ctx);
			if (bound.success() && bound.as_int() > 0) {
				const uint64_t outer_bound = static_cast<uint64_t>(bound.as_int());
				if (outer_bound <= std::numeric_limits<uint32_t>::max() / extent_product) {
					fact.total_leaf_count = static_cast<uint32_t>(outer_bound * extent_product);
					fact.flags = fact.flags | SemanticNewExpressionFlags::HasConstantLeafCount;
				}
			}
		}
	} else if (extent_product > 1) {
		fact.total_leaf_count = static_cast<uint32_t>(extent_product);
		fact.flags = fact.flags | SemanticNewExpressionFlags::HasConstantLeafCount;
	}
	facts.publish(fact);
}

const SemanticNewExpressionInitializerFact* SemanticAnalysis::getPublishedNewExpressionInitializerFacts(const ExpressionNode& node) const {
	const auto slot = getSlotBySyntaxHandle(&node);
	if (slot.has_value() && slot->expression_result_id) {
		return requireFrontendContext().newExpressionInitializerFacts().find(slot->expression_result_id);
	}
	return nullptr;
}

void SemanticAnalysis::publishNewExpressionInitializerFacts(const ExpressionNode& node, const NewExpressionNode& new_expression,
	const SemanticContext& ctx) {
	// Unevaluated operands never reach lowering, so they must neither publish a
	// plan nor run initializer diagnostics such as the constant-bound check.
	if (hasFlag(ctx.flags, SemanticContextFlags::UnevaluatedOperand)) {
		return;
	}
	const auto slot = getSlotBySyntaxHandle(&node);
	if (!slot.has_value() || !slot->expression_result_id) {
		throw InternalError("new-expression initializer plan: expression has no published ExprId");
	}
	const ExprId id = slot->expression_result_id;
	FrontendContext& context = requireFrontendContext();
	const SemanticNewExpressionFact* allocation = context.newExpressionFacts().find(id);
	if (allocation == nullptr) {
		throw InternalError("new-expression initializer plan: no published allocation fact");
	}
	auto& plans = context.newExpressionInitializerFacts();
	const bool has_initializers = !new_expression.constructor_args().empty() || new_expression.has_value_init() || new_expression.is_brace_init();
	if (!has_initializers) {
		// A re-normalization can drop the initializers; a stale plan must not
		// survive on a slot whose allocation fact is still published.
		plans.erase(id);
		return;
	}

	if (!new_expression.type_node().has_value() || !new_expression.type_node().is<TypeSpecifierNode>()) {
		throw InternalError("new-expression initializer plan: type node is not a type specifier");
	}
	const TypeSpecifierNode& type_spec = new_expression.type_node().as<TypeSpecifierNode>();
	const Token type_token = type_spec.token();
	const TypeInfo* allocated_info = tryGetTypeInfo(type_spec.type_index());
	const StructTypeInfo* struct_info = allocated_info != nullptr ? allocated_info->getStructInfo() : nullptr;

	const bool is_array = allocation->isArray();
	const uint64_t total_leaves = is_array ? static_cast<uint64_t>(allocation->total_leaf_count) : 1;
	const uint64_t alias_extent = is_array ? static_cast<uint64_t>(allocation->alias_extent_count) : 1;
	const bool is_alias = is_array && alias_extent > 1;
	const bool leaf_bound_known = !is_array || allocation->hasConstantLeafCount();
	// An alias initializer needs the constant leaf bound so every store can be
	// checked; lowering rejects the same source form before emitting unchecked
	// stores. Keep the diagnostic identical in this publication-only slice.
	if (is_alias && !new_expression.constructor_args().empty() && !leaf_bound_known) {
		throw CompileError("Brace-initialized array alias in new-expression requires a constant array size to bound initializer stores");
	}

	std::vector<SemanticNewExpressionInitializerLeaf> planned_leaves;
	std::vector<const ASTNode*> argument_handles;
	std::vector<const ASTNode*> clause_arguments;
	// Argument handles are appended once, after all leaves are planned. Anchor
	// each leaf's start at the arena's current end so a refreshed plan never
	// aliases an earlier publication's handle run.
	const uint32_t argument_base = static_cast<uint32_t>(context.newExpressionInitializerArguments().size());
	planned_leaves.reserve(static_cast<size_t>(std::min<uint64_t>(total_leaves, 64)));
	argument_handles.reserve(8);
	clause_arguments.reserve(8);

	// Reuse sema's published same-type winner first, then the authoritative
	// overload resolution with canonical argument conversions. This is the same
	// machinery sema uses for ordinary initializer lists, never the codegen
	// constructor resolver. A missing winner stays unresolved: lowering still
	// owns diagnostics and emission in this slice.
	auto resolveLeafConstructor = [&](std::span<const ASTNode* const> arguments) -> const ConstructorDeclarationNode* {
		if (arguments.size() == 1 && arguments.front()->is<ExpressionNode>()) {
			if (const ConstructorDeclarationNode* published = getPublishedInitializerConstructor(*arguments.front())) {
				return published;
			}
		}
		std::vector<TypeSpecifierNode> argument_types;
		argument_types.reserve(arguments.size());
		for (const ASTNode* argument : arguments) {
			auto argument_type = buildOverloadResolutionArgType(*argument, nullptr);
			if (!argument_type.has_value()) {
				return nullptr;
			}
			argument_types.push_back(std::move(*argument_type));
		}
		const ConstructorOverloadResolutionResult resolution = resolve_constructor_overload_using_conversion(
			*struct_info, argument_types, ConstructorCandidates::ExcludeImplicitCopyMove, arguments,
			[this](const TypeSpecifierNode& argument, const TypeSpecifierNode& parameter, const ASTNode* node) {
				return buildCallArgumentConversion(argument, parameter, node);
			});
		return resolution.is_ambiguous ? nullptr : resolution.selected_overload;
	};

	auto addLeaf = [&](uint32_t leaf_index, std::span<const ASTNode* const> arguments, const Token& token) {
		SemanticNewExpressionInitializerLeaf leaf;
		leaf.leaf_index = leaf_index;
		leaf.source_location = SourceLocation::fromToken(token);
		leaf.flags = SemanticNewExpressionInitializerFlags::ValueInitialized;
		if (!arguments.empty()) {
			leaf.flags = SemanticNewExpressionInitializerFlags::HasExplicitArguments;
			leaf.argument_start = argument_base + static_cast<uint32_t>(argument_handles.size());
			for (const ASTNode* argument : arguments) {
				argument_handles.push_back(argument);
			}
			leaf.argument_count = static_cast<uint32_t>(arguments.size());
			if (struct_info != nullptr) {
				leaf.constructor = resolveLeafConstructor(arguments);
				if (leaf.constructor != nullptr) {
					leaf.flags = leaf.flags | SemanticNewExpressionInitializerFlags::UsesConstructor;
				}
			}
		}
		planned_leaves.push_back(leaf);
	};

	auto argumentsForClause = [&](const ASTNode& clause) -> std::span<const ASTNode* const> {
		clause_arguments.clear();
		if (clause.is<InitializerListNode>()) {
			for (const ASTNode& nested : clause.as<InitializerListNode>().initializers()) {
				clause_arguments.push_back(&nested);
			}
		} else {
			clause_arguments.push_back(&clause);
		}
		return std::span<const ASTNode* const>(clause_arguments);
	};

	const auto throwTooMany = [&](const ASTNode& clause, std::string_view message) {
		const Token token = newInitializerClauseToken(clause).value_or(type_token);
		throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::TooManyInitializers, DiagnosticSeverity::Error,
			SourceLocation::fromToken(token), message, {});
	};
	const auto checkLeafIndex = [&](uint64_t leaf_index, uint64_t offset, const ASTNode& clause) {
		if (leaf_bound_known && (leaf_index >= total_leaves || offset >= total_leaves - leaf_index)) {
			throwTooMany(clause, is_alias ? "Too many initializers for array alias" : "Too many initializers for array");
		}
	};

	uint64_t leaf_cursor = 0;
	const auto& array_inits = new_expression.constructor_args();
	if (!is_array) {
		// One object: every clause is an argument to that object's constructor.
		std::vector<const ASTNode*> object_arguments;
		object_arguments.reserve(array_inits.size());
		for (const ASTNode& argument : array_inits) {
			object_arguments.push_back(&argument);
		}
		addLeaf(0, std::span<const ASTNode* const>(object_arguments), type_token);
		leaf_cursor = 1;
	} else if (is_alias) {
		// [dcl.init.aggr] brace elision, mirroring the lowering mapping: a braced
		// clause covers one alias element, unbraced clauses fill successive
		// leaves, and leaves no clause covers are value-initialized.
		size_t clause_index = 0;
		bool elision_active = false;
		while (clause_index < array_inits.size()) {
			const ASTNode& clause = array_inits[clause_index];
			const Token clause_token = newInitializerClauseToken(clause).value_or(type_token);
			if (!elision_active && clause.is<InitializerListNode>()) {
				const std::span<const ASTNode> nested = clause.as<InitializerListNode>().initializers();
				if (static_cast<uint64_t>(nested.size()) > alias_extent) {
					throwTooMany(nested[static_cast<size_t>(alias_extent)], "Too many initializers for array alias element");
				}
				for (size_t j = 0; j < nested.size(); ++j) {
					checkLeafIndex(leaf_cursor, j, nested[j]);
					const Token leaf_token = newInitializerClauseToken(nested[j]).value_or(clause_token);
					addLeaf(static_cast<uint32_t>(leaf_cursor + j), argumentsForClause(nested[j]), leaf_token);
				}
				for (uint64_t j = nested.size(); j < alias_extent; ++j) {
					checkLeafIndex(leaf_cursor, j, clause);
					addLeaf(static_cast<uint32_t>(leaf_cursor + j), std::span<const ASTNode* const>(), clause_token);
				}
				leaf_cursor += alias_extent;
				++clause_index;
				elision_active = false;
				continue;
			}
			checkLeafIndex(leaf_cursor, 0, clause);
			addLeaf(static_cast<uint32_t>(leaf_cursor), argumentsForClause(clause), clause_token);
			++leaf_cursor;
			++clause_index;
			elision_active = (leaf_cursor % alias_extent) != 0;
		}
	} else {
		for (size_t i = 0; i < array_inits.size(); ++i) {
			const ASTNode& clause = array_inits[i];
			checkLeafIndex(i, 0, clause);
			const Token clause_token = newInitializerClauseToken(clause).value_or(type_token);
			addLeaf(static_cast<uint32_t>(i), argumentsForClause(clause), clause_token);
		}
		leaf_cursor = array_inits.size();
	}

	// Trailing omitted leaves are value-initialized. Keep them as a header range
	// rather than one record per leaf so a large bound cannot inflate the arena;
	// lowering emits the same run as a default-constructor loop.
	const bool has_trailing_value_init = is_array && leaf_bound_known && leaf_cursor < total_leaves;
	const uint32_t value_initialized_from = static_cast<uint32_t>(leaf_cursor);

	auto& leaves = context.newExpressionInitializerLeaves();
	const SemanticNewExpressionInitializerFact* prior = plans.find(id);
	uint32_t leaf_start = 0;
	if (prior != nullptr && planned_leaves.size() <= prior->leaf_count &&
		static_cast<size_t>(prior->leaf_start) + planned_leaves.size() <= leaves.size()) {
		// setSlot deliberately preserves the ExprId, so a re-normalization
		// refreshes the existing leaf range instead of minting a new key.
		leaf_start = prior->leaf_start;
		for (size_t i = 0; i < planned_leaves.size(); ++i) {
			leaves[leaf_start + i] = planned_leaves[i];
		}
	} else {
		leaf_start = static_cast<uint32_t>(leaves.size());
		for (const SemanticNewExpressionInitializerLeaf& leaf : planned_leaves) {
			leaves.push_back(leaf);
		}
	}
	for (const ASTNode* argument : argument_handles) {
		context.newExpressionInitializerArguments().push_back(argument);
	}

	SemanticNewExpressionInitializerFact plan;
	plan.expression = id;
	plan.leaf_start = leaf_start;
	plan.leaf_count = static_cast<uint32_t>(planned_leaves.size());
	plan.total_leaf_count = static_cast<uint32_t>(total_leaves);
	plan.value_initialized_from = value_initialized_from;
	if (is_array) {
		plan.flags = plan.flags | SemanticNewExpressionInitializerPlanFlags::IsArray;
	}
	if (has_trailing_value_init) {
		plan.flags = plan.flags | SemanticNewExpressionInitializerPlanFlags::HasTrailingValueInit;
	}
	plans.publish(plan);
}

// --- Binary operand conversion annotation ---

void SemanticAnalysis::tryAnnotateBinaryOperandConversions(const BinaryOperatorNode& bin_op,
														   CanonicalTypeId lhs_type_id, CanonicalTypeId rhs_type_id) {
	if (!lhs_type_id)
		lhs_type_id = inferExpressionType(bin_op.get_lhs());
	if (!rhs_type_id)
		rhs_type_id = inferExpressionType(bin_op.get_rhs());
	if (!lhs_type_id || !rhs_type_id)
		return;

	const CanonicalTypeDesc& lhs_desc = type_context_.get(lhs_type_id);
	const CanonicalTypeDesc& rhs_desc = type_context_.get(rhs_type_id);

	// Only handle plain primitive types and enum sources (no pointers, no arrays, no structs)
	if (!lhs_desc.pointer_levels.empty() || !rhs_desc.pointer_levels.empty())
		return;
	if (!lhs_desc.array_dimensions.empty() || !rhs_desc.array_dimensions.empty())
		return;
	if (lhs_desc.category() == TypeCategory::Struct || rhs_desc.category() == TypeCategory::Struct)
		return;
	if (lhs_desc.category() == TypeCategory::Invalid || rhs_desc.category() == TypeCategory::Invalid)
		return;
	if (isPlaceholderAutoType(lhs_desc.category()) || isPlaceholderAutoType(rhs_desc.category()))
		return;

	// Resolve enum operands to their underlying type for get_common_type,
	// which only handles primitive integer/floating-point types.
	const TypeCategory lhs_cat = resolveEnumUnderlyingTypeCategory(lhs_desc.type_index);
	const TypeCategory rhs_cat = resolveEnumUnderlyingTypeCategory(rhs_desc.type_index);

	const TypeCategory common_cat = get_common_type(lhs_cat, rhs_cat);
	if (common_cat == TypeCategory::Invalid)
		return;

	// Intern the common type
	CanonicalTypeDesc common_desc;
	common_desc.type_index = nativeTypeIndex(common_cat);
	const CanonicalTypeId common_type_id = type_context_.intern(common_desc);
	const std::string_view op = bin_op.op();
	const bool is_comparison =
		op == "==" || op == "!=" || op == "<" || op == ">" || op == "<=" || op == ">=";
	const bool lhs_scoped = isScopedEnum(lhs_desc);
	const bool rhs_scoped = isScopedEnum(rhs_desc);
	const bool is_same_scoped_enum_comparison =
		is_comparison &&
		lhs_scoped &&
		rhs_scoped &&
		lhs_desc.type_index == rhs_desc.type_index;
	auto tryAnnotateScopedEnumComparisonConversion =
		[&](const ASTNode& expr_node, CanonicalTypeId source_type_id) -> bool {
		if (!expr_node.is<ExpressionNode>()) {
			return false;
		}
		const ConversionPlan plan = buildConversionPlan(TypeCategory::Enum, common_cat);
		if (!plan.is_valid || plan.rank == ConversionRank::UserDefined) {
			return false;
		}
		ImplicitCastInfo cast_info;
		cast_info.source_type_id = source_type_id;
		cast_info.target_type_id = common_type_id;
		cast_info.cast_kind = plan.kind;
		cast_info.value_category_after = ValueCategory::PRValue;
		const CastInfoIndex idx = allocateCastInfo(cast_info);
		SemanticSlot slot;
		slot.type_id = common_type_id;
		slot.cast_info_index = idx;
		slot.value_category = ValueCategory::PRValue;
		setSlot(expr_node, slot);
		stats_.slots_filled++;
		return true;
	};
	if (is_same_scoped_enum_comparison) {
		tryAnnotateScopedEnumComparisonConversion(bin_op.get_lhs(), lhs_type_id);
		tryAnnotateScopedEnumComparisonConversion(bin_op.get_rhs(), rhs_type_id);
		return;
	}

	tryAnnotateConversionByTypeId(bin_op.get_lhs(), common_type_id, lhs_type_id);
	tryAnnotateConversionByTypeId(bin_op.get_rhs(), common_type_id, rhs_type_id);
}

// --- Shift operand independent promotion annotation ---
// C++20 [expr.shift]: The operands shall be of integral or unscoped enumeration type
// and integral promotions are performed.  The type of the result is that of the
// promoted left operand.  Unlike usual arithmetic conversions, each operand is
// promoted independently — there is no shared "common type".

void SemanticAnalysis::tryAnnotateShiftOperandPromotions(const BinaryOperatorNode& bin_op,
														 CanonicalTypeId lhs_type_id, CanonicalTypeId rhs_type_id) {
	if (!lhs_type_id)
		lhs_type_id = inferExpressionType(bin_op.get_lhs());
	if (!rhs_type_id)
		rhs_type_id = inferExpressionType(bin_op.get_rhs());
	if (!lhs_type_id || !rhs_type_id)
		return;

	const CanonicalTypeDesc& lhs_desc = type_context_.get(lhs_type_id);
	const CanonicalTypeDesc& rhs_desc = type_context_.get(rhs_type_id);

	// Only handle plain primitive integral types and enum sources (no pointers, arrays, structs, floats)
	if (!lhs_desc.pointer_levels.empty() || !rhs_desc.pointer_levels.empty())
		return;
	if (!lhs_desc.array_dimensions.empty() || !rhs_desc.array_dimensions.empty())
		return;
	if (lhs_desc.category() == TypeCategory::Struct || rhs_desc.category() == TypeCategory::Struct)
		return;
	if (lhs_desc.category() == TypeCategory::Invalid || rhs_desc.category() == TypeCategory::Invalid)
		return;
	if (isPlaceholderAutoType(lhs_desc.category()) || isPlaceholderAutoType(rhs_desc.category()))
		return;

	// Resolve enum operands to their underlying type for promote_integer_type,
	// which only handles primitive integer types.
	const TypeCategory lhs_cat = resolveEnumUnderlyingTypeCategory(lhs_desc.type_index);
	const TypeCategory rhs_cat = resolveEnumUnderlyingTypeCategory(rhs_desc.type_index);

	// Shift is only defined for integral operands
	if (isFloatingPointType(lhs_cat) || isFloatingPointType(rhs_cat))
		return;

	// Independent integral promotion for each operand
	const TypeCategory promoted_lhs = promote_integer_type(lhs_cat);
	const TypeCategory promoted_rhs = promote_integer_type(rhs_cat);

	if (promoted_lhs != lhs_cat) {
		CanonicalTypeDesc promoted_desc;
		promoted_desc.type_index = nativeTypeIndex(promoted_lhs);
		tryAnnotateConversionByTypeId(bin_op.get_lhs(), type_context_.intern(promoted_desc), lhs_type_id);
	}
	if (promoted_rhs != rhs_cat) {
		CanonicalTypeDesc promoted_desc;
		promoted_desc.type_index = nativeTypeIndex(promoted_rhs);
		tryAnnotateConversionByTypeId(bin_op.get_rhs(), type_context_.intern(promoted_desc), rhs_type_id);
	}
}

// --- Unary operand integral promotion annotation ---
// C++20 [expr.unary.op]: The operand of unary +, -, and ~ shall have arithmetic or
// unscoped enumeration type and the result is the value of its operand promoted.
// Integral promotions are performed (bool/char/short -> int).

void SemanticAnalysis::tryAnnotateUnaryOperandPromotion(const UnaryOperatorNode& unary_op) {
	const CanonicalTypeId operand_type_id = inferExpressionType(unary_op.get_operand());
	if (!operand_type_id)
		return;

	const CanonicalTypeDesc& operand_desc = type_context_.get(operand_type_id);

	// Only handle plain primitive types and enum sources (no pointers, arrays, structs)
	if (!operand_desc.pointer_levels.empty())
		return;
	if (!operand_desc.array_dimensions.empty())
		return;
	if (operand_desc.category() == TypeCategory::Struct || operand_desc.category() == TypeCategory::Invalid)
		return;
	if (isPlaceholderAutoType(operand_desc.category()))
		return;

	// Resolve enum operands to their underlying type for promote_integer_type
	const TypeCategory operand_cat = resolveEnumUnderlyingTypeCategory(operand_desc.type_index);

	// Unary +, -, ~ are only defined for arithmetic types
	// C++20 [expr.unary.op]/10: ~ requires integral or unscoped enumeration type.
	if (unary_op.op() == "~" && isFloatingPointType(operand_cat)) {
		throw makeStructuredCompileError(
			context_.diagnostics(),
			DiagnosticId::BitwiseNotRequiresIntegral,
			DiagnosticSeverity::Error,
			SourceLocation::fromToken(unary_op.get_token()),
			"operand of '~' must have integral or unscoped enumeration type",
			{});
	}
	if (isFloatingPointType(operand_cat))
		return; // float/double: no promotion needed

	const TypeCategory promoted_cat = promote_integer_type(operand_cat);
	if (promoted_cat != operand_cat) {
		CanonicalTypeDesc promoted_desc;
		promoted_desc.type_index = nativeTypeIndex(promoted_cat);
		tryAnnotateConversionByTypeId(unary_op.get_operand(), type_context_.intern(promoted_desc), operand_type_id);
	}
}

// --- Contextual bool annotation ---
// C++20 [conv.bool]: A prvalue of arithmetic, unscoped enumeration, pointer, or
// pointer-to-member type can be converted to a prvalue of type bool.
// Used for: if/while/for/do-while conditions, ternary condition, && / || operands.

void SemanticAnalysis::tryAnnotateContextualBool(const ASTNode& expr_node) {
	if (!expr_node.is<ExpressionNode>())
		return;
	const CanonicalTypeId expr_type_id = inferExpressionType(expr_node);
	// First try the standard primitive conversion path (handles int/float/char -> bool).
	if (tryAnnotateConversionByTypeId(expr_node, bool_type_id_, expr_type_id))
		return;

	// Handle enum/pointer -> bool (C++20 [conv.bool]/1): contextual conversion
	// to bool applies to enums and pointers. Zero/null -> false, non-zero -> true.
	// The backend TEST instruction already handles this correctly; the annotation
	// records the semantic intent for future codegen migration.
	if (!expr_type_id)
		return;
	const CanonicalTypeDesc& from_desc = type_context_.get(expr_type_id);
	const bool is_enum = (from_desc.category() == TypeCategory::Enum);
	const bool is_pointer = !from_desc.pointer_levels.empty() ||
		isMemberObjectPointerType(expr_type_id) ||
		isMemberFunctionPointerType(expr_type_id);
	if (!is_enum && !is_pointer)
		return;

	ImplicitCastInfo cast_info;
	cast_info.source_type_id = expr_type_id;
	cast_info.target_type_id = bool_type_id_;
	cast_info.cast_kind = is_pointer
							  ? StandardConversionKind::PointerConversion
							  : StandardConversionKind::BooleanConversion;
	cast_info.value_category_after = ValueCategory::PRValue;

	const CastInfoIndex idx = allocateCastInfo(cast_info);

	SemanticSlot slot;
	slot.type_id = bool_type_id_;
	slot.cast_info_index = idx;
	slot.value_category = ValueCategory::PRValue;

	setSlot(expr_node, slot);
	stats_.slots_filled++;
}

// Helper: collect operator candidates of op_kind from current_struct and all reachable
// base classes. The shared walk visits each struct once in declaration pre-order, so
// diamond bases contribute candidates only once and base order is preserved.
template <typename CandidateContainer>
static void collectOperatorCandidatesRecursive(
	const StructTypeInfo* current_struct,
	OverloadableOperator op_kind,
	CandidateContainer& candidates) {
	const StructWalkOptions options{
		StructWalkFlags::SkipInvalidChildren | StructWalkFlags::FollowDeferredBases,
		StructWalkOrder::DeclarationPreOrder};
	walkStructSubobjects(current_struct, options, [&](const StructTypeInfo& current, StructWalkQueue&) {
		for (const auto& member_func : current.member_functions) {
			if (member_func.operator_kind != op_kind)
				continue;
			if (!member_func.function_decl.is<FunctionDeclarationNode>())
				continue;
			candidates.push_back(member_func.function_decl);
		}
		return StructWalkAction::Continue;
	});
}

// Operator templates are stored as TemplateFunctionDeclarationNode and therefore
// never appear in collectOperatorCandidatesRecursive's concrete candidate set.
// Detect them separately so subscript resolution can use the same instantiation
// path that makes operator() member templates callable.
static bool structHasOperatorTemplate(const StructTypeInfo* current_struct, OverloadableOperator op_kind) {
	const StructWalkOptions options{
		StructWalkFlags::SkipInvalidChildren | StructWalkFlags::FollowDeferredBases,
		StructWalkOrder::DeclarationPreOrder};
	bool found = false;
	walkStructSubobjects(current_struct, options, [&](const StructTypeInfo& current, StructWalkQueue&) {
		for (const auto& member_func : current.member_functions) {
			if (member_func.operator_kind != op_kind)
				continue;
			if (!member_func.function_decl.is<TemplateFunctionDeclarationNode>())
				continue;
			found = true;
			return StructWalkAction::Stop;
		}
		return StructWalkAction::Continue;
	});
	return found;
}

// An instantiated operator template still needs a semantic member-function record
// so binary-operator call binding can use the member call path. The instantiated
// function owns its body and mangled name; only this thin record is synthesized.
static const StructMemberFunction* registerInstantiatedOperatorTemplateOverload(
	TypeIndex owner_type_index, OverloadableOperator op_kind, const ASTNode& instantiated, AccessSpecifier access) {
	const FunctionDeclarationNode* function = get_function_decl_node(instantiated);
	if (function == nullptr)
		return nullptr;
	TypeInfo* owner_info = tryGetTypeInfoMut(owner_type_index.withCategory(TypeCategory::Struct));
	if (owner_info == nullptr)
		return nullptr;
	StructTypeInfo* owner_struct = owner_info->getStructInfo();
	if (owner_struct == nullptr)
		return nullptr;
	for (const StructMemberFunction& member : owner_struct->member_functions) {
		if (member.operator_kind == op_kind && get_function_decl_node(member.function_decl) == function)
			return &member;
	}
	journalLegacyStructTypeInfoMemberFunctionsMutation(*owner_struct);
	StructMemberFunction& member = owner_struct->member_functions.emplace_back(
		function->decl_node().identifier_token().handle(), instantiated, access, false, false, op_kind);
	member.cv_qualifier = static_cast<CVQualifier>(static_cast<uint8_t>(function->is_const_member_function() ? CVQualifier::Const : CVQualifier::None) |
		static_cast<uint8_t>(function->is_volatile_member_function() ? CVQualifier::Volatile : CVQualifier::None));
	member.ref_qualifier = function->function_reference_qualifier();
	member.is_noexcept = function->is_noexcept();
	return &member;
}

struct OperatorTemplateOwnerCandidate {
	StringHandle struct_name;
	StringHandle owner_name;
	TypeIndex owner_type_index;
	AccessSpecifier access = AccessSpecifier::Public;
	std::optional<ASTNode> direct_instantiation;
};

OperatorOverloadResult SemanticAnalysis::tryResolveBinaryOperatorTemplateOverload(
	BinaryOperatorNode& bin_op, OverloadableOperator op_kind, const CanonicalTypeDesc& lhs_desc,
	const TypeSpecifierNode& rhs_type_spec) {
	const TypeInfo* const left_type_info = tryGetTypeInfo(lhs_desc.type_index);
	const StructTypeInfo* const left_struct_info = left_type_info != nullptr ? left_type_info->getStructInfo() : nullptr;
	if (left_struct_info == nullptr || !structHasOperatorTemplate(left_struct_info, op_kind))
		return OperatorOverloadResult::no_overload();

	const std::string_view op_name = StringBuilder().append("operator").append(bin_op.op()).commit();
	const std::span<const TypeSpecifierNode> template_arg_types(&rhs_type_spec, 1);
	const std::optional<TypeSpecifierNode> receiver_arg_type = getOverloadResolutionArgType(bin_op.get_lhs());
	const bool receiver_is_const = receiver_arg_type.has_value() && receiver_arg_type->is_const();
	const std::optional<ValueCategory> receiver_category = inferExpressionValueCategory(bin_op.get_lhs());
	FrontendContext* const context = frontendContext();
	const bool use_scratch_probe = context != nullptr && isParserAttached();
	std::vector<OperatorTemplateOwnerCandidate> matches;
	bool template_ambiguous = false;
	bool const_receiver_mismatch = false;
	auto probe_candidates = [&](bool capture_instantiation) {
		visitStructHierarchyDepthFirst(left_struct_info, [&](const StructTypeInfo& current) {
			bool has_local_template = false;
			AccessSpecifier local_access = AccessSpecifier::Public;
			for (const StructMemberFunction& member : current.member_functions) {
				if (member.operator_kind == op_kind && member.function_decl.is<TemplateFunctionDeclarationNode>()) {
					has_local_template = true;
					local_access = member.access;
					break;
				}
			}
			if (!has_local_template) {
				return true;
			}
			bool owner_ambiguous = false;
			const std::optional<ASTNode> instantiated = parser_->try_instantiate_member_function_template(
				StringTable::getStringView(current.name), op_name, template_arg_types, receiver_category, &owner_ambiguous);
			if (owner_ambiguous) {
				template_ambiguous = true;
				return false;
			}
			if (!instantiated.has_value() || !instantiated->is<FunctionDeclarationNode>()) {
				return false;
			}
			const FunctionDeclarationNode& function = instantiated->as<FunctionDeclarationNode>();
			if (receiver_is_const && !function.is_const_member_function()) {
				const_receiver_mismatch = true;
				return false;
			}
			StringHandle owner_name = StringTable::getOrInternStringHandle(function.parent_struct_name());
			if (!owner_name.isValid()) {
				owner_name = current.name;
			}
			TypeIndex owner_type_index = current.own_type_index_.value_or(TypeIndex{});
			if (!owner_type_index.is_valid()) {
				if (const TypeInfo* owner_info = findTypeByName(owner_name)) {
					owner_type_index = owner_info->registeredTypeIndex().withCategory(TypeCategory::Struct);
				}
			}
			if (owner_type_index.is_valid()) {
				OperatorTemplateOwnerCandidate candidate{current.name, owner_name, owner_type_index, local_access, std::nullopt};
				if (capture_instantiation) {
					candidate.direct_instantiation = *instantiated;
				}
				matches.push_back(std::move(candidate));
			}
			return false;
		});
	};
	if (use_scratch_probe) {
		Parser::ScopedParserCheckpointDeferral checkpoint_deferral(parser());
		FrontendScratchTransaction transaction = context->beginScratchTransaction();
		Parser::ScopedParserCheckpointSuppression checkpoint_suppression(parser());
		probe_candidates(true);
		const bool selected = !template_ambiguous && matches.size() == 1;
		const StructMemberFunction* selected_member = nullptr;
		if (selected && matches.front().direct_instantiation.has_value() && matches.front().direct_instantiation->is<FunctionDeclarationNode>()) {
			selected_member = registerInstantiatedOperatorTemplateOverload(
				matches.front().owner_type_index, op_kind, *matches.front().direct_instantiation, matches.front().access);
		}
		checkpoint_suppression.suppress();
		if (selected && selected_member != nullptr) {
			transaction.commit();
			return OperatorOverloadResult(selected_member, TypeId{}, matches.front().owner_type_index);
		}
		transaction.rollback();
		if (selected && selected_member == nullptr) {
			matches.clear();
		}
	} else {
		probe_candidates(true);
	}
	if (template_ambiguous || matches.size() > 1) {
		return OperatorOverloadResult::ambiguous();
	}
	if (matches.empty() && const_receiver_mismatch) {
		StringBuilder message_builder;
		message_builder.append("member template operator").append(bin_op.op()).append(" cannot be called through a const receiver");
		const std::string_view message = message_builder.commit();
		throw makeStructuredCompileError(
			context_.diagnostics(), DiagnosticId::NonConstCallThroughConstReceiver, DiagnosticSeverity::Error,
			SourceLocation::fromToken(bin_op.get_token()), message, {});
	}
	if (matches.empty()) {
		return OperatorOverloadResult::no_overload();
	}
	const OperatorTemplateOwnerCandidate& match = matches.front();
	if (!match.direct_instantiation.has_value() || !match.direct_instantiation->is<FunctionDeclarationNode>()) {
		return OperatorOverloadResult::no_overload();
	}
	const StructMemberFunction* member = registerInstantiatedOperatorTemplateOverload(match.owner_type_index, op_kind, *match.direct_instantiation, match.access);
	if (member == nullptr) {
		return OperatorOverloadResult::no_overload();
	}
	return OperatorOverloadResult(member, TypeId{}, match.owner_type_index);
}

// --- Callable operator() resolution ---

void SemanticAnalysis::tryResolveCallableOperatorImpl(const CallInfo& call_info, const void* call_key) {
	analyzed_op_call_queries_.insert(call_key);
	journalPointerCacheWrite(call_key);
	const bool normalized_call =
		call_key != nullptr &&
		normalized_ast_nodes_.count(call_key) > 0;

	if (call_info.has_receiver)
		return;

	const DeclarationNode& callee_decl = requireCallDeclaration(call_info, "tryResolveCallableOperatorImpl");
	const StringHandle callee_name = callee_decl.identifier_token().handle();
	if (!callee_name.isValid())
		return;

	const CanonicalTypeId callee_type_id = lookupLocalType(callee_name);
	if (!callee_type_id)
		return;

	const CanonicalTypeDesc& callee_desc = type_context_.get(callee_type_id);
	if (callee_desc.category() != TypeCategory::Struct &&
		callee_desc.category() != TypeCategory::UserDefined)
		return;
	const StructTypeInfo* struct_info = tryResolveLocalCallableStructInfo(callee_name);
	if (!struct_info)
		return;

	const ChunkedVector<ASTNode>& arguments = *call_info.arguments;
	const size_t arg_count = arguments.size();
	OverloadResolutionCandidateVector candidates;
	collectOperatorCandidatesRecursive(struct_info, OverloadableOperator::Call, candidates);
	if (candidates.empty())
		return;

	const bool receiver_is_const =
		(static_cast<uint8_t>(callee_desc.base_cv) &
		 static_cast<uint8_t>(CVQualifier::Const)) != 0;
	OverloadResolutionCandidateVector preferred_candidates;
	OverloadResolutionCandidateVector compatible_candidates;
	partitionMemberOverloadsByReceiverConstness(
		candidates,
		receiver_is_const,
		preferred_candidates,
		compatible_candidates);

	const FunctionDeclarationNode* best_match = nullptr;
	bool explicitly_ambiguous = false;

	OverloadResolutionArgTypeVector arg_types;
	const bool arg_types_collected =
		tryCollectOverloadResolutionArgTypes(arguments, arg_types);
	if (arg_types_collected) {
		bool preferred_ambiguous = false;
		best_match = tryResolveUniqueOverloadByArgTypes(
			preferred_candidates,
			arg_types,
			&preferred_ambiguous);
		explicitly_ambiguous = preferred_ambiguous;

		if (!best_match &&
			!explicitly_ambiguous &&
			!sameOverloadSet(preferred_candidates, compatible_candidates)) {
			bool compatible_ambiguous = false;
			best_match = tryResolveUniqueOverloadByArgTypes(
				compatible_candidates,
				arg_types,
				&compatible_ambiguous);
			explicitly_ambiguous = compatible_ambiguous;
		}
	}
	if (normalized_call || explicitly_ambiguous) {
		if (!best_match) {
			return;
		}
	}

	if (!best_match && !explicitly_ambiguous) {
		OverloadResolutionCandidateVector ordered_candidates = preferred_candidates;
		appendUniqueOverloads(ordered_candidates, compatible_candidates);
		const FunctionDeclarationNode* default_argument_match = nullptr;
		bool default_argument_match_ambiguous = false;
		for (const auto& candidate_node : ordered_candidates) {
			const auto& candidate = candidate_node.as<FunctionDeclarationNode>();
			if (!candidate.is_variadic() && candidate.parameter_nodes().size() == arg_count) {
				best_match = &candidate;
				break;
			}
			if (!isFunctionCandidateViableForArgCount(candidate, arg_count))
				continue;
			if (!default_argument_match) {
				default_argument_match = &candidate;
			} else {
				default_argument_match_ambiguous = true;
			}
		}
		if (!best_match) {
			best_match = default_argument_match_ambiguous ? nullptr : default_argument_match;
		}
	}

	if (!best_match)
		return;

	op_call_table_[call_key] = best_match;
	journalPointerCacheWrite(call_key);
	stats_.op_calls_resolved++;

	FLASH_LOG_FORMAT(General, Debug,
					 "SemanticAnalysis: resolved operator() for '{}' -> {} params",
					 callee_decl.identifier_token().value(),
					 best_match->parameter_nodes().size());
}


void SemanticAnalysis::tryResolveCallableOperator(const CallExprNode& call_node) {
	tryResolveCallableOperatorImpl(CallInfo::from(call_node), &call_node);
}

void SemanticAnalysis::tryResolveUnaryDereferenceOperator(const UnaryOperatorNode& unary_node) {
	if (unary_node.op() != "*") {
		return;
	}

	const CanonicalTypeId object_type_id = inferExpressionType(unary_node.get_operand());
	if (!object_type_id) {
		op_unary_deref_table_.erase(&unary_node);
		journalPointerCacheWrite(&unary_node);
		return;
	}

	const CanonicalTypeDesc& object_desc = type_context_.get(object_type_id);
	if (object_desc.category() != TypeCategory::Struct ||
		!object_desc.pointer_levels.empty() ||
		!object_desc.array_dimensions.empty()) {
		op_unary_deref_table_.erase(&unary_node);
		journalPointerCacheWrite(&unary_node);
		return;
	}

	TypeSpecifierNode object_type = materializeTypeSpecifier(object_desc);
	const FunctionDeclarationNode* range_iterator_deref =
		getRangeIteratorDereferenceFunctionForSema(object_type, object_desc.base_cv == CVQualifier::Const);
	if (range_iterator_deref != nullptr) {
		if (const TypeInfo* receiver_type_info = tryGetTypeInfo(object_desc.type_index); receiver_type_info && receiver_type_info->isStruct()) {
			markLazyReceiverMemberOdrUsed(receiver_type_info, range_iterator_deref->parent_struct_name(), *range_iterator_deref);
		}
		ResolvedUnaryOperatorCall resolved{range_iterator_deref, true};
		op_unary_deref_table_[&unary_node] = resolved;
		journalPointerCacheWrite(&unary_node);
		stats_.op_calls_resolved++;
		return;
	}

	const std::optional<TypeSpecifierNode> operand_type = getOverloadResolutionArgType(unary_node.get_operand());
	if (!operand_type.has_value()) {
		op_unary_deref_table_.erase(&unary_node);
		journalPointerCacheWrite(&unary_node);
		return;
	}
	const OperatorOverloadResult resolution =
		findUnaryOperatorOverloadWithFreeFunction(*operand_type, OverloadableOperator::Multiply, symbols_);
	if (resolution.is_ambiguous) {
		throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::AmbiguousOperatorOverload, DiagnosticSeverity::Error,
			SourceLocation::fromToken(unary_node.get_token()), "Ambiguous overload for unary operator*", {});
	}
	if (!resolution.has_match) {
		op_unary_deref_table_.erase(&unary_node);
		journalPointerCacheWrite(&unary_node);
		return;
	}

	ResolvedUnaryOperatorCall resolved;
	resolved.is_member = !resolution.is_free_function;
	if (resolved.is_member) {
		if (resolution.member_overload == nullptr || !resolution.member_overload->function_decl.is<FunctionDeclarationNode>()) {
			throw InternalError("Selected unary operator* member lacks its function declaration");
		}
		markResolvedOperatorOverloadOdrUsed(*resolution.member_overload);
		resolved.function = &resolution.member_overload->function_decl.as<FunctionDeclarationNode>();
	} else {
		resolved.function = resolution.free_function_overload;
	}
	if (resolved.function == nullptr) {
		op_unary_deref_table_.erase(&unary_node);
		journalPointerCacheWrite(&unary_node);
		return;
	}
	op_unary_deref_table_[&unary_node] = resolved;
	journalPointerCacheWrite(&unary_node);
	stats_.op_calls_resolved++;
}

void SemanticAnalysis::tryResolveUnaryAddressOfOperator(const UnaryOperatorNode& unary_node) {
	analyzed_op_unary_address_queries_.insert(&unary_node);
	op_unary_address_table_.erase(&unary_node);
	journalPointerCacheWrite(&unary_node);
	if (unary_node.op() != "&" || unary_node.is_builtin_addressof()) {
		return;
	}

	const CanonicalTypeId operand_type_id = inferExpressionType(unary_node.get_operand());
	if (!operand_type_id) {
		return;
	}
	const CanonicalTypeDesc& operand_desc = type_context_.get(operand_type_id);
	if ((operand_desc.category() != TypeCategory::Struct &&
		 operand_desc.category() != TypeCategory::Enum) ||
		!operand_desc.pointer_levels.empty() ||
		!operand_desc.array_dimensions.empty()) {
		return;
	}

	const std::optional<TypeSpecifierNode> operand_type =
		getOverloadResolutionArgType(unary_node.get_operand());
	if (!operand_type.has_value()) {
		throw InternalError("Unary operator& resolution requires the sema-owned operand type and value category");
	}
	const OperatorOverloadResult resolution = findUnaryOperatorOverloadWithFreeFunction(
		*operand_type,
		OverloadableOperator::BitwiseAnd,
		symbols_);
	if (resolution.is_ambiguous) {
		throw makeStructuredCompileError(
			context_.diagnostics(),
			DiagnosticId::AmbiguousOperatorOverload,
			DiagnosticSeverity::Error,
			SourceLocation::fromToken(unary_node.get_token()),
			"Ambiguous overload for unary operator&",
			{});
	}
	if (!resolution.has_match) {
		return;
	}

	ResolvedUnaryOperatorCall resolved_call;
	resolved_call.is_member = !resolution.is_free_function;
	if (resolution.is_free_function) {
		resolved_call.function = resolution.free_function_overload;
	} else {
		if (resolution.member_overload == nullptr ||
			!resolution.member_overload->function_decl.is<FunctionDeclarationNode>()) {
			throw InternalError("Resolved unary operator& member is missing its function declaration");
		}
		markResolvedOperatorOverloadOdrUsed(*resolution.member_overload);
		resolved_call.function =
			&resolution.member_overload->function_decl.as<FunctionDeclarationNode>();
	}
	if (resolved_call.function == nullptr) {
		throw InternalError("Resolved unary operator& is missing its function declaration");
	}
	if (!resolved_call.is_member) {
		ChunkedVector<ASTNode> arguments;
		arguments.push_back(unary_node.get_operand());
		annotateResolvedCallArgConversions(
			&unary_node,
			arguments,
			*resolved_call.function,
			" in unary operator&");
	}
	op_unary_address_table_[&unary_node] = resolved_call;
	journalPointerCacheWrite(&unary_node);
	stats_.op_calls_resolved++;
}

void SemanticAnalysis::tryResolveSubscriptOperator(const ArraySubscriptNode& subscript_node) {
	analyzed_op_subscript_queries_.insert(&subscript_node);
	op_subscript_table_.erase(&subscript_node);
	journalPointerCacheWrite(&subscript_node);

	// Determine whether the array expression has struct type (no pointer, no array dims).
	const CanonicalTypeId object_type_id = inferExpressionType(subscript_node.left_expr());
	if (!object_type_id)
		return;

	const CanonicalTypeDesc& object_desc = type_context_.get(object_type_id);
	if (object_desc.category() != TypeCategory::Struct)
		return;
	if (!object_desc.pointer_levels.empty() || !object_desc.array_dimensions.empty())
		return;

	const TypeInfo* type_info = tryGetTypeInfo(object_desc.type_index);
	if (!type_info)
		return;

	const StructTypeInfo* struct_info = type_info->getStructInfo();
	if (!struct_info)
		return;

	// Collect all operator[] candidates from this struct and its base classes.
	OverloadResolutionCandidateVector candidates;
	collectOperatorCandidatesRecursive(struct_info, OverloadableOperator::Subscript, candidates);
	const bool has_subscript_template = structHasOperatorTemplate(struct_info, OverloadableOperator::Subscript);

	if (candidates.empty() && !has_subscript_template)
		return;

	const std::optional<TypeSpecifierNode> receiver_arg_type =
		getOverloadResolutionArgType(subscript_node.left_expr());
	const bool receiver_is_const =
		receiver_arg_type.has_value() && receiver_arg_type->is_const();
	OverloadResolutionCandidateVector preferred_candidates;
	OverloadResolutionCandidateVector compatible_candidates;
	partitionMemberOverloadsByReceiverConstness(
		candidates,
		receiver_is_const,
		preferred_candidates,
		compatible_candidates);

	// Try overload resolution with the sema-owned index argument type so
	// subscript overloads see the same lvalue/rvalue-sensitive argument view as
	// ordinary member-call resolution.
	const std::optional<TypeSpecifierNode> index_arg_type =
		getOverloadResolutionArgType(subscript_node.right_expr());
	const FunctionDeclarationNode* best_match = nullptr;
	bool best_match_materialized = false;
	bool explicitly_ambiguous = false;

	if (index_arg_type.has_value()) {
		TypeSpecifierNode arg_type = *index_arg_type;
		std::span<const TypeSpecifierNode> arg_types(&arg_type, 1);
		bool preferred_ambiguous = false;
		best_match = tryResolveUniqueOverloadByArgTypes(
			preferred_candidates,
			arg_types,
			&preferred_ambiguous);
		explicitly_ambiguous = preferred_ambiguous;

		if (!best_match &&
			!explicitly_ambiguous &&
			!sameOverloadSet(preferred_candidates, compatible_candidates)) {
			bool compatible_ambiguous = false;
			best_match = tryResolveUniqueOverloadByArgTypes(
				compatible_candidates,
				arg_types,
				&compatible_ambiguous);
			explicitly_ambiguous = compatible_ambiguous;
		}
	}

	if (!best_match && !explicitly_ambiguous && index_arg_type.has_value() && has_subscript_template) {
		// Operator templates are not part of the concrete candidate set. Probe each
		// declaring owner in a rolled-back transaction so inherited templates cannot
		// silently collapse onto one base, then commit only the single selected owner
		// together with its materialized lazy receiver target.
		TypeSpecifierNode template_arg_type = *index_arg_type;
		std::span<const TypeSpecifierNode> template_arg_types(&template_arg_type, 1);
		const std::optional<ValueCategory> receiver_category = inferExpressionValueCategory(subscript_node.array_expr());
		std::vector<StringHandle> template_owner_names;
		std::vector<const FunctionDeclarationNode*> template_functions;
		bool template_ambiguous = false;
		bool template_const_mismatch = false;
		FrontendContext* const context = frontendContext();
		if (context != nullptr && isParserAttached()) {
			Parser::ScopedParserCheckpointDeferral checkpoint_deferral(parser());
			FrontendScratchTransaction transaction = context->beginScratchTransaction();
			Parser::ScopedParserCheckpointSuppression checkpoint_suppression(parser());
			visitStructHierarchyDepthFirst(struct_info, [&](const StructTypeInfo& current) {
				bool has_local_template = false;
				for (const StructMemberFunction& member : current.member_functions) {
					if (member.operator_kind == OverloadableOperator::Subscript && member.function_decl.is<TemplateFunctionDeclarationNode>()) {
						has_local_template = true;
						break;
					}
				}
				if (!has_local_template) {
					return true;
				}
				bool owner_ambiguous = false;
				const std::optional<ASTNode> instantiated = parser().try_instantiate_member_function_template(
					StringTable::getStringView(current.name), "operator[]"sv, template_arg_types, receiver_category, &owner_ambiguous);
				if (owner_ambiguous) {
					template_ambiguous = true;
					return false;
				}
				if (!instantiated.has_value() || !instantiated->is<FunctionDeclarationNode>()) {
					return false;
				}
				const FunctionDeclarationNode& function = instantiated->as<FunctionDeclarationNode>();
				if (receiver_is_const && !function.is_const_member_function()) {
					template_const_mismatch = true;
					return false;
				}
				template_owner_names.push_back(current.name);
				template_functions.push_back(&function);
				return false;
			});
			const FunctionDeclarationNode* materialized = nullptr;
			if (!template_ambiguous && template_functions.size() == 1) {
				materialized = tryMaterializeLazyReceiverMemberTarget(template_functions.front(), subscript_node.left_expr());
				if (materialized != nullptr && receiver_is_const && !materialized->is_const_member_function()) {
					materialized = nullptr;
				}
			}
			checkpoint_suppression.suppress();
			if (materialized != nullptr) {
				transaction.commit();
				best_match = materialized;
				best_match_materialized = true;
			} else {
				transaction.rollback();
			}
		} else {
			bool owner_ambiguous = false;
			std::optional<ASTNode> instantiated = parser().try_instantiate_member_function_template(
				StringTable::getStringView(struct_info->name), "operator[]"sv, template_arg_types, receiver_category, &owner_ambiguous);
			template_ambiguous = owner_ambiguous;
			if (instantiated.has_value() && instantiated->is<FunctionDeclarationNode>()) {
				const FunctionDeclarationNode& function = instantiated->as<FunctionDeclarationNode>();
				if (receiver_is_const && !function.is_const_member_function()) {
					template_const_mismatch = true;
				} else {
					template_owner_names.push_back(struct_info->name);
					best_match = &function;
				}
			}
		}
		if (best_match == nullptr && template_const_mismatch && template_owner_names.empty() && !template_ambiguous) {
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::NonConstCallThroughConstReceiver,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(subscript_node.bracket_token()),
				"member template operator[] cannot be called through a const receiver",
				{});
		}
		if (best_match == nullptr && (template_ambiguous || template_owner_names.size() > 1)) {
			explicitly_ambiguous = true;
		}
	}

	if (!best_match && !explicitly_ambiguous) {
		// Preserve the legacy arity recovery only after receiver-const filtering
		// so `const` objects cannot silently bind non-const member subscripts.
		OverloadResolutionCandidateVector ordered_candidates = preferred_candidates;
		appendUniqueOverloads(ordered_candidates, compatible_candidates);
		for (const auto& candidate_node : ordered_candidates) {
			const auto& candidate = candidate_node.as<FunctionDeclarationNode>();
			if (candidate.parameter_nodes().size() == 1) {
				best_match = &candidate;
				break;
			}
		}
	}

	if (!best_match) {
		if (explicitly_ambiguous) {
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::AmbiguousOperatorOverload,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(subscript_node.bracket_token()),
				"Ambiguous overload for operator[]",
				{});
		}
		return;
	}

	if (!best_match_materialized) {
		if (const FunctionDeclarationNode* materialized = tryMaterializeLazyReceiverMemberTarget(best_match, subscript_node.left_expr()); materialized != nullptr) {
			best_match = materialized;
		}
	}

	op_subscript_table_[&subscript_node] = best_match;
	journalPointerCacheWrite(&subscript_node);

	FLASH_LOG_FORMAT(General, Debug,
					 "SemanticAnalysis: resolved operator[] on struct '{}' -> {} params",
					 StringTable::getStringView(type_info->name()),
					 best_match->parameter_nodes().size());
}

std::optional<CallArgReferenceBindingInfo> SemanticAnalysis::buildCallArgReferenceBinding(const ASTNode& arg,
																						  const TypeSpecifierNode& param_type,
																						  const char* context_description) {
	if (!arg.is<ExpressionNode>())
		return std::nullopt;
	if (!param_type.is_reference() && !param_type.is_rvalue_reference())
		return std::nullopt;
	TypeSpecifierNode access_target_type = param_type;
	access_target_type.set_reference_qualifier(ReferenceQualifier::None);
	access_target_type.set_cv_qualifier(CVQualifier::None);
	checkMemberFunctionAddressAccessForTarget(
		arg,
		canonicalizeType(access_target_type));

	CanonicalTypeId inferred_arg_type_id{};
	auto arg_binding_type_opt = buildOverloadResolutionArgType(arg, &inferred_arg_type_id);
	if (!arg_binding_type_opt.has_value())
		return std::nullopt;

	const TypeSpecifierNode arg_binding_type =
		normalizeArgumentTypeForNullPointerConstantConversion(
			*arg_binding_type_opt,
			param_type,
			&arg);
	const bool null_pointer_constant_to_nullptr =
		isIntegerLiteralZeroNullptrTypeOverloadConversion(&arg, param_type);
	TypeSpecifierNode param_value_type = param_type;
	param_value_type.set_reference_qualifier(ReferenceQualifier::None);
	TypeSpecifierNode arg_value_type = arg_binding_type;
	arg_value_type.set_reference_qualifier(ReferenceQualifier::None);

	const CanonicalTypeId param_type_id = canonicalizeType(param_type);
	const CanonicalTypeId param_value_type_id = canonicalizeType(param_value_type);
	const CanonicalTypeId arg_value_type_id = canonicalizeType(arg_value_type);
	if (!param_type_id || !param_value_type_id || !arg_value_type_id)
		return std::nullopt;

	diagnoseScopedEnumConversion(arg, param_value_type_id, context_description, inferred_arg_type_id);

	CallArgReferenceBindingInfo info;
	info.parameter_type_id = param_type_id;

	const bool arg_is_lvalue = arg_binding_type.is_lvalue_reference();
	const bool arg_is_xvalue = arg_binding_type.is_rvalue_reference();
	const CanonicalTypeId source_binding_type_id = canonicalizeType(arg_binding_type);
	const CanonicalTypeImport source_import = tryImportCanonicalTypeDesc(type_context_.get(source_binding_type_id));
	const CanonicalTypeImport target_import = tryImportCanonicalTypeDesc(type_context_.get(param_type_id));
	if (source_import.status == CanonicalTypeImportStatus::Supported && target_import.status == CanonicalTypeImportStatus::Supported) {
		CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
		const std::optional<ConversionPlan> binding = tryBuildCanonicalReferenceArgumentConversionPlan(
			canonical_types, source_import.type, target_import.type);
		if (binding.has_value()) {
			if (!binding->is_valid) {
				return std::nullopt;
			}
			CanonicalTypeDesc binding_parameter = type_context_.get(param_type_id);
			binding_parameter.structural_type_id = target_import.type;
			info.parameter_type_id = type_context_.intern(binding_parameter);
			const std::optional<ConversionPlan> direct = tryBuildCanonicalDirectReferenceBindingPlan(
				canonical_types, source_import.type, target_import.type);
			const CanonicalTypeKind source_kind = canonical_types.node(source_import.type).kind;
			const bool source_is_reference = source_kind == CanonicalTypeKind::LValueReference || source_kind == CanonicalTypeKind::RValueReference;
			if (direct.has_value() && direct->is_valid && source_is_reference) {
				info.flags = ConversionPlanFlags::IsValid | ConversionPlanFlags::BindsReferenceDirectly;
			} else {
				info.flags = ConversionPlanFlags::IsValid | ConversionPlanFlags::MaterializesTemporary;
				if (null_pointer_constant_to_nullptr && inferred_arg_type_id && inferred_arg_type_id != param_value_type_id) {
					info.pre_bind_cast_info_index = allocateNonUserDefinedCastInfo(
						inferred_arg_type_id, param_value_type_id, StandardConversionKind::PointerConversion);
				} else if (binding->kind != StandardConversionKind::None) {
					info.pre_bind_cast_info_index = allocateNonUserDefinedCastInfo(arg_value_type_id, param_value_type_id, binding->kind);
				}
			}
			return info;
		}
	}
	// Unsupported canonical relations still use the declaration compatibility bridge.
	const bool direct_base_subobject_binding =
		arg_value_type.runtime_pointer_depth() == 0 &&
		param_value_type.runtime_pointer_depth() == 0 &&
		arg_value_type.category() == TypeCategory::Struct &&
		param_value_type.category() == TypeCategory::Struct;
	const ConversionPlan direct_plan = buildConversionPlan(arg_binding_type, param_type);
	if (direct_plan.is_valid && (arg_is_lvalue || arg_is_xvalue) &&
		(direct_plan.kind == StandardConversionKind::None ||
		 direct_plan.kind == StandardConversionKind::DerivedToBase)) {
		info.flags = ConversionPlanFlags::IsValid | ConversionPlanFlags::BindsReferenceDirectly;
		return info;
	}

	if (arg_is_xvalue && param_type.is_reference() && param_type.is_const()) {
		const ConversionPlan xvalue_const_lref_plan = buildConversionPlan(arg_value_type, param_value_type);
		if (xvalue_const_lref_plan.is_valid &&
			xvalue_const_lref_plan.kind == StandardConversionKind::None) {
			info.flags = ConversionPlanFlags::IsValid | ConversionPlanFlags::BindsReferenceDirectly;
			return info;
		}
	}

	if (is_struct_type(arg_value_type.category()) && arg_value_type.runtime_pointer_depth() == 0) {
		const ValueCategory value_category = inferExpressionValueCategory(arg);
		const auto selected = selectBestUserDefinedConversion(arg_value_type, param_type, ConversionFunctionContext::Implicit, false, value_category,
			FunctionTemplateInstantiation::Definition);
		if (selected.has_value()) {
			if (selected->ambiguous) {
				const Token source_token = FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(arg).value_or(Token{});
				throwAmbiguousConversionDiagnostic(context_.diagnostics(), source_token, arg_value_type, type_context_.get(arg_value_type_id),
					param_type, type_context_.get(param_type_id), true);
			}
			if (!checkSelectedConversionOperatorAccess(arg, param_type_id, *selected, SemanticContextFlags::None, arg_value_type.type_index())) {
				return std::nullopt;
			}
			const TypeSpecifierNode& result = selected->function->decl_node().type_specifier_node();
			const bool preserves_reference = selected->trailing_standard_kind == StandardConversionKind::None ||
				selected->trailing_standard_kind == StandardConversionKind::QualificationAdjustment ||
				selected->trailing_standard_kind == StandardConversionKind::DerivedToBase;
			const bool binds_conversion_result = result.is_reference() && preserves_reference &&
				!(result.is_lvalue_reference() && param_type.is_rvalue_reference());
			ImplicitCastInfo cast_info;
			cast_info.source_type_id = arg_value_type_id;
			cast_info.target_type_id = binds_conversion_result ? param_type_id : param_value_type_id;
			cast_info.cast_kind = StandardConversionKind::UserDefined;
			cast_info.value_category_after = binds_conversion_result
				? (result.is_lvalue_reference() ? ValueCategory::LValue : ValueCategory::XValue) : ValueCategory::PRValue;
			cast_info.selected_conversion_function = selected->function;
			cast_info.trailing_standard_conversion = selected->trailing_standard_kind;
			cast_info.trailing_constructor = selectTrailingBaseConstructor(type_context_.get(param_value_type_id), *selected);
			info.pre_bind_cast_info_index = allocateCastInfo(cast_info);
			info.flags = ConversionPlanFlags::IsValid | ConversionPlanFlags::IsUserDefined | ConversionPlanFlags::MaterializesTemporary;
			return info;
		}
	}

	if (param_type.is_lvalue_reference() && param_type.top_level_cv_qualifier() != CVQualifier::Const) {
		return std::nullopt;
	}
	const ConversionPlan value_plan = buildConversionPlan(arg_value_type, param_value_type);
	if (!value_plan.is_valid || value_plan.rank == ConversionRank::UserDefined) {
		return std::nullopt;
	}

	const bool source_and_target_are_reference_related =
		value_plan.kind == StandardConversionKind::None ||
		value_plan.kind == StandardConversionKind::QualificationAdjustment ||
		(value_plan.kind == StandardConversionKind::DerivedToBase &&
			direct_base_subobject_binding);
	// [dcl.init.ref]/5.4.3 rejects an lvalue when the referred-to types are
	// reference-related. Do this after computing the value conversion: array or
	// function decay, pointer adjustment, and arithmetic conversion can produce
	// a prvalue that binds a temporary even when the original argument is an lvalue.
	if (param_type.is_rvalue_reference() && arg_is_lvalue &&
		source_and_target_are_reference_related) {
		return std::nullopt;
	}

	info.flags = ConversionPlanFlags::IsValid | ConversionPlanFlags::MaterializesTemporary;
	if (null_pointer_constant_to_nullptr &&
		inferred_arg_type_id &&
		inferred_arg_type_id != param_value_type_id) {
		info.pre_bind_cast_info_index = allocateNonUserDefinedCastInfo(
			inferred_arg_type_id,
			param_value_type_id,
			StandardConversionKind::PointerConversion);
	} else if (value_plan.kind != StandardConversionKind::None) {
		info.pre_bind_cast_info_index = allocateNonUserDefinedCastInfo(
			arg_value_type_id,
			param_value_type_id,
			value_plan.kind);
	}
	return info;
}

// --- Shared single-argument conversion annotation ---
// Factored out of the per-argument loops in tryAnnotateCallArgConversions,
// tryAnnotateMemberFunctionCallArgConversions, and the ArraySubscriptNode
// operator[] annotation path.

void SemanticAnalysis::tryAnnotateSingleArgConversion(const ASTNode& arg,
													  const TypeSpecifierNode& param_type,
													  const char* context_description) {
	if (!arg.is<ExpressionNode>())
		return;

	if (param_type.is_reference() || param_type.is_rvalue_reference()) {
		buildCallArgReferenceBinding(arg, param_type, context_description);
		return;
	}

	const CanonicalTypeId param_type_id = canonicalizeType(param_type);
	std::optional<TypeSpecifierNode> arg_binding_type;
	CanonicalTypeId arg_type_id{};
	CanonicalTypeId original_arg_type_id{};
	const bool null_pointer_constant_to_nullptr =
		isIntegerLiteralZeroNullptrTypeOverloadConversion(&arg, param_type);
	if (std::optional<TypeSpecifierNode> resolved_arg_binding_type =
			buildOverloadResolutionArgType(arg, &arg_type_id);
		resolved_arg_binding_type.has_value()) {
		original_arg_type_id = arg_type_id;
		arg_binding_type =
			normalizeArgumentTypeForNullPointerConstantConversion(
				*resolved_arg_binding_type,
				param_type,
				&arg);
		TypeSpecifierNode arg_value_type = *arg_binding_type;
		arg_value_type.set_reference_qualifier(ReferenceQualifier::None);
		if (const CanonicalTypeId arg_value_type_id = canonicalizeType(arg_value_type)) {
			arg_type_id = arg_value_type_id;
		}
	}
	// Skip conversion annotation only when types truly match AND the source is not an array.
	// An array source (e.g. char[5]) may need to decay to a pointer (const char*) even when
	// canonical_types_match returns true due to the hybrid pointer+array descriptor produced
	// by inferResolvedSymbolType for identifier-based arrays.
	const bool arg_is_array = arg_type_id && !type_context_.get(arg_type_id).array_dimensions.empty();
	if (arg_binding_type.has_value() &&
		tryAnnotateSameTypeCopyInitConstructor(arg, arg_type_id, param_type_id, *arg_binding_type, param_type, false,
			inferExpressionValueCategory(arg))) {
		return;
	}
	if (arg_type_id && !arg_is_array && canonical_types_match(arg_type_id, param_type_id)) {
		if (null_pointer_constant_to_nullptr &&
			original_arg_type_id &&
			original_arg_type_id != param_type_id) {
			SemanticSlot slot =
				getSlot(arg).value_or(SemanticSlot{});
			slot.type_id = param_type_id;
			slot.cast_info_index = allocateNonUserDefinedCastInfo(
				original_arg_type_id,
				param_type_id,
				StandardConversionKind::PointerConversion);
			slot.value_category = ValueCategory::PRValue;
			setSlot(arg, slot);
		}
		return;
	}

	if (!tryAnnotateCopyInitConvertingConstructor(arg, param_type_id, context_description, arg_type_id)) {
		const bool annotated_standard_conversion = tryAnnotateConversionByTypeId(arg, param_type_id, arg_type_id);
		diagnoseScopedEnumConversion(arg, param_type_id, context_description, arg_type_id);
		if (!annotated_standard_conversion && arg_binding_type.has_value() && param_type_id) {
			TypeSpecifierNode arg_value_type = *arg_binding_type;
			arg_value_type.set_reference_qualifier(ReferenceQualifier::None);
			TypeSpecifierNode param_value_type = param_type;
			param_value_type.set_reference_qualifier(ReferenceQualifier::None);
			const ConversionPlan plan = buildConversionPlan(arg_value_type, param_value_type);
			if (!plan.is_valid && arg_type_id && is_struct_type(arg_value_type.category())) {
				const auto selected = trySelectConversionFunctionTemplate(arg_value_type, param_value_type, ConversionFunctionContext::Implicit,
					inferExpressionValueCategory(arg), FunctionTemplateInstantiation::Definition);
			if (selected.has_value() && !selected->ambiguous &&
				annotateSelectedConversionOperator(arg, arg_type_id, param_type_id, *selected, SemanticContextFlags::None)) {
					return;
				}
			}
			// A user-defined conversion (conversion operator, possibly followed by a
			// derived-to-base tail) must be recorded with the selected function so
			// codegen can lower it. Reuse ranking's selector and type nodes so
			// dependent return types and member-pointer signatures survive selection.
			if (plan.is_valid && plan.rank == ConversionRank::UserDefined && arg_type_id && arg_value_type.type_index().is_valid()) {
				const auto selected_conversion = trySelectUserDefinedConversionOperator(
					arg_value_type, param_value_type, false, inferExpressionValueCategory(arg));
				if (selected_conversion.has_value() && !selected_conversion->ambiguous &&
					annotateSelectedConversionOperator(arg, arg_type_id, param_type_id, *selected_conversion, SemanticContextFlags::None)) {
					return;
				}
			}
			if (plan.is_valid && plan.rank != ConversionRank::UserDefined && plan.kind != StandardConversionKind::None) {
				SemanticSlot slot = getSlot(arg).value_or(SemanticSlot{});
				slot.type_id = param_type_id;
				slot.cast_info_index = allocateNonUserDefinedCastInfo(arg_type_id, param_type_id, plan.kind);
				slot.value_category = ValueCategory::PRValue;
				setSlot(arg, slot);
			}
		}
	}
}

void SemanticAnalysis::annotateExpressionTypeSlot(const ASTNode& expr_node,
												  CanonicalTypeId type_id,
												  ValueCategory value_category) {
	if (!expr_node.is<ExpressionNode>()) {
		return;
	}
	if (!type_id) {
		return;
	}
	SemanticSlot slot = getSlot(expr_node).value_or(SemanticSlot{});
	slot.type_id = type_id;
	slot.value_category = value_category;
	setSlot(expr_node, slot);
}

void SemanticAnalysis::annotateResolvedCallResultType(const ASTNode& call_node,
													  const FunctionDeclarationNode& func_decl) {
	if (!call_node.is<ExpressionNode>()) {
		return;
	}
	std::optional<TypeSpecifierNode> return_type;
	if (call_node.is<CallExprNode>()) {
		return_type = resolveCallReturnType(func_decl, call_node.as<CallExprNode>());
	} else {
		return_type = resolveCallableReturnType(func_decl);
	}
	if (!return_type.has_value()) {
		return;
	}
	ValueCategory value_category = ValueCategory::PRValue;
	if (return_type->is_rvalue_reference()) {
		value_category = ValueCategory::XValue;
	} else if (return_type->is_reference()) {
		value_category = ValueCategory::LValue;
	}
	annotateExpressionTypeSlot(call_node, canonicalizeType(*return_type), value_category);
}

// --- Function call argument conversion annotation ---

void SemanticAnalysis::annotateResolvedCallArgConversions(const void* call_key,
														  const ChunkedVector<ASTNode>& arguments,
														  const FunctionDeclarationNode& func_decl,
														  const char* context_description) {
	const auto& param_nodes = func_decl.parameter_nodes();
	if (arguments.size() < countMinRequiredArgs(func_decl))
		return;
	if (!func_decl.is_variadic() && arguments.size() > param_nodes.size())
		return;

	const size_t annotate_arg_count = std::min(arguments.size(), param_nodes.size());

	auto& ref_bindings = call_ref_bindings_[call_key];
	journalPointerCacheWrite(call_key);
	ref_bindings.clear();
	ref_bindings.resize(annotate_arg_count);

	for (size_t i = 0; i < annotate_arg_count; ++i) {
		const ASTNode& arg = arguments[i];
		if (!arg.is<ExpressionNode>())
			continue;

		const ASTNode& param_node = param_nodes[i];
		if (!param_node.is<DeclarationNode>())
			continue;
		const ASTNode param_type_node = param_node.as<DeclarationNode>().type_node();
		if (!param_type_node.has_value() || !param_type_node.is<TypeSpecifierNode>())
			continue;
		const TypeSpecifierNode& param_type = param_type_node.as<TypeSpecifierNode>();
		if (param_type.is_reference() || param_type.is_rvalue_reference()) {
			if (auto binding = buildCallArgReferenceBinding(arg, param_type, context_description)) {
				ref_bindings[i] = *binding;
			}
			continue;
		}

		tryAnnotateSingleArgConversion(arg, param_type, context_description);
		buildOverloadResolutionArgType(arg, nullptr);
	}
}

void SemanticAnalysis::ensureResolvedCallArgConversionsComplete(
	const void* call_key,
	const ChunkedVector<ASTNode>& arguments,
	const FunctionDeclarationNode& func_decl,
	const char* context_description) {
	const auto& param_nodes = func_decl.parameter_nodes();
	if (arguments.size() < countMinRequiredArgs(func_decl))
		return;
	if (!func_decl.is_variadic() && arguments.size() > param_nodes.size())
		return;

	const size_t annotate_arg_count = std::min(arguments.size(), param_nodes.size());
	auto& ref_bindings = call_ref_bindings_[call_key];
	journalPointerCacheWrite(call_key);
	if (ref_bindings.size() < annotate_arg_count) {
		ref_bindings.resize(annotate_arg_count);
	}

	const bool normalized_call =
		call_key != nullptr &&
		normalized_ast_nodes_.count(call_key) > 0;

	for (size_t i = 0; i < annotate_arg_count; ++i) {
		const ASTNode& arg = arguments[i];
		if (!arg.is<ExpressionNode>())
			continue;

		const ASTNode& param_node = param_nodes[i];
		if (!param_node.is<DeclarationNode>())
			continue;
		const ASTNode param_type_node = param_node.as<DeclarationNode>().type_node();
		if (!param_type_node.has_value() || !param_type_node.is<TypeSpecifierNode>())
			continue;
		const TypeSpecifierNode& param_type = param_type_node.as<TypeSpecifierNode>();

		if (param_type.is_reference() || param_type.is_rvalue_reference()) {
			if (!ref_bindings[i].is_valid()) {
				if (auto binding =
						buildCallArgReferenceBinding(arg, param_type, context_description);
					binding.has_value()) {
					ref_bindings[i] = *binding;
				}
			}
			continue;
		}

		tryAnnotateSingleArgConversion(arg, param_type, context_description);
		if (!normalized_call) {
			continue;
		}

		CanonicalTypeId arg_type_id{};
		std::optional<TypeSpecifierNode> arg_binding_type =
			buildOverloadResolutionArgType(arg, &arg_type_id);
		if (!arg_binding_type.has_value()) {
			continue;
		}
		TypeSpecifierNode arg_value_type =
			normalizeArgumentTypeForNullPointerConstantConversion(
				*arg_binding_type,
				param_type,
				&arg);
		arg_value_type.set_reference_qualifier(ReferenceQualifier::None);
		// [dcl.fct]/5: a by-value parameter is initialized from the argument's
		// value, so cv on the argument object itself is dropped. Pointee cv
		// remains part of the compared type.
		arg_value_type = arg_value_type.without_top_level_cv();
		const CanonicalTypeId arg_value_type_id = canonicalizeType(arg_value_type);
			// C++20 [dcl.arr]/2, [basic.fct]: parameter types are enriched with
			// their declaration's array bounds before comparison so that
			// pointer-to-array parameters carry the same pointee extents as the
			// arguments flowing into them.
		TypeSpecifierNode comparable_param_type = param_type;
		applyDeclarationArrayBoundsToTypeSpec(
			param_node.as<DeclarationNode>(), comparable_param_type, *this);
		// [dcl.fct]/5 also deletes top-level cv-qualifiers when the parameter
		// list forms the function type, so both value types compare the same way.
		comparable_param_type = comparable_param_type.without_top_level_cv();
		const CanonicalTypeId param_type_id = canonicalizeType(comparable_param_type);
		if (!arg_value_type_id || !param_type_id) {
			continue;
		}

		const CanonicalTypeDesc& arg_desc = type_context_.get(arg_value_type_id);
		if (canonical_types_match(arg_value_type_id, param_type_id) &&
			(arg_desc.array_dimensions.empty() ||
			 arg_desc.pointee_array_declarator)) {
				// Identity match. Dimensions behind a pointer level describe the
				// pointee ([dcl.ptr]/1); [conv.array] applies only to array
				// objects, so no decay conversion exists or is required here.
			continue;
		}

		const SemanticSlot slot = getSlot(arg).value_or(SemanticSlot{});
		if (slot.has_cast()) {
			continue;
		}

		TypeSpecifierNode param_value_type = param_type;
		param_value_type.set_reference_qualifier(ReferenceQualifier::None);
		param_value_type = param_value_type.without_top_level_cv();
		const ConversionPlan value_plan =
			buildConversionPlan(arg_value_type, param_value_type);
		const bool needs_standard_conversion =
			!arg_desc.array_dimensions.empty() ||
			(value_plan.is_valid && value_plan.kind != StandardConversionKind::None);
		if (needs_standard_conversion) {
			throw InternalError(
				std::string("Phase 1: sema missed resolved function call argument conversion for parameter ") +
				std::to_string(i));
		}
	}
}

const FunctionDeclarationNode* SemanticAnalysis::resolveCallArgAnnotationTarget(const CallInfo& call_info,
																		const void* call_key,
																		TypeIndex fallback_owner_type_index) {
	const ChunkedVector<ASTNode>& arguments = *call_info.arguments;
	const DeclarationNode& callee_decl = requireCallDeclaration(call_info, "resolveCallArgAnnotationTarget");
	const bool is_indirect_call = call_info.is_indirect;
	const bool has_receiver = call_info.has_receiver;
	const bool is_direct_free_call = !is_indirect_call && !has_receiver;
	const bool normalized_call =
		call_key != nullptr &&
		normalized_ast_nodes_.count(call_key) > 0;
	auto lookupFunctionByMangledName = [&](StringHandle mangled_name) -> const FunctionDeclarationNode* {
		if (!mangled_name.isValid()) {
			return nullptr;
		}
		if (std::optional<ASTNode> mangled_symbol = symbols_.lookup(mangled_name);
			mangled_symbol.has_value()) {
			return getCallTargetFunctionCandidate(*mangled_symbol);
		}
		for (const ASTNode& overload :
			 symbols_.lookup_all(callee_decl.identifier_token().value())) {
			const FunctionDeclarationNode* candidate =
				getCallTargetFunctionCandidate(overload);
			if (candidate != nullptr &&
				candidate->has_mangled_name() &&
				candidate->mangled_name() == mangled_name.view()) {
				return candidate;
			}
		}
		return nullptr;
	};
	auto resolveBoundFunctionTarget =
		[&](const FunctionDeclarationNode* resolved_function,
			StringHandle mangled_name) -> const FunctionDeclarationNode* {
			if (resolved_function != nullptr) {
				return resolved_function;
			}
			if (const FunctionDeclarationNode* canonical_function =
					lookupFunctionByMangledName(mangled_name);
				canonical_function != nullptr) {
				return canonical_function;
			}
			return nullptr;
		};
	auto resolveDefinitionLookupRecordTarget = [&]() -> const FunctionDeclarationNode* {
		if (call_info.definition_lookup_record == nullptr ||
			!call_info.definition_lookup_record->has_value()) {
			return nullptr;
		}
		const FunctionCallDefinitionLookupRecord& record =
			call_info.definition_lookup_record->value();
		return resolveBoundFunctionTarget(
			record.resolved_function,
			record.resolved_mangled_name);
	};
	const FunctionDeclarationNode* definition_lookup_record_target =
		resolveDefinitionLookupRecordTarget();
	const bool has_deferred_qualified_template_metadata =
		!call_info.template_arguments.empty() ||
		call_info.dependent_qualified_lookup_record != nullptr;
	const bool has_dependent_qualified_lookup =
		call_info.dependent_qualified_lookup_record != nullptr;
	const bool allows_spelling_based_lookup = !has_dependent_qualified_lookup;
	struct QualifiedLookupTarget {
		NamespaceHandle namespace_handle;
		std::string_view identifier;
	};
	auto resolveQualifiedLookupTarget = [&](std::string_view qualified_name) -> std::optional<QualifiedLookupTarget> {
		const size_t scope_sep = qualified_name.rfind("::");
		if (scope_sep == std::string_view::npos) {
			return std::nullopt;
		}
		const std::string_view scope_prefix = qualified_name.substr(0, scope_sep);
		const NamespaceHandle ns_handle = gSymbolTable.resolve_namespace_handle(scope_prefix);
		if (!ns_handle.isValid()) {
			return std::nullopt;
		}
		return QualifiedLookupTarget{
			ns_handle,
			qualified_name.substr(scope_sep + 2)
		};
	};
	auto appendOwnerMemberOverloads = [&](const TypeInfo* owner_type,
										  std::string_view member_name,
										  std::vector<ASTNode>& target) {
		const StringHandle member_name_handle = StringTable::getOrInternStringHandle(member_name);
		auto appendFromStruct = [&](const StructTypeInfo* root_struct_info) -> void {
			if (!root_struct_info) {
				return;
			}
			// Bases resolve through tryGetStructTypeInfo (alias-resolving), so the walker
			// takes manual edges; pushing them in reverse preserves declaration pre-order.
			const StructWalkOptions options{StructWalkFlags::ManualChildEdges, StructWalkOrder::DeclarationPreOrder};
			walkStructSubobjects(root_struct_info, options, [&](const StructTypeInfo& struct_info, StructWalkQueue& queue) {
				for (const auto& member_func : struct_info.member_functions) {
					if (member_func.name != member_name_handle) {
						continue;
					}
					appendUniqueOverload(target, member_func.function_decl);
				}
				for (auto base_it = struct_info.base_classes.rbegin(); base_it != struct_info.base_classes.rend(); ++base_it) {
					if (const StructTypeInfo* base_struct = tryGetStructTypeInfo(base_it->type_index)) {
						queue.enqueue(base_struct, StructWalkEdge::Base);
					}
				}
				return StructWalkAction::Continue;
			});
		};

		if (!owner_type) {
			return;
		}
		if (const TypeInfo* resolved_owner = tryResolveStructOwnerTypeInfo(owner_type)) {
			appendFromStruct(resolved_owner->getStructInfo());
			if (resolved_owner->isTemplateInstantiation()) {
				auto pattern_it = getTypesByNameMap().find(resolved_owner->baseTemplateName());
				if (pattern_it != getTypesByNameMap().end()) {
					appendFromStruct(pattern_it->second->getStructInfo());
				}
			}
		}
	};
	auto resolveQualifiedOwnerTypeForCall = [&](std::string_view owner_name) -> const TypeInfo* {
		if (call_info.dependent_qualified_lookup_record != nullptr) {
			const TypeInfo::DependentQualifiedNameRecord& dependent_record =
				*call_info.dependent_qualified_lookup_record;
			if (dependent_record.owner_type.is_valid()) {
				if (const TypeInfo* owner_from_record = tryGetTypeInfo(dependent_record.owner_type)) {
					return tryResolveStructOwnerTypeInfo(owner_from_record);
				}
			}
		}

		Parser::ResolvedQualifiedOwner resolved_owner =
			parser().templateEngine().resolveQualifiedOwnerForLookup(owner_name);
		if (resolved_owner.type_info != nullptr) {
			if (const TypeInfo* resolved_struct_owner =
					tryResolveStructOwnerTypeInfo(resolved_owner.type_info);
				resolved_struct_owner != nullptr) {
				return resolved_struct_owner;
			}
		}
		if (!resolved_owner.lookup_name.empty() &&
			resolved_owner.lookup_name != owner_name) {
			if (const TypeInfo* resolved_lookup_owner =
					tryResolveStructOwnerTypeInfo(
						findTypeByName(
							StringTable::getOrInternStringHandle(
								resolved_owner.lookup_name)));
				resolved_lookup_owner != nullptr) {
				return resolved_lookup_owner;
			}
		}

		auto resolve_type_info = [&](StringHandle handle) -> const TypeInfo* {
			auto it = getTypesByNameMap().find(handle);
			return it != getTypesByNameMap().end() ? it->second : nullptr;
		};
		auto resolve_nested_owner_from_base =
			[&](StringHandle base_owner_handle,
				StringHandle nested_owner_handle) -> const TypeInfo* {
				if (!base_owner_handle.isValid() ||
					!nested_owner_handle.isValid()) {
					return nullptr;
				}

				auto resolve_from_owner = [&](StringHandle owner_handle) -> const TypeInfo* {
					if (!owner_handle.isValid()) {
						return nullptr;
					}
					if (LazyNestedTypeRegistry::getInstance().needsInstantiation(
							owner_handle,
							nested_owner_handle)) {
						parser().templateEngine().instantiateLazyNestedType(
							owner_handle,
							nested_owner_handle);
					}

					QualifiedTypeMemberAccess nested_owner_access;
					nested_owner_access.member_name = nested_owner_handle;
					return parser().resolveBaseClassMemberTypeChain(
						StringTable::getStringView(owner_handle),
						std::span<const QualifiedTypeMemberAccess>(
							&nested_owner_access,
							1));
				};

				if (const TypeInfo* resolved_nested_owner =
						resolve_from_owner(base_owner_handle)) {
					return resolved_nested_owner;
				}

				if (std::optional<StringHandle> pattern_owner_handle =
						gTemplateRegistry.get_instantiation_pattern(base_owner_handle);
					pattern_owner_handle.has_value()) {
					return resolve_from_owner(*pattern_owner_handle);
				}

				return nullptr;
			};

		auto try_resolve_from_current_type =
			[&](const TypeInfo* current_type_info) -> const TypeInfo* {
				if (current_type_info == nullptr ||
					owner_name.find("::") != std::string_view::npos) {
					return nullptr;
				}

				const StringHandle owner_name_handle =
					StringTable::getOrInternStringHandle(owner_name);
				if (const TypeInfo* nested_owner =
						resolve_nested_owner_from_base(
							current_type_info->name(),
							owner_name_handle);
					nested_owner != nullptr) {
					return nested_owner;
				}

				const std::string_view current_type_name =
					StringTable::getStringView(current_type_info->name());
				if (const TypeInfo* prefixed_owner = resolve_type_info(
						StringTable::getOrInternStringHandle(
							StringBuilder()
								.append(current_type_name)
								.append("::")
								.append(owner_name)
								.commit()));
					prefixed_owner != nullptr) {
					return prefixed_owner;
				}

				if (const TypeInfo::TemplateArgInfo* bound_arg =
						current_type_info->findLegacyInstantiationArgByName(owner_name)) {
					return tryGetTypeInfo(bound_arg->type_index);
				}

				return nullptr;
			};

		const TypeInfo* type_info = nullptr;
		if (const MemberContext* member_context = getCurrentMemberContext();
			member_context) {
			type_info = try_resolve_from_current_type(
				tryGetTypeInfo(member_context->type_index));
		}
		if (!type_info &&
			fallback_owner_type_index.is_valid()) {
			type_info = try_resolve_from_current_type(
				tryGetTypeInfo(fallback_owner_type_index));
		}
		if (!type_info) {
			type_info = resolve_type_info(StringTable::getOrInternStringHandle(owner_name));
		}
		return tryResolveStructOwnerTypeInfo(type_info);
	};
	const std::optional<std::string_view> qualified_call_owner_name = [&]() -> std::optional<std::string_view> {
		if (!call_info.qualified_name.isValid()) {
			return std::nullopt;
		}
		const std::string_view qualified_name = call_info.qualified_name.view();
		const size_t scope_sep = qualified_name.rfind("::");
		if (scope_sep == std::string_view::npos) {
			return std::nullopt;
		}
		return qualified_name.substr(0, scope_sep);
	}();
	const TypeInfo* const qualified_type_owner =
		qualified_call_owner_name.has_value()
			? resolveQualifiedOwnerTypeForCall(*qualified_call_owner_name)
			: nullptr;
	const bool qualified_name_has_type_owner =
		qualified_type_owner != nullptr;
	const bool qualified_name_targets_namespace =
		call_info.qualified_name.isValid() &&
		!qualified_name_has_type_owner &&
		resolveQualifiedLookupTarget(call_info.qualified_name.view()).has_value();
	const bool is_unqualified_or_namespace_call =
		!call_info.qualified_name.isValid() || qualified_name_targets_namespace;
	const bool can_use_ordinary_definition_lookup =
		is_direct_free_call && is_unqualified_or_namespace_call;
	auto resolveLocalCallableStructInfo = [&]() -> const StructTypeInfo* {
		if (has_receiver) {
			return nullptr;
		}
		return tryResolveLocalCallableStructInfo(callee_decl.identifier_token().handle());
	};
	auto matchesParserSelectedTarget =
		[&](const FunctionDeclarationNode& candidate) -> bool {
			if (call_info.function_declaration == nullptr) {
				return false;
			}
			if (&candidate == call_info.function_declaration ||
				&candidate.decl_node() == &call_info.function_declaration->decl_node()) {
				return true;
			}
			return candidate.has_mangled_name() &&
				   call_info.function_declaration->has_mangled_name() &&
				   candidate.mangled_name() == call_info.function_declaration->mangled_name();
		};
	auto findViableTargetByArgCount =
		[&](std::span<const ASTNode> overloads) -> const FunctionDeclarationNode* {
			for (const ASTNode& overload : overloads) {
				if (const FunctionDeclarationNode* candidate =
						getCallTargetFunctionCandidate(overload);
					candidate != nullptr &&
					isFunctionCandidateViableForArgCount(*candidate, arguments.size())) {
					return candidate;
				}
			}
			return nullptr;
		};
	auto useParserResolvedDirectTarget = [&]() -> const FunctionDeclarationNode* {
		if (call_info.function_declaration == nullptr) {
			return nullptr;
		}
		if (normalized_call &&
			!isFunctionCandidateViableForArgCount(
				*call_info.function_declaration,
				arguments.size())) {
			return nullptr;
		}
		return call_info.function_declaration;
	};
	// Resolution order:
	// 1. receiver-member direct lookup, including parser-resolved direct targets
	// 2. non-receiver definition-bound direct-call recovery
	// 3. callable operator / local callable resolution
	// 4. dependent-unqualified POI / definition-bound recovery
	// 5. qualified deferred template resolution
	// 6. mangled-name compatibility fallback
	// 7. fresh overload lookup + ranking
	if (is_indirect_call) {
		return nullptr;
	}
	if (has_receiver) {
		if (const TypeInfo* receiver_owner_type_info =
				tryResolveStructOwnerTypeInfoForExpression(call_info.receiver);
			receiver_owner_type_info != nullptr &&
			receiver_owner_type_info->getStructInfo() != nullptr) {
			const StructTypeInfo* receiver_struct_info =
				receiver_owner_type_info->getStructInfo();
			const StringHandle member_name_handle =
				callee_decl.identifier_token().handle();
			const std::optional<TypeSpecifierNode> receiver_arg_type =
				buildOverloadResolutionArgType(call_info.receiver, nullptr);
			if (!receiver_arg_type.has_value()) {
				return nullptr;
			}
			const bool receiver_is_const = receiver_arg_type->is_const();
			const ConstAwareMemberCandidateSet member_candidates =
				collectConstAwareVisibleMemberFunctionCandidates(
					receiver_struct_info,
					member_name_handle,
					receiver_is_const,
					true,
					[](const StructMemberFunction&, const FunctionDeclarationNode&) {
						return true;
					});
			if (!member_candidates.compatible.empty()) {
				OverloadResolutionCandidateVector preferred_member_overloads;
				OverloadResolutionCandidateVector compatible_member_overloads;
				appendUniqueMemberFunctionOverloadNodes(
					preferred_member_overloads,
					member_candidates.preferred);
				appendUniqueMemberFunctionOverloadNodes(
					compatible_member_overloads,
					member_candidates.compatible);
				OverloadResolutionArgTypeVector member_arg_types;
				const bool has_member_arg_types =
					tryCollectOverloadResolutionArgTypes(arguments, member_arg_types);
				if (has_member_arg_types) {
					const MemberOverloadResolutionByArgTypesResult overload_resolution =
						resolveConstAwareMemberOverloadByArgTypes(*this, preferred_member_overloads, compatible_member_overloads, *receiver_arg_type,
							member_arg_types, arguments);
					if (overload_resolution.function != nullptr) {
						return overload_resolution.function;
					}
					if (overload_resolution.ambiguous) {
						return nullptr;
					}
				}
				if (normalized_call) {
					return nullptr;
				}
				OverloadResolutionCandidateVector ordered_member_overloads =
					preferred_member_overloads;
				appendUniqueOverloads(ordered_member_overloads, compatible_member_overloads);
				if (call_info.function_declaration) {
					for (const ASTNode& candidate_node : ordered_member_overloads) {
						const FunctionDeclarationNode* candidate =
							getCallTargetFunctionCandidate(candidate_node);
						if (candidate != nullptr &&
							matchesParserSelectedTarget(*candidate)) {
							return candidate;
						}
					}
				}
				if (const FunctionDeclarationNode* viable_member_target =
						findViableTargetByArgCount(ordered_member_overloads);
					viable_member_target != nullptr) {
					return viable_member_target;
				}
			}
			if (receiver_is_const &&
				member_candidates.compatible.empty() &&
				call_info.function_declaration != nullptr &&
				!call_info.function_declaration->is_static() &&
				!call_info.function_declaration->is_const_member_function()) {
				return nullptr;
			}
		}
		if (const FunctionDeclarationNode* parser_selected_target =
				useParserResolvedDirectTarget();
			parser_selected_target != nullptr) {
			return parser_selected_target;
		}

		return nullptr;
	}
	if (allows_spelling_based_lookup) {
		if (const FunctionDeclarationNode* parser_selected_target =
				useParserResolvedDirectTarget();
			parser_selected_target != nullptr &&
			isTemplateDerivedFreeFunctionTarget(parser_selected_target)) {
			return parser_selected_target;
		}
	}
	const bool normalized_call_has_concrete_argument_types = normalized_call && [&]() {
		OverloadResolutionArgTypeVector normalized_arg_types;
		return tryCollectOverloadResolutionArgTypes(arguments, normalized_arg_types);
	}();
	if (can_use_ordinary_definition_lookup &&
		definition_lookup_record_target != nullptr) {
		return definition_lookup_record_target;
	}
	if (can_use_ordinary_definition_lookup &&
		!has_deferred_qualified_template_metadata &&
		definition_lookup_record_target == nullptr &&
		call_info.definition_lookup_record != nullptr &&
		call_info.definition_lookup_record->has_value()) {
		const FunctionCallDefinitionLookupRecord& deferred_record =
			call_info.definition_lookup_record->value();
		OverloadResolutionArgTypeVector arg_types;
		if (tryCollectOverloadResolutionArgTypes(arguments, arg_types)) {
			if (std::optional<ASTNode> resolved_target =
					parser().templateEngine().resolveDefinitionBoundOrdinaryCall(
						deferred_record,
						arg_types, arguments);
				resolved_target.has_value()) {
				if (const FunctionDeclarationNode* resolved_function =
						get_function_decl_node(*resolved_target);
					resolved_function != nullptr) {
					return resolved_function;
				}
			}
		}
	}
	ResolvedFunctionQueryResult op_call_query = getResolvedOpCallQuery(call_key);
	const FunctionDeclarationNode* func_decl = op_call_query.hasValue() ? op_call_query.function : nullptr;
	if (allows_spelling_based_lookup &&
		!func_decl &&
		op_call_query.state == ResolvedFunctionQueryResult::State::NotYetAnalyzed) {
		tryResolveCallableOperatorImpl(call_info, call_key);
		op_call_query = getResolvedOpCallQuery(call_key);
		func_decl = op_call_query.hasValue() ? op_call_query.function : nullptr;
	}
	if (func_decl && allows_spelling_based_lookup)
		return func_decl;
	if (allows_spelling_based_lookup &&
		resolveLocalCallableStructInfo() != nullptr &&
		op_call_query.state != ResolvedFunctionQueryResult::State::NotYetAnalyzed) {
		return nullptr;
	}

	if (is_direct_free_call &&
		call_info.dependent_unqualified_lookup_record != nullptr &&
		call_info.dependent_unqualified_lookup_record->has_value()) {
		const DependentUnqualifiedCallLookupRecord& dependent_record =
			**call_info.dependent_unqualified_lookup_record;
		if (const FunctionDeclarationNode* completed_poi_target =
				resolveBoundFunctionTarget(
					dependent_record.point_of_instantiation_function,
					dependent_record.point_of_instantiation_mangled_name);
			completed_poi_target != nullptr) {
			return completed_poi_target;
		}
		if (const FunctionDeclarationNode* dependent_record_target =
				resolveBoundFunctionTarget(
					dependent_record.definition_bound_function,
					dependent_record.definition_bound_mangled_name);
			dependent_record_target != nullptr) {
			return dependent_record_target;
		}
		OverloadResolutionArgTypeVector arg_types;
		if (tryCollectPointOfInstantiationOverloadResolutionArgTypes(
				arguments,
				arg_types)) {
			if (std::optional<ASTNode> resolved_target =
					parser().resolveDependentUnqualifiedCallAtPointOfInstantiation(
						dependent_record,
						arguments,
						arg_types);
				resolved_target.has_value()) {
				if (const FunctionDeclarationNode* resolved_function =
						get_function_decl_node(*resolved_target);
					resolved_function != nullptr) {
					return resolved_function;
				}
			}
		}
		if (definition_lookup_record_target != nullptr) {
			return definition_lookup_record_target;
		}
		return nullptr;
	}
	if (is_direct_free_call &&
		(call_info.function_declaration == nullptr ||
			has_dependent_qualified_lookup) &&
		call_info.qualified_name.isValid()) {
		if (qualified_name_targets_namespace ||
			has_deferred_qualified_template_metadata) {
			std::string_view qualified_name_for_resolution =
				call_info.qualified_name.view();
			if (!qualified_name_targets_namespace &&
				qualified_type_owner != nullptr &&
				qualified_call_owner_name.has_value()) {
				const std::string_view owner_name =
					*qualified_call_owner_name;
				const std::string_view resolved_owner_name =
					StringTable::getStringView(qualified_type_owner->name());
				if (!resolved_owner_name.empty() &&
					resolved_owner_name != owner_name) {
					const std::string_view member_name =
						qualified_name_for_resolution.substr(
							owner_name.size() + 2);
					qualified_name_for_resolution =
						StringBuilder()
							.append(resolved_owner_name)
							.append("::")
							.append(member_name)
							.commit();
				}
			}
			OverloadResolutionArgTypeVector qualified_template_arg_types;
			if (tryCollectOverloadResolutionArgTypes(arguments, qualified_template_arg_types)) {
				std::optional<ASTNode> resolved_target;
				if (call_info.dependent_qualified_lookup_record != nullptr) {
					// The dependent-qualified record is the semantic owner of this
					// lookup until expression substitution materializes its owner and
					// member chain. Running ordinary qualified overload resolution here
					// probes the spelling-level owner (for example a dependent base alias)
					// and turns an intentionally deferred call into a false overload
					// failure. The substitution path retries from the canonical record at
					// the point of instantiation.
					FLASH_LOG_FORMAT(
						Templates,
						Trace,
						"Deferring dependent qualified call '{}' to substitution",
						call_info.qualified_name.view());
				} else if (call_info.definition_lookup_record != nullptr &&
					call_info.definition_lookup_record->has_value() &&
					call_info.definition_lookup_record
						->value()
						.definition_bound_template_declaration != nullptr) {
					resolved_target =
						parser().templateEngine().resolveDefinitionBoundQualifiedTemplateCall(
							call_info.definition_lookup_record->value(),
							qualified_name_for_resolution,
							call_info.template_arguments,
							arguments,
							qualified_template_arg_types);
				} else {
					resolved_target =
						parser().templateEngine().resolveDeferredQualifiedTemplateCall(
							qualified_name_for_resolution,
							call_info.template_arguments,
							arguments,
							qualified_template_arg_types);
				}
				if (resolved_target.has_value()) {
					if (const FunctionDeclarationNode* resolved_function =
						get_function_decl_node(*resolved_target);
					resolved_function != nullptr) {
						return resolved_function;
					}
				}
			}
		}
	}

	if (has_dependent_qualified_lookup) {
		return nullptr;
	}

	if (is_unqualified_or_namespace_call &&
		(!normalized_call || !normalized_call_has_concrete_argument_types)) {
		if (const FunctionDeclarationNode* mangled_candidate =
				lookupFunctionByMangledName(call_info.mangled_name)) {
			return mangled_candidate;
		}
	}

	const DeclarationNode& decl = callee_decl;

	const std::string_view name = call_info.qualified_name.isValid()
									  ? call_info.qualified_name.view()
									  : decl.identifier_token().value();
	std::vector<ASTNode> overloads;
	bool used_qualified_owner_static_member_lookup = false;
	if (call_info.qualified_name.isValid()) {
		if (const std::optional<QualifiedLookupTarget> qualified_lookup =
				resolveQualifiedLookupTarget(call_info.qualified_name.view());
			qualified_lookup.has_value()) {
			overloads = symbols_.lookup_qualified_all(
				qualified_lookup->namespace_handle,
				qualified_lookup->identifier);
		}
		if (overloads.empty()) {
			if (qualified_type_owner != nullptr &&
				qualified_type_owner->getStructInfo() != nullptr) {
				const ConstAwareMemberCandidateSet member_candidates =
					collectConstAwareVisibleMemberFunctionCandidates(
						qualified_type_owner->getStructInfo(),
						decl.identifier_token().handle(),
						false,
						true,
						[](const StructMemberFunction&, const FunctionDeclarationNode& member_func_decl) {
							return member_func_decl.is_static();
						});
				if (!member_candidates.compatible.empty()) {
					for (const StructMemberFunction* member_candidate :
						 member_candidates.preferred) {
						if (member_candidate != nullptr) {
							appendUniqueOverload(
								overloads,
								member_candidate->function_decl);
						}
					}
					for (const StructMemberFunction* member_candidate :
						 member_candidates.compatible) {
						if (member_candidate != nullptr) {
							appendUniqueOverload(
								overloads,
								member_candidate->function_decl);
						}
					}
					used_qualified_owner_static_member_lookup = true;
				}
			}
		}
	}
	if (overloads.empty()) {
		if (is_direct_free_call &&
			!call_info.qualified_name.isValid() &&
			call_info.function_declaration != nullptr &&
			call_info.function_declaration->namespace_handle().isValid()) {
			// Semantic normalization runs after parsing has restored the symbol
			// table to its outer scope.  For an ordinary unqualified call, recover
			// the namespace-scope declaration set that was visible at the call
			// site before considering the outer lookup path.  This is the
			// namespace portion of C++20 [basic.lookup.unqual]; it prevents a
			// same-named global declaration from replacing a declaration found in
			// the current namespace.
			overloads = symbols_.lookup_qualified_all(
				call_info.function_declaration->namespace_handle(),
				decl.identifier_token().handle());
		}
		if (overloads.empty()) {
			overloads = symbols_.lookup_all(name);
		}
	}
	if (overloads.empty() && call_info.qualified_name.isValid()) {
		const std::string_view unqualified_name = decl.identifier_token().value();
		if (unqualified_name != name) {
			overloads = symbols_.lookup_all(unqualified_name);
		}
	}
	if (overloads.empty() &&
		call_info.qualified_name.isValid() &&
		!used_qualified_owner_static_member_lookup) {
		if (qualified_type_owner != nullptr) {
			appendOwnerMemberOverloads(
				qualified_type_owner,
				decl.identifier_token().value(),
				overloads);
		}
	}
	OverloadResolutionArgTypeVector arg_types;
	const bool arg_types_collected = tryCollectOverloadResolutionArgTypes(arguments, arg_types);
	if (arg_types_collected &&
		!arg_types.empty() &&
		!call_info.qualified_name.isValid()) {
		const std::vector<ASTNode> adl_candidates =
			symbols_.lookup_adl_only(decl.identifier_token().value(), arg_types);
		appendUniqueOverloads(overloads, adl_candidates);
	}
	if (overloads.empty()) {
		if (call_info.defers_overload_resolution &&
			call_info.dependent_qualified_lookup_record == nullptr &&
			(call_info.dependent_unqualified_lookup_record == nullptr ||
			 !call_info.dependent_unqualified_lookup_record->has_value())) {
			const std::string message = std::string("No matching function for call to '") +
				std::string(decl.identifier_token().value()) + "'";
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::NoViableFunctionCall,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(decl.identifier_token()),
				message,
				{});
		}
		if (is_direct_free_call) {
			++stats_.direct_call_unresolved_after_lookup;
		}
		return nullptr;
	}

	if (arg_types_collected) {
		const OverloadResolutionResult result = resolve_overload_with_argument_nodes_using_conversion(
			overloads, arg_types, arguments,
			[this](const TypeSpecifierNode& argument_type, const TypeSpecifierNode& parameter_type, const ASTNode* argument_node) {
				return buildCallArgumentConversion(argument_type, parameter_type, argument_node);
			});
		if (result.has_match && !result.is_ambiguous && result.selected_overload != nullptr) {
			if (const FunctionDeclarationNode* resolved_candidate =
					getCallTargetFunctionCandidate(*result.selected_overload)) {
				return resolved_candidate;
			}
		}
		if (call_info.defers_overload_resolution &&
			call_info.dependent_qualified_lookup_record == nullptr &&
			(call_info.dependent_unqualified_lookup_record == nullptr ||
			 !call_info.dependent_unqualified_lookup_record->has_value())) {
			const DiagnosticId diagnostic_id = result.is_ambiguous
				? DiagnosticId::AmbiguousFunctionCall
				: DiagnosticId::NoViableFunctionCall;
			const std::string message = result.is_ambiguous
				? std::string("Ambiguous call to overloaded function '") +
					std::string(decl.identifier_token().value()) + "'"
				: std::string("No matching function for call to '") +
					std::string(decl.identifier_token().value()) + "'";
			throw makeStructuredCompileError(
				context_.diagnostics(),
				diagnostic_id,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(decl.identifier_token()),
				message,
				{});
		}
	}
	if (call_info.defers_overload_resolution && !arg_types_collected &&
		call_info.dependent_qualified_lookup_record == nullptr &&
		(call_info.dependent_unqualified_lookup_record == nullptr ||
		 !call_info.dependent_unqualified_lookup_record->has_value())) {
		throw InternalError(
			"Semantic analysis could not type arguments for a deferred direct call");
	}
	if (call_info.defers_overload_resolution) {
		return nullptr;
	}
	if (normalized_call) {
		if (is_direct_free_call) {
			++stats_.direct_call_unresolved_after_overload;
		}
		return nullptr;
	}

	for (const auto& overload : overloads) {
		const FunctionDeclarationNode* candidate = getCallTargetFunctionCandidate(overload);
		if (candidate && &candidate->decl_node() == &decl) {
			func_decl = candidate;
			break;
		}
	}

	if (!func_decl && call_info.mangled_name.isValid()) {
		const std::string_view call_mangled_name = call_info.mangled_name.view();
		for (const auto& overload : overloads) {
			const FunctionDeclarationNode* candidate = getCallTargetFunctionCandidate(overload);
			if (candidate && candidate->has_mangled_name() &&
				candidate->mangled_name() == call_mangled_name) {
				func_decl = candidate;
				break;
			}
		}
	}

	if (!func_decl) {
		if (overloads.size() == 1) {
			func_decl = getCallTargetFunctionCandidate(overloads[0]);
		} else {
			func_decl = findViableTargetByArgCount(overloads);
		}
	}

	if (!func_decl && is_direct_free_call) {
		++stats_.direct_call_unresolved_after_overload;
	}
	return func_decl;
}

const FunctionDeclarationNode* SemanticAnalysis::tryMaterializeLazyCallTarget(
	const FunctionDeclarationNode* func_decl) {
	if (!func_decl) {
		return func_decl;
	}

	// Phase 5 Slice H: intra-instantiation call-target remap.
	//
	// When a call expression inside a substituted member body references a
	// sibling member (e.g., `other.method(helper())` inside
	// `Box<int>::compute`), sema's overload resolution resolves that call to
	// the **template pattern's** FunctionDeclarationNode (e.g., `Box::helper`,
	// `Box::method`) because the pattern is what declares those members. The
	// pattern's declarations have bodies (the template source), so the
	// "is this a lazy stub?" check below would normally short-circuit.
	//
	// But codegen must emit a call to the *instantiation's* member
	// (`Box$hash::helper`), whose body has `T` substituted. If we leave this
	// unmarked here, no ODR-use signal reaches the end-of-sema drain and the
	// instantiation's body never gets materialized. (Slices I+J removed the
	// codegen-side `materializeLazyMemberIfNeeded` forwarder that used to be
	// the fallback first-materializer; ODR-use marking is now the only path.)
	//
	// We remap here: if `member_context_stack_` shows we're currently
	// normalizing a member of some instantiation `I`, and the lazy registry
	// has an entry for `I::member_name[$const]`, then this call really
	// targets `I`'s member. Mark it ODR-used and materialize it, so codegen
	// sees a fully-materialized body on the instantiation at lowering time.
	//
	// We do *not* swap the returned `func_decl` pointer: the pattern
	// declaration is what every subsequent annotation step (parameter-type
	// coercion, cache-as-direct-call) already expects. Codegen remaps to the
	// instantiation based on the receiver type; sema's job here is to make
	// sure the instantiation's body exists by the time codegen asks.
	if (const MemberContext* member_context = getCurrentMemberContext()) {
		const TypeInfo* current_type_info = tryGetTypeInfo(member_context->type_index);
		if (current_type_info && current_type_info->getStructInfo() && current_type_info->isTemplateInstantiation()) {
			StringHandle current_struct_name = current_type_info->name();
			LazyMemberKey member_key = LazyMemberKey::exact(current_struct_name, *func_decl);
			auto& lazy_registry = LazyMemberInstantiationRegistry::getInstance();
			if (lazy_registry.needsInstantiation(member_key)) {
				// Mark only; the drain pass in SemanticAnalysis (running
				// after normalizePendingSemanticRoots) picks up ODR-used
				// residuals via its fixpoint loop over
				// snapshotOdrUsedLazyEntries(). Synchronously calling
				// ensureMemberFunctionMaterialized here causes a
				// re-entrant cycle: materialization reparses and
				// normalizes the body, which hits another call that lands
				// back in this helper, ad infinitum.
				lazy_registry.markOdrUsed(member_key);
			}
		}
	}

	if (func_decl->is_materialized() || func_decl->is_implicit()) {
		return func_decl;
	}
	std::string_view parent_sv = func_decl->parent_struct_name();
	if (parent_sv.empty()) {
		return func_decl;
	}
	StringHandle parent_handle = StringTable::getOrInternStringHandle(parent_sv);
	// Phase 5 Slice G: this helper is only reached after the call target has
	// been resolved by overload resolution in sema, so the member is ODR-used.
	// Record it before materialization so the signal persists past the
	// erase-on-instantiate in the lazy registry.
	LazyMemberInstantiationRegistry::getInstance().markOdrUsed(
		LazyMemberKey::exact(
			parent_handle,
			*func_decl));
	auto materialized = ensureMemberFunctionMaterialized(parent_handle, *func_decl);
	if (materialized.has_value() && materialized->is<FunctionDeclarationNode>()) {
		return &materialized->as<FunctionDeclarationNode>();
	}
	return func_decl;
}

const FunctionDeclarationNode* SemanticAnalysis::tryMaterializeLazyCallTarget(
	const FunctionDeclarationNode* func_decl,
	const CallInfo& call_info) {
	if (!call_info.has_receiver || !call_info.receiver.has_value()) {
		return tryMaterializeLazyCallTarget(func_decl);
	}
	return tryMaterializeLazyReceiverMemberTarget(func_decl, call_info.receiver);
}

const FunctionDeclarationNode* SemanticAnalysis::tryMaterializeLazyReceiverMemberTarget(
	const FunctionDeclarationNode* func_decl,
	const ASTNode& receiver) {
	// First run the base marker (intra-instantiation remap + pattern-parent
	// lazy materialization).
	const FunctionDeclarationNode* result = tryMaterializeLazyCallTarget(func_decl);
	if (!func_decl || !receiver.has_value()) {
		return result;
	}

	// Phase 5 Slice G item #4 blockers (5)/(6): when the resolver returns a
	// member-function decl whose parent_struct_name is empty (using-decl pack
	// or static-like overload pick) or points at a template pattern (pattern
	// member reached via an instantiation receiver), derive the concrete
	// instantiated owner from the receiver type and mark that lazy
	// member ODR-used so drain pass-2 materialises it.
	const std::string_view parent_sv = func_decl->parent_struct_name();
	// Note: parent_sv may be empty for member calls whose resolver picked a
	// non-member-view of the decl (e.g. using-decl pack statics, certain
	// static-member / free-function overload candidates). In that case we
	// derive the instantiated owner purely from the receiver type below.
	const TypeInfo* receiver_type_info =
		tryResolveStructOwnerTypeInfoForExpression(receiver);
	// Fallback: if receiver type inference failed (e.g. unresolved `this`
	// in a late-materialised dependent member body), use the innermost
	// member-context. That is the struct whose body we are currently
	// annotating, which for `this->member()` calls is the correct
	// receiver type.
	if (!receiver_type_info || !receiver_type_info->isStruct()) {
		if (const MemberContext* member_context = getCurrentMemberContext()) {
			receiver_type_info = tryGetTypeInfo(member_context->type_index);
		}
	}
	if (!receiver_type_info || !receiver_type_info->isStruct()) {
		return result;
	}

	// Walk the receiver hierarchy searching for the instantiated owner that
	// corresponds to the resolved member's declaring pattern/base.
	markLazyReceiverMemberOdrUsed(
		receiver_type_info,
		parent_sv,
		*func_decl);
	return result;
}

const TypeInfo* SemanticAnalysis::tryResolveStructOwnerTypeInfo(const TypeInfo* type_info) const {
	constexpr size_t kMaxAliasDepth = 100;
	for (size_t alias_depth = 0; type_info && alias_depth < kMaxAliasDepth; ++alias_depth) {
		if (type_info->getStructInfo()) {
			return type_info;
		}
		if (type_info->name().isValid()) {
			const TypeInfo* materialized_type_info =
				findTypeByName(type_info->name());
			if (materialized_type_info != nullptr &&
				materialized_type_info != type_info &&
				materialized_type_info->getStructInfo() != nullptr) {
				return materialized_type_info;
			}
		}
		const TypeInfo* underlying = tryGetTypeInfo(type_info->type_index_);
		if (!underlying || underlying == type_info) {
			break;
		}
		type_info = underlying;
	}
	return nullptr;
}

const TypeInfo* SemanticAnalysis::tryResolveStructOwnerTypeInfoForExpression(const ASTNode& expr) {
	const CanonicalTypeId expr_type_id = inferExpressionType(expr);
	if (!expr_type_id) {
		return nullptr;
	}

	const CanonicalTypeDesc& expr_desc = type_context_.get(expr_type_id);
	const TypeInfo* expr_type_info = nullptr;
	if (expr_desc.category() == TypeCategory::Struct ||
		expr_desc.category() == TypeCategory::UserDefined) {
		expr_type_info = tryGetTypeInfo(expr_desc.type_index);
		if (!expr_type_info &&
			expr_desc.category() == TypeCategory::UserDefined &&
			expr_desc.type_index.is_valid()) {
			const ResolvedAliasTypeInfo resolved_alias =
				resolveAliasTypeInfo(expr_desc.type_index);
			expr_type_info = resolved_alias.terminal_type_info;
		}
	}
	if (expr_type_info == nullptr) {
		return nullptr;
	}

	return tryResolveStructOwnerTypeInfo(expr_type_info);
}

const StructTypeInfo* SemanticAnalysis::tryResolveLocalCallableStructInfo(StringHandle callee_name) const {
	if (!callee_name.isValid()) {
		return nullptr;
	}
	const CanonicalTypeId callee_type_id = lookupLocalType(callee_name);
	if (!callee_type_id) {
		return nullptr;
	}
	const CanonicalTypeDesc& callee_desc = type_context_.get(callee_type_id);
	const TypeInfo* callee_type_info = nullptr;
	if (callee_desc.category() == TypeCategory::Struct ||
		callee_desc.category() == TypeCategory::UserDefined) {
		callee_type_info = tryGetTypeInfo(callee_desc.type_index);
		if (!callee_type_info &&
			callee_desc.category() == TypeCategory::UserDefined &&
			callee_desc.type_index.is_valid()) {
			const ResolvedAliasTypeInfo resolved_alias =
				resolveAliasTypeInfo(callee_desc.type_index);
			callee_type_info = resolved_alias.terminal_type_info;
		}
	}
	if (callee_type_info == nullptr) {
		return nullptr;
	}
	if (const TypeInfo* resolved_owner = tryResolveStructOwnerTypeInfo(callee_type_info)) {
		return resolved_owner->getStructInfo();
	}
	return nullptr;
}

void SemanticAnalysis::tryAnnotateCallArgConversionsImpl(const ASTNode& call_expr_node,
														 const CallInfo& call_info,
														 const void* call_key,
														 const char* context_description) {
	analyzed_direct_call_queries_.insert(call_key);
	journalPointerCacheWrite(call_key);
	const DeclarationNode& callee_decl = requireCallDeclaration(call_info, "tryAnnotateCallArgConversionsImpl");
	const bool is_callable_operator =
		callee_decl.identifier_token().value() == "operator()"sv;

	const FunctionDeclarationNode* func_decl =
		resolveCallArgAnnotationTarget(
			call_info,
			call_key,
			TypeIndex{});
	if (!func_decl) {
		auto hasDiagnosableLocalCallableMiss = [&]() -> bool {
			if (call_info.has_receiver || call_info.is_indirect) {
				return false;
			}
			const ResolvedFunctionQueryResult op_call_query =
				getResolvedOpCallQuery(call_key);
			if (op_call_query.state != ResolvedFunctionQueryResult::State::AnalyzedAbsent) {
				return false;
			}
			const StringHandle callee_name = callee_decl.identifier_token().handle();
			if (tryResolveLocalCallableStructInfo(callee_name) == nullptr) {
				return false;
			}
			OverloadResolutionArgTypeVector arg_types;
			return tryCollectOverloadResolutionArgTypes(*call_info.arguments, arg_types);
		};
		auto diagnosableConstReceiverMemberName = [&]() -> std::optional<std::string> {
			if (!call_info.has_receiver ||
				call_info.is_indirect ||
				call_info.function_declaration == nullptr ||
				call_info.function_declaration->parent_struct_name().empty() ||
				call_info.function_declaration->is_static() ||
				call_info.function_declaration->is_const_member_function()) {
				return std::nullopt;
			}
			const std::optional<TypeSpecifierNode> receiver_arg_type =
				buildOverloadResolutionArgType(call_info.receiver, nullptr);
			if (!receiver_arg_type.has_value() || !receiver_arg_type->is_const()) {
				return std::nullopt;
			}
			const TypeInfo* receiver_owner_type_info =
				tryResolveStructOwnerTypeInfoForExpression(call_info.receiver);
			if (receiver_owner_type_info == nullptr ||
				receiver_owner_type_info->getStructInfo() == nullptr) {
				return std::nullopt;
			}
			const ConstAwareMemberCandidateSet member_candidates =
				collectConstAwareVisibleMemberFunctionCandidates(
					receiver_owner_type_info->getStructInfo(),
					callee_decl.identifier_token().handle(),
					true,
					true,
					[](const StructMemberFunction&, const FunctionDeclarationNode&) {
						return true;
					});
			if (!member_candidates.compatible.empty()) {
				return std::nullopt;
			}
			if (is_callable_operator &&
				call_info.receiver.is<ExpressionNode>()) {
				const ExpressionNode& receiver_expr = call_info.receiver.as<ExpressionNode>();
				if (const auto* ident = std::get_if<IdentifierNode>(&receiver_expr)) {
					return std::string(ident->name());
				}
				return std::string{};
			}
			return std::string(callee_decl.identifier_token().value());
		};
		auto hasDiagnosableAmbiguousReceiverMemberCall = [&]() -> bool {
			if (!call_info.has_receiver || call_info.is_indirect) {
				return false;
			}
			const TypeInfo* receiver_owner_type_info =
				tryResolveStructOwnerTypeInfoForExpression(call_info.receiver);
			if (receiver_owner_type_info == nullptr ||
				receiver_owner_type_info->getStructInfo() == nullptr) {
				return false;
			}
			const std::optional<TypeSpecifierNode> receiver_arg_type =
				buildOverloadResolutionArgType(call_info.receiver, nullptr);
			if (!receiver_arg_type.has_value()) {
				return false;
			}
			const bool receiver_is_const = receiver_arg_type->is_const();
			const ConstAwareMemberCandidateSet member_candidates =
				collectConstAwareVisibleMemberFunctionCandidates(
					receiver_owner_type_info->getStructInfo(),
					callee_decl.identifier_token().handle(),
					receiver_is_const,
					true,
					[](const StructMemberFunction&, const FunctionDeclarationNode&) {
						return true;
					});
			if (member_candidates.compatible.empty()) {
				return false;
			}
			OverloadResolutionArgTypeVector member_arg_types;
			if (!tryCollectOverloadResolutionArgTypes(*call_info.arguments, member_arg_types)) {
				return false;
			}
			OverloadResolutionCandidateVector preferred_member_overloads;
			OverloadResolutionCandidateVector compatible_member_overloads;
			appendUniqueMemberFunctionOverloadNodes(
				preferred_member_overloads,
				member_candidates.preferred);
			appendUniqueMemberFunctionOverloadNodes(
				compatible_member_overloads,
				member_candidates.compatible);
			const MemberOverloadResolutionByArgTypesResult overload_resolution =
				resolveConstAwareMemberOverloadByArgTypes(*this, preferred_member_overloads, compatible_member_overloads, *receiver_arg_type,
					member_arg_types, *call_info.arguments);
			return overload_resolution.ambiguous;
		};
		if (hasDiagnosableLocalCallableMiss()) {
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::NoViableCallOperator,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(callee_decl.identifier_token()),
				std::string("callable object '") + std::string(callee_decl.identifier_token().value()) + "' has no matching operator()",
				{});
		}
		if (std::optional<std::string> member_name =
				diagnosableConstReceiverMemberName();
			member_name.has_value()) {
			if (is_callable_operator) {
				const std::string message = member_name->empty()
					? "callable object cannot call non-const operator() through a const receiver"
					: std::string("callable object '") +
						*member_name +
						"' cannot call non-const operator() through a const receiver";
				throw makeStructuredCompileError(
					context_.diagnostics(),
					DiagnosticId::NonConstCallThroughConstReceiver,
					DiagnosticSeverity::Error,
					SourceLocation::fromToken(callee_decl.identifier_token()),
					message,
					{});
			}
			const std::string message =
				std::string("member function '") +
				*member_name +
				"' cannot be called through a const receiver";
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::NonConstCallThroughConstReceiver,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(callee_decl.identifier_token()),
				message,
				{});
		}
		const bool normalized_call_expr = hasNormalizedAstNode(call_expr_node);
		if (hasDiagnosableAmbiguousReceiverMemberCall()) {
			const std::string message =
				std::string("Ambiguous member function overload for '") +
				std::string(callee_decl.identifier_token().value()) +
				"'";
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::AmbiguousMemberFunctionCall,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(callee_decl.identifier_token()),
				message,
				{});
		}

		const std::string_view call_name = call_info.qualified_name.isValid()
											   ? call_info.qualified_name.view()
											   : callee_decl.identifier_token().value();
		if (!call_info.is_indirect && normalized_call_expr) {
			FLASH_LOG_FORMAT(
				General,
				Debug,
				"Phase 1 compatibility fallback: sema-normalized direct call has no resolved target for '{}'",
				call_name);
		}
		for (const ASTNode& arg : *call_info.arguments) {
			buildOverloadResolutionArgType(arg, nullptr);
		}
		resolved_direct_call_table_.erase(call_key);
		journalPointerCacheWrite(call_key);
		return;
	}
	if (call_info.has_receiver &&
		!call_info.is_indirect &&
		call_info.function_declaration != nullptr &&
		call_info.function_declaration->parent_struct_name().empty()) {
		const TypeInfo* receiver_owner_type_info =
			tryResolveStructOwnerTypeInfoForExpression(call_info.receiver);
		bool has_visible_named_member = false;
		if (receiver_owner_type_info != nullptr &&
			receiver_owner_type_info->getStructInfo() != nullptr) {
			const std::optional<TypeSpecifierNode> receiver_arg_type =
				buildOverloadResolutionArgType(call_info.receiver, nullptr);
			const bool receiver_is_const =
				receiver_arg_type.has_value() && receiver_arg_type->is_const();
			const ConstAwareMemberCandidateSet member_candidates =
				collectConstAwareVisibleMemberFunctionCandidates(
					receiver_owner_type_info->getStructInfo(),
					func_decl->decl_node().identifier_token().handle(),
					receiver_is_const,
					true,
					[](const StructMemberFunction&,
					   const FunctionDeclarationNode&) {
						return true;
					});
			has_visible_named_member =
				!member_candidates.compatible.empty();
		}
		if (!has_visible_named_member) {
			const CallExprNode* pending_call =
				static_cast<const CallExprNode*>(call_key);
			queuePendingReceiverCallAnnotation(*pending_call);
			resolved_direct_call_table_.erase(call_key);
			journalPointerCacheWrite(call_key);
			return;
		}
	}
	auto localCallableReceiverIsConst = [&]() -> bool {
		if (call_info.has_receiver || call_info.is_indirect) {
			return false;
		}
		const StringHandle callee_name = callee_decl.identifier_token().handle();
		if (!callee_name.isValid()) {
			return false;
		}
		const CanonicalTypeId callee_type_id = lookupLocalType(callee_name);
		if (!callee_type_id) {
			return false;
		}
		const CanonicalTypeDesc& callee_desc = type_context_.get(callee_type_id);
		return (static_cast<uint8_t>(callee_desc.base_cv) &
				static_cast<uint8_t>(CVQualifier::Const)) != 0;
	};
	if (!call_info.has_receiver &&
		!call_info.is_indirect &&
		!func_decl->parent_struct_name().empty() &&
		!func_decl->is_static() &&
		!func_decl->is_const_member_function() &&
		localCallableReceiverIsConst()) {
		const std::string message =
			std::string("callable object '") +
			std::string(callee_decl.identifier_token().value()) +
			"' cannot call non-const operator() through a const receiver";
		throw makeStructuredCompileError(
			context_.diagnostics(),
			DiagnosticId::NonConstCallThroughConstReceiver,
			DiagnosticSeverity::Error,
			SourceLocation::fromToken(callee_decl.identifier_token()),
			message,
			{});
	}
	if (call_info.has_receiver &&
		!call_info.is_indirect &&
		!func_decl->parent_struct_name().empty() &&
		!func_decl->is_static() &&
		!func_decl->is_const_member_function()) {
		const std::optional<TypeSpecifierNode> receiver_arg_type =
			buildOverloadResolutionArgType(call_info.receiver, nullptr);
		if (receiver_arg_type.has_value() && receiver_arg_type->is_const()) {
			const std::string message =
				std::string("member function '") +
				std::string(callee_decl.identifier_token().value()) +
				"' cannot be called through a const receiver";
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::NonConstCallThroughConstReceiver,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(callee_decl.identifier_token()),
				message,
				{});
		}
	}

	// Phase 5 Slices B & C: if the selected call target is a lazily-registered
	// template member stub, materialize it here in sema so codegen's normal
	// struct visitor emits IR for the real body instead of relying on
	// codegen-side fallbacks. See `tryMaterializeLazyCallTarget` for details.
	func_decl = tryMaterializeLazyCallTarget(func_decl, call_info);
	const bool is_assignment_direct_call =
		func_decl != nullptr && func_decl->is_implicit() &&
		overloadableOperatorFromFunctionName(func_decl->decl_node().identifier_token().value()) == OverloadableOperator::Assign;
	if (is_assignment_direct_call) {
		// The declaration owner is authoritative; the receiver owner differs for
		// inherited or base-qualified calls such as derived.Base::operator=(other).
		const TypeId declaration_owner_type_id = canonicalOwnerTypeIdForDeclaration(*func_decl);
		TypeId receiver_owner_type_id{};
		if (call_info.has_receiver && !call_info.is_indirect) {
			if (const TypeInfo* receiver_owner = tryResolveStructOwnerTypeInfoForExpression(call_info.receiver)) {
				const CanonicalTypeImport imported = importCanonicalClassTypeInfo(requireFrontendContext().canonicalTypes(), *receiver_owner);
				if (imported.status == CanonicalTypeImportStatus::Supported) {
					receiver_owner_type_id = imported.type;
				}
			}
		}
		auto findMember = [&](const StructTypeInfo* owner_info) -> const StructMemberFunction* {
			if (owner_info == nullptr) {
				return nullptr;
			}
			for (const StructMemberFunction& member : owner_info->member_functions) {
				if (member.function_decl.is<FunctionDeclarationNode>() &&
					&member.function_decl.as<FunctionDeclarationNode>() == func_decl) {
					return &member;
				}
			}
			return nullptr;
		};
		auto publishForOwnerTypeId = [&](TypeId owner_type_id) {
			if (!owner_type_id) {
				return false;
			}
			const TypeInfo* owner_type = tryFindCanonicalOverloadClassTypeInfo(requireFrontendContext().canonicalTypes(), owner_type_id);
			const StructMemberFunction* member = owner_type != nullptr ? findMember(owner_type->getStructInfo()) : nullptr;
			if (member == nullptr) {
				return false;
			}
			markOdrUsedImplicitAssignment(owner_type_id, *member);
			return true;
		};
		bool published = publishForOwnerTypeId(declaration_owner_type_id);
		if (!published) {
			published = publishForOwnerTypeId(receiver_owner_type_id);
		}
		if (!published && !func_decl->parent_struct_name().empty()) {
			const StringHandle owner_name = StringTable::getOrInternStringHandle(func_decl->parent_struct_name());
			auto owner_it = getTypesByNameMap().find(owner_name);
			const StructTypeInfo* owner_info =
				(owner_it != getTypesByNameMap().end() && owner_it->second != nullptr) ? owner_it->second->getStructInfo() : nullptr;
			if (const StructMemberFunction* member = findMember(owner_info)) {
				const TypeId owner_type_id = structuralTypeIdForStruct(*owner_info);
				if (owner_type_id) {
					markOdrUsedImplicitAssignment(owner_type_id, *member);
					published = true;
				}
			}
		}
		if (!published) {
			throw InternalError("direct call ODR publication: selected implicit assignment is missing from its owning StructTypeInfo");
		}
	}

	const ResolvedFunctionQueryResult resolved_op_call_query = getResolvedOpCallQuery(call_key);
	const FunctionDeclarationNode* resolved_op_call = resolved_op_call_query.hasValue() ? resolved_op_call_query.function : nullptr;
	const bool cache_as_direct_call =
		!resolved_op_call &&
		func_decl != nullptr;
	if (cache_as_direct_call) {
		resolved_direct_call_table_[call_key] = func_decl;
	} else {
		resolved_direct_call_table_.erase(call_key);
	}
	journalPointerCacheWrite(call_key);

	annotateResolvedCallResultType(call_expr_node, *func_decl);
	annotateResolvedCallArgConversions(call_key, *call_info.arguments, *func_decl, context_description);
	ensureResolvedCallArgConversionsComplete(
		call_key,
		*call_info.arguments,
		*func_decl,
		context_description);
}


void SemanticAnalysis::tryAnnotateCallArgConversions(const CallExprNode& call_node) {
	tryAnnotateCallArgConversionsImpl(ASTNode(&call_node), CallInfo::from(call_node), &call_node, " in call argument");
}


void SemanticAnalysis::tryAnnotateConstructorCallArgConversions(const ConstructorCallNode& call_node) {
	// Get the type being constructed.
	const TypeSpecifierNode& type_spec = call_node.type_node();
	TypeSpecifierNode resolved_type_spec = type_spec;
	if (const MemberContext* member_context = getCurrentMemberContext();
		member_context &&
		member_context->type_index.is_valid()) {
		resolved_type_spec = resolveTypeSpecifierForSelfReference(type_spec, member_context->type_index);
	}
	const TypeInfo* type_info = tryGetTypeInfo(resolved_type_spec.type_index());
	if (!type_info && resolved_type_spec.token().handle().isValid()) {
		auto type_it = getTypesByNameMap().find(resolved_type_spec.token().handle());
		if (type_it != getTypesByNameMap().end()) {
			type_info = type_it->second;
		}
	}
	const StringHandle spelled_constructed_name = resolved_type_spec.token().handle();
	if (type_info) {
		TypeIndex alias_source_index = type_info->registeredTypeIndex().withCategory(type_info->typeEnum());
		if (!alias_source_index.is_valid()) {
			alias_source_index = type_info->type_index_.withCategory(type_info->typeEnum());
		}
		const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(alias_source_index);
		if (resolved_alias.terminal_type_info) {
			type_info = resolved_alias.terminal_type_info;
			if (resolved_alias.type_index.is_valid()) {
				resolved_type_spec.set_type_index(resolved_alias.type_index);
			} else {
				resolved_type_spec.set_type_index(type_info->registeredTypeIndex().withCategory(type_info->typeEnum()));
			}
		}
	}
	if (const MemberContext* member_context = getCurrentMemberContext();
		member_context &&
		member_context->type_index.is_valid()) {
		if (const TypeInfo* member_type_info = tryGetTypeInfo(member_context->type_index);
			member_type_info &&
			member_type_info->isTemplateInstantiation()) {
			StringHandle constructed_name = type_info ? type_info->name() : resolved_type_spec.token().handle();
			const std::string_view current_base_template_name =
				StringTable::getStringView(member_type_info->baseTemplateName());
			const bool terminal_name_matches =
				constructed_name.isValid() &&
				!current_base_template_name.empty() &&
				current_base_template_name == StringTable::getStringView(constructed_name);
			const bool spelled_name_matches =
				spelled_constructed_name.isValid() &&
				!current_base_template_name.empty() &&
				current_base_template_name == StringTable::getStringView(spelled_constructed_name);
			if (terminal_name_matches || spelled_name_matches) {
				type_info = member_type_info;
			}
		}
	}
	if (!type_info)
		return;
	const StructTypeInfo* struct_info = type_info->getStructInfo();
	if (!struct_info)
		return;
	if (call_node.isAggregateInitialization())
		return;

	const auto& arguments = call_node.arguments();
	size_t num_args = 0;
	arguments.visit([&](ASTNode) { num_args++; });
	if (num_args == 0 && struct_info->isDefaultConstructorDeleted()) {
		const auto resolution = resolve_constructor_overload(*struct_info, std::span<const TypeSpecifierNode>{}, true);
		const bool deleted_constructor_selected = resolution.selected_overload != nullptr && resolution.selected_overload->parameter_nodes().empty();
		if (deleted_constructor_selected || !struct_info->hasAnyConstructor()) {
			const std::string message = "Call to deleted constructor of '" + std::string(StringTable::getStringView(type_info->name())) + "'";
			throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::DeletedDefaultConstructorCall, DiagnosticSeverity::Error,
				SourceLocation::fromToken(call_node.called_from()), message, {});
		}
	}
	ASTNode first_argument;
	if (num_args == 1) {
		arguments.visit([&](ASTNode argument) {
			if (!first_argument.has_value()) {
				first_argument = argument;
			}
		});
		if (first_argument.is<ExpressionNode>()) {
			if (std::optional<TypeSpecifierNode> argument_type =
					buildOverloadResolutionArgType(first_argument, nullptr);
				argument_type.has_value() &&
				argument_type->runtime_pointer_depth() == 0 &&
				argument_type->category() == TypeCategory::Struct &&
				struct_info->own_type_index_.has_value() &&
				inferExpressionValueCategory(first_argument) != ValueCategory::PRValue &&
				(argument_type->type_index() == *struct_info->own_type_index_ ||
				 isLogicallySameStructType(argument_type->type_index(), *struct_info->own_type_index_))) {
				markOdrUsedSameTypeConstructor(*struct_info, inferExpressionValueCategory(first_argument) != ValueCategory::LValue, CVQualifier::None);
			}
		}
	}
	if (!struct_info->hasAnyConstructor())
		return;

	auto buildConstructorDiagnostic = [&](std::string_view prefix, size_t arg_count) {
		return std::string(
			StringBuilder()
				.append(prefix)
				.append(" for '")
				.append(StringTable::getStringView(type_info->name()))
				.append("' with ")
				.append(arg_count)
				.append(" argument(s)")
				.commit());
	};
	const bool is_brace_init_call = call_node.called_from().value() == std::string_view{"{"};

	// Resolve the matching constructor via overload resolution.
	std::vector<TypeSpecifierNode> arg_types;
	std::vector<CanonicalTypeId> inferred_arg_type_ids;
	arg_types.reserve(num_args);
	inferred_arg_type_ids.reserve(num_args);
	arguments.visit([&](ASTNode arg) {
		// Classification: constructor-overload bridge. Prefer sema-owned argument
		// inference first; keep parser fallback only for the remaining lookup facts
		// that sema does not yet mirror locally.
		CanonicalTypeId inferred_arg_type_id{};
		auto arg_type_opt = buildOverloadResolutionArgType(arg, &inferred_arg_type_id);
		FLASH_LOG_FORMAT(Types, Trace, "tryAnnotateCtorArgConversion: ctor='{}' arg_type={} arg_cat={}",
			StringTable::getStringView(type_info->name()),
			arg_type_opt.has_value() ? "ok" : "nullopt",
			arg_type_opt.has_value() ? static_cast<int>(arg_type_opt->category()) : -1);
		if (!arg_type_opt.has_value()) {
			arg_types.clear();
			inferred_arg_type_ids.clear();
			return;
		}
		arg_types.push_back(std::move(*arg_type_opt));
		inferred_arg_type_ids.push_back(inferred_arg_type_id);
	});
	if (arg_types.size() != num_args) {
		if (const ConstructorDeclarationNode* unique_arity_ctor = resolveUniqueArityConstructor(*struct_info, num_args)) {
			call_node.set_resolved_constructor(unique_arity_ctor);
		}
		return;
	}
	const ConstructorDeclarationNode* same_type_ctor = nullptr;
	if (num_args == 1 && first_argument.is<ExpressionNode>()) {
		same_type_ctor = selectAndDiagnoseSameTypeConstructor(
			*struct_info, first_argument, arg_types.front(), call_node.called_from());
	}

	// skip_implicit=true: avoid false ambiguity between an explicit copy/move
	// ctor and a compiler-generated implicit one with the same signature.
	auto resolution = resolve_constructor_overload_using_conversion(*struct_info, arg_types, ConstructorCandidates::ExcludeImplicitCopyMove, arguments,
		[this](const TypeSpecifierNode& arg, const TypeSpecifierNode& param, const ASTNode* node) {
			return buildCallArgumentConversion(arg, param, node);
		});
	bool template_ctor_ambiguous = false;
	resolution.selected_overload = parser().templateEngine().materializeMatchingConstructorTemplate(
		struct_info->getName(), *struct_info, arg_types, resolution.selected_overload,
		template_ctor_ambiguous, TemplateEngine::ConstructorArgumentValidation::AlreadyRanked);
	if (template_ctor_ambiguous) {
		resolution.is_ambiguous = true;
	} else if (resolution.selected_overload != nullptr) {
		resolution.is_ambiguous = false;
	}
	// Type-based selection is authoritative when every argument carries a
	// concrete type. Only when a dependent/unresolved argument type prevented
	// ranking may the unique-arity fallback recover the constructor.
	if (!resolution.selected_overload && !resolution.is_ambiguous &&
		hasIncompleteConstructorArgumentTypes(arg_types)) {
		resolution.selected_overload = resolveUniqueArityConstructor(*struct_info, num_args);
	}
	// ExcludeImplicitCopyMove deliberately drops compiler-generated special
	// members; a first-declaration defaulted copy/move carries the same flag
	// even though it is a user-declared candidate. The sema-owned same-type
	// view already ranked those declarations, so recover its winner here.
	if (!resolution.selected_overload && !resolution.is_ambiguous && same_type_ctor != nullptr) {
		resolution.selected_overload = same_type_ctor;
	}
	resolution.selected_overload = ensureSelectedConstructorMaterialized(*struct_info, resolution.selected_overload);
	if (resolution.is_ambiguous) {
		throw makeStructuredCompileError(
			context_.diagnostics(),
			DiagnosticId::AmbiguousConstructorCall,
			DiagnosticSeverity::Error,
			SourceLocation::fromToken(call_node.called_from()),
			"Ambiguous constructor call",
			{});
	}
	// Sema owns constructor selection for brace initializers and for
	// sema-normalized functional casts rejected by the canonical deduced-
	// parameter authority; diagnose here instead of leaving an unresolved call
	// for IR conversion.
	const bool require_constructor_match = struct_info->hasUserDefinedConstructor() &&
		(is_brace_init_call || hasCanonicalRejectedCtorTemplate(*struct_info, arg_types));
	if (!resolution.selected_overload) {
		if (require_constructor_match) {
			const std::string message = buildConstructorDiagnostic("No matching constructor", num_args);
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::NoMatchingConstructor,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(call_node.called_from()),
				message,
				{});
		}
		return;
	}
	call_node.set_resolved_constructor(resolution.selected_overload);

	const auto& ctor_params = resolution.selected_overload->parameter_nodes();
	auto& ref_bindings = call_ref_bindings_[&call_node];
	journalPointerCacheWrite(&call_node);
	ref_bindings.clear();
	ref_bindings.resize(std::min(num_args, ctor_params.size()));

	// Annotate each argument where its type differs from the parameter type.
	size_t i = 0;
	arguments.visit([&](ASTNode arg) {
		if (i >= ctor_params.size()) {
			++i;
			return;
		}
		if (!arg.is<ExpressionNode>()) {
			++i;
			return;
		}

		const ASTNode& param_node = ctor_params[i];
		if (!param_node.is<DeclarationNode>()) {
			++i;
			return;
		}
		const ASTNode param_type_node = param_node.as<DeclarationNode>().type_node();
		if (!param_type_node.has_value() || !param_type_node.is<TypeSpecifierNode>()) {
			++i;
			return;
		}

		const TypeSpecifierNode& param_type = param_type_node.as<TypeSpecifierNode>();
		if (param_type.is_reference() || param_type.is_rvalue_reference()) {
			if (auto binding = buildCallArgReferenceBinding(arg, param_type, " in constructor argument")) {
				ref_bindings[i] = *binding;
			}
			++i;
			return;
		}
		const CanonicalTypeId param_type_id = canonicalizeType(param_type_node.as<TypeSpecifierNode>());
		const CanonicalTypeId arg_type_id = inferred_arg_type_ids[i];
		if (arg_type_id && canonical_types_match(arg_type_id, param_type_id)) {
			++i;
			return;
		}
		if (!tryAnnotateCopyInitConvertingConstructor(
				arg,
				param_type_id,
				" in constructor argument",
				arg_type_id)) {
			tryAnnotateConversionByTypeId(arg, param_type_id, arg_type_id);
		}
		diagnoseScopedEnumConversion(arg, param_type_id, " in constructor argument", arg_type_id);
		++i;
	});
}

void SemanticAnalysis::tryAnnotateNewExpressionConstructorArgConversions(const NewExpressionNode& new_expression) {
	if (new_expression.is_array() || new_expression.constructor_args().empty() || !new_expression.type_node().is<TypeSpecifierNode>()) {
		return;
	}
	const TypeSpecifierNode& type_spec = new_expression.type_node().as<TypeSpecifierNode>();
	const TypeInfo* type_info = tryGetTypeInfo(type_spec.type_index());
	if (!type_info && type_spec.token().handle().isValid()) {
		const auto type_it = getTypesByNameMap().find(type_spec.token().handle());
		if (type_it != getTypesByNameMap().end()) {
			type_info = type_it->second;
		}
	}
	const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr;
	if (!struct_info || !struct_info->hasUserDefinedConstructor()) {
		return;
	}

	const CanonicalTypeImport target = importCanonicalClassTypeInfo(requireFrontendContext().canonicalTypes(), *type_info);
	std::vector<ASTNode> arguments;
	arguments.reserve(new_expression.constructor_args().size());
	for (const ASTNode& argument : new_expression.constructor_args()) {
		arguments.push_back(argument);
	}
	tryAnnotateConstructorArgReferenceBindings(target.status == CanonicalTypeImportStatus::Supported ? target.type : TypeId{},
		*struct_info, arguments, &new_expression, " in new-expression argument", true);
}

const ConstructorDeclarationNode* SemanticAnalysis::tryAnnotateConstructorArgReferenceBindings(TypeId target_type,
	const StructTypeInfo& compatibility_struct_info, std::span<const ASTNode> arguments, const void* binding_key, const char* context_description,
	bool skip_implicit) {
	if (arguments.empty() || binding_key == nullptr) {
		return nullptr;
	}
	// Canonical identity selects the declaration bridge; unsupported class imports
	// retain the existing declaration source until those families are representable.
	const TypeInfo* target_type_info = target_type
		? tryFindCanonicalOverloadClassTypeInfo(requireFrontendContext().canonicalTypes(), target_type) : nullptr;
	const StructTypeInfo* target_struct_info = target_type ? (target_type_info ? target_type_info->getStructInfo() : nullptr)
		: &compatibility_struct_info;
	if (!target_struct_info) {
		return nullptr;
	}
	const StructTypeInfo& struct_info = *target_struct_info;
	if (arguments.size() == 1 && arguments.front().is<ExpressionNode>()) {
		// Direct one-argument construction from the same class uses the implicit
		// same-type constructor even when overload resolution skips implicit
		// candidates. Record the ODR use before resolution can return early.
		if (std::optional<TypeSpecifierNode> argument_type =
				buildOverloadResolutionArgType(arguments.front(), nullptr);
			argument_type.has_value() &&
			argument_type->runtime_pointer_depth() == 0 &&
			argument_type->category() == TypeCategory::Struct &&
			struct_info.own_type_index_.has_value() &&
			inferExpressionValueCategory(arguments.front()) != ValueCategory::PRValue &&
			(argument_type->type_index() == *struct_info.own_type_index_ ||
			 isLogicallySameStructType(argument_type->type_index(), *struct_info.own_type_index_))) {
			markOdrUsedSameTypeConstructor(struct_info, inferExpressionValueCategory(arguments.front()) != ValueCategory::LValue, CVQualifier::None);
		}
	}
	std::vector<TypeSpecifierNode> arg_types;
	arg_types.reserve(arguments.size());
	for (const ASTNode& arg : arguments) {
		if (!arg.is<ExpressionNode>()) {
			return nullptr;
		}
		auto arg_type = buildOverloadResolutionArgType(arg, nullptr);
		if (!arg_type.has_value()) {
			return nullptr;
		}
		arg_types.push_back(std::move(*arg_type));
	}

	const auto candidates = skip_implicit ? ConstructorCandidates::ExcludeImplicitCopyMove : ConstructorCandidates::IncludeImplicitCopyMove;
	auto resolution = resolve_constructor_overload_using_conversion(struct_info, arg_types, candidates, arguments,
		[this](const TypeSpecifierNode& arg, const TypeSpecifierNode& param, const ASTNode* node) {
			return buildCallArgumentConversion(arg, param, node);
		});
	bool template_ctor_ambiguous = false;
	resolution.selected_overload = parser().templateEngine().materializeMatchingConstructorTemplate(struct_info.getName(),
		struct_info, arg_types, resolution.selected_overload, template_ctor_ambiguous, TemplateEngine::ConstructorArgumentValidation::AlreadyRanked);
	if (template_ctor_ambiguous) {
		resolution.is_ambiguous = true;
	} else if (resolution.selected_overload) {
		resolution.is_ambiguous = false;
	}
	if (!resolution.is_ambiguous && !resolution.selected_overload && arg_types.size() == 1 &&
		struct_info.own_type_index_.has_value() && arg_types.front().category() == TypeCategory::Struct &&
		(arg_types.front().type_index() == *struct_info.own_type_index_ ||
			isLogicallySameStructType(arg_types.front().type_index(), *struct_info.own_type_index_)) &&
		sameTypeVolatileSourceHasNoViableCandidate(struct_info, arg_types.front().cv_qualifier(), inferExpressionValueCategory(arguments.front()))) {
		throwNoMatchingSameTypeConstructor(context_, struct_info, FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(arguments.front()).value_or(Token{}));
	}
	if (resolution.is_ambiguous || !resolution.selected_overload) {
		return nullptr;
	}
	const ConstructorDeclarationNode* selected_ctor = ensureSelectedConstructorMaterialized(struct_info, resolution.selected_overload);
	if (!selected_ctor) {
		return nullptr;
	}

	const auto& parameters = selected_ctor->parameter_nodes();
	bool same_type_argument = false;
	if (arg_types.size() == 1) {
		const TypeSpecifierNode& argument_type = arg_types.front();
		same_type_argument = argument_type.runtime_pointer_depth() == 0 && argument_type.category() == TypeCategory::Struct &&
			struct_info.own_type_index_.has_value() && (argument_type.type_index() == *struct_info.own_type_index_ ||
			 isLogicallySameStructType(argument_type.type_index(), *struct_info.own_type_index_));
	}
	const bool elided_same_type_prvalue = same_type_argument && inferExpressionValueCategory(arguments.front()) == ValueCategory::PRValue;
	if (!elided_same_type_prvalue) {
		markOdrUsedImplicitSpecialMember(struct_info, *selected_ctor);
	}
	// A same-type glvalue initializer needs its selected constructor in the
	// ExprId arena; the initializer node itself has no stable id. Prvalues keep
	// their elision and publish nothing here.
	if (same_type_argument && !elided_same_type_prvalue && arguments.front().is<ExpressionNode>() &&
		getPublishedInitializerConstructor(arguments.front()) != selected_ctor) {
		TypeSpecifierNode argument_type = arg_types.front();
		argument_type.set_reference_qualifier(ReferenceQualifier::None);
		const CanonicalTypeId source_type_id = canonicalizeType(argument_type);
		const ValueCategory source_category = inferExpressionValueCategory(arguments.front());
		const SemanticConstructorSelectionDetails details = makeConstructorSelectionDetails(*selected_ctor, source_category, ConversionRank::ExactMatch,
			false, 0, false, false, false);
		ImplicitCastInfo ctor_selection;
		ctor_selection.source_type_id = source_type_id;
		ctor_selection.target_type_id = source_type_id;
		ctor_selection.cast_kind = StandardConversionKind::UserDefined;
		ctor_selection.value_category_after = ValueCategory::PRValue;
		ctor_selection.selected_constructor = selected_ctor;
		allocateCastInfo(ctor_selection);
		publishInitializerConstructor(arguments.front(), details, source_type_id, source_type_id, source_category, structuralTypeIdForStruct(struct_info),
			SourceLocation::fromToken(FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(arguments.front()).value_or(Token{})));
	}
	auto& ref_bindings = call_ref_bindings_[binding_key];
	journalPointerCacheWrite(binding_key);
	ref_bindings.clear();
	ref_bindings.resize(std::min(arguments.size(), parameters.size()));
	for (size_t i = 0; i < ref_bindings.size(); ++i) {
		if (!parameters[i].is<DeclarationNode>()) {
			continue;
		}
		const TypeSpecifierNode& param_type = parameters[i].as<DeclarationNode>().type_specifier_node();
		if (param_type.is_reference() || param_type.is_rvalue_reference()) {
			if (auto binding = buildCallArgReferenceBinding(arguments[i], param_type, context_description)) {
				ref_bindings[i] = *binding;
			}
		}
	}
	return selected_ctor;
}

const ConstructorDeclarationNode* SemanticAnalysis::ensureSelectedConstructorMaterialized(
	const StructTypeInfo& struct_info,
	const ConstructorDeclarationNode* ctor) {
	if (!ctor || ctor->is_materialized() || ctor->is_implicit()) {
		return ctor;
	}

	// Phase 5 Slice G: the constructor was selected by overload resolution
	// (see `tryMaterializeLazyConstructorTarget`-style call sites), so it is
	// ODR-used. Ctors have no const/non-const variants, so the precise
	// `is_const=false` marker captures the full overload set.
	LazyMemberInstantiationRegistry::getInstance().markOdrUsed(
		LazyMemberKey::exact(
			struct_info.getName(),
			*ctor));
	// Constructors are never const-qualified members; use is_const = false.
	auto instantiated = ensureMemberFunctionMaterialized(
		struct_info.getName(), *ctor);
	if (!instantiated.has_value() || !instantiated->is<ConstructorDeclarationNode>()) {
		return ctor;
	}

	return &instantiated->as<ConstructorDeclarationNode>();
}

void SemanticAnalysis::markResolvedOperatorOverloadOdrUsed(const StructMemberFunction& member_overload) {
	markResolvedOperatorOverloadOdrUsed(member_overload, TypeId{});
}

void SemanticAnalysis::markResolvedOperatorOverloadOdrUsed(
	const StructMemberFunction& member_overload, TypeId owner_type_id) {
	if (!member_overload.function_decl.is<FunctionDeclarationNode>())
		return;
	const auto& fdecl = member_overload.function_decl.as<FunctionDeclarationNode>();
	const std::string_view parent_sv = fdecl.parent_struct_name();
	if (!parent_sv.empty()) {
		StringHandle struct_name = StringTable::getOrInternStringHandle(parent_sv);
		if (struct_name.isValid()) {
			LazyMemberInstantiationRegistry::getInstance().markOdrUsed(LazyMemberKey::exact(struct_name, fdecl));
		}
	}
	if (fdecl.is_implicit()) {
		const TypeId resolved_owner = owner_type_id ? owner_type_id : canonicalOwnerTypeIdForDeclaration(fdecl);
		if (resolved_owner) {
			markOdrUsedImplicitAssignment(resolved_owner, member_overload);
		}
	}
}

namespace {
const ASTNode* findConcreteOwnerMemberByLazyRegistryKey(
	StringHandle owner_name,
	StringHandle registry_key) {
	if (auto owner_it = getTypesByNameMap().find(owner_name);
		owner_it != getTypesByNameMap().end() && owner_it->second != nullptr) {
		if (const StructTypeInfo* struct_info = owner_it->second->getStructInfo()) {
			for (const StructMemberFunction& member_function : struct_info->member_functions) {
				if (getLazyMemberRegistryKey(member_function.function_decl) == registry_key) {
					return &member_function.function_decl;
				}
			}
		}
	}
	return nullptr;
}
} // namespace

std::optional<ASTNode> SemanticAnalysis::ensureMemberFunctionMaterialized(
	StringHandle struct_name,
	const FunctionDeclarationNode& function_decl) {
	if (!struct_name.isValid()) {
		return std::nullopt;
	}

	const LazyMemberKey member_key = LazyMemberKey::exact(struct_name, function_decl);
	auto instantiated = parser().templateEngine().instantiateLazyMemberIfNeeded(
		member_key);
	if (instantiated.has_value()) {
		parser().normalizePendingSemanticRoots();
	}

	// A prior semantic action may already have consumed the lazy registry entry.
	// Refresh through the concrete owner's exact declaration key so callers never
	// retain the shared template-pattern node after its body is materialized.
	if (const ASTNode* concrete_member = findConcreteOwnerMemberByLazyRegistryKey(
			struct_name,
			member_key.exact_registry_key)) {
		return *concrete_member;
	}
	return instantiated;
}

std::optional<ASTNode> SemanticAnalysis::ensureMemberFunctionMaterialized(
	StringHandle struct_name,
	const ConstructorDeclarationNode& ctor_decl) {
	if (!struct_name.isValid()) {
		return std::nullopt;
	}

	auto instantiated = parser().templateEngine().instantiateLazyMemberIfNeeded(
		LazyMemberKey::exact(struct_name, ctor_decl));
	if (!instantiated.has_value()) {
		return std::nullopt;
	}
	parser().normalizePendingSemanticRoots();
	return instantiated;
}

std::optional<ASTNode> SemanticAnalysis::ensureMemberFunctionMaterialized(
	StringHandle struct_name,
	StringHandle member_name,
	std::optional<bool> is_const_member) {
	if (!struct_name.isValid() || !member_name.isValid()) {
		return std::nullopt;
	}

	if (!is_const_member.has_value()) {
		std::optional<ASTNode> first_materialized;
		if (std::optional<ASTNode> non_const_instantiated =
				ensureMemberFunctionMaterialized(struct_name, member_name, false)) {
			first_materialized = non_const_instantiated;
		}
		if (std::optional<ASTNode> const_instantiated =
				ensureMemberFunctionMaterialized(struct_name, member_name, true);
			const_instantiated.has_value() && !first_materialized.has_value()) {
			first_materialized = const_instantiated;
		}
		return first_materialized;
	}

	// Resolve a matching lazy-member entry. getLazyMemberInfo returns nullopt
	// when nothing is registered or the entry was already marked instantiated,
	// so no separate needsInstantiation pre-check is needed.
	LazyMemberKey query_key = LazyMemberKey::exact(struct_name, member_name, *is_const_member);
	auto instantiated = parser().templateEngine().instantiateLazyMemberIfNeeded(query_key);
	if (!instantiated.has_value()) {
		return std::nullopt;
	}
	parser().normalizePendingSemanticRoots();
	return instantiated;
}

bool SemanticAnalysis::tryInstantiateLazyStaticMember(
	StringHandle struct_name,
	StringHandle member_name) {
	if (!struct_name.isValid() || !member_name.isValid()) {
		throw InternalError(
			"SemanticAnalysis::tryInstantiateLazyStaticMember requires valid struct_name and member_name");
	}
	return parser().templateEngine().instantiateLazyStaticMember(struct_name, member_name);
}

size_t SemanticAnalysis::drainLazyMemberRegistry() {
	// Phase 5 lazy-member fixpoint: sema owns the pre-codegen lazy-member drain by
	// draining only the members that semantic analysis explicitly marked as
	// ODR-used. That keeps SFINAE/decltype-only registry entries dormant while
	// guaranteeing that any body codegen can reach has already been
	// materialized and sema-normalized through `ensureMemberFunctionMaterialized`
	// plus `normalizeTopLevelNode`.
	//
	// We deliberately do NOT drain the entire lazy registry: some registered
	// entries correspond to template instantiations that were touched only in
	// SFINAE / decltype contexts. Eagerly materializing them here would
	// synthesize bodies that reference uncallable overloads and break linking,
	// so the drain remains ODR-use driven rather than "materialize everything".
	auto& lazy_registry = LazyMemberInstantiationRegistry::getInstance();
	size_t total_materialized = 0;

	// Phase 5 Slice G: materialize any still-lazy members
	// whose key is explicitly marked as ODR-used by sema annotation sites
	// (see `LazyMemberInstantiationRegistry::markOdrUsed`). Because
	// SFINAE-probed instantiations never pass through the sema sites that call
	// `markOdrUsed`, their ODR-use bit stays false and they are safely skipped
	// here, preserving the ODR-use-only invariant documented above.
	//
	// Wrap in a fixpoint loop: materializing a body
	// may register new lazy entries and may mark additional members as
	// ODR-used (e.g., a newly-substituted body selects a call target via
	// sema annotation before codegen runs).
	while (true) {
		auto snapshot = lazy_registry.snapshotOdrUsedLazyEntries();
		if (snapshot.empty()) {
			break;
		}
		size_t before = total_materialized;
		for (const auto& entry : snapshot) {
			// Re-check needsInstantiation because a prior iteration may
			// have already materialized this key (e.g., transitively via
			// another member's body).
			if (!lazy_registry.needsInstantiation(
					LazyMemberKey::exact(
						entry.instantiated_owner_name,
						entry.member_name,
						entry.is_const_method,
						entry.registry_key))) {
				continue;
			}
			auto result = parser().templateEngine().instantiateLazyMemberIfNeeded(
				LazyMemberKey::exact(
					entry.instantiated_owner_name,
					entry.member_name,
					entry.is_const_method,
					entry.registry_key));
			if (result.has_value()) {
				++total_materialized;
				parser().normalizePendingSemanticRoots();
				// Same rationale as the AST-walk pass: annotate the freshly-
				// substituted body so its internal calls route through
				// `markOdrUsed` and get picked up by the next fixpoint iteration
				// rather than ending up as codegen-time forwarder residuals.
				normalizeTopLevelNode(*result);
			}
		}
		if (total_materialized == before) {
			break;
		}
	}

	return total_materialized;
}

void SemanticAnalysis::tryAnnotateParenClassTargetConversion(const InitializerListNode& init_list, const TypeSpecifierNode& target_type) {
	if (target_type.category() != TypeCategory::Struct || !init_list.is_paren_init() || init_list.resolved_constructor()) {
		return;
	}
	const auto& initializers = init_list.initializers();
	if (initializers.size() != 1 || !initializers.front().is<ExpressionNode>()) {
		return;
	}
	const TypeInfo* target_type_info = tryGetTypeInfo(target_type.type_index());
	const StructTypeInfo* target_struct_info = target_type_info ? target_type_info->getStructInfo() : nullptr;
	if (target_struct_info && target_struct_info->hasAnyConstructor()) {
		return;
	}
	const ASTNode& initializer = initializers.front();
	tryAnnotateExplicitConversionByTypeId(initializer, initializer, target_type);
}

void SemanticAnalysis::tryAnnotateInitListConstructorArgs(
	const InitializerListNode& init_list,
	const StructTypeInfo& struct_info,
	const TypeSpecifierNode& target_type,
	const Token& declaration_token) {
	const auto& initializers = init_list.initializers();

	// Build argument types for overload resolution.
	// Mirror the codegen path: call adjust_argument_type_for_overload_resolution
	// so that lvalue arguments prefer reference overloads, and use skip_implicit=true
	// to avoid false ambiguity between explicit and implicit copy/move ctors.
	std::vector<TypeSpecifierNode> arg_types;
	std::vector<CanonicalTypeId> inferred_arg_type_ids;
	arg_types.reserve(initializers.size());
	inferred_arg_type_ids.reserve(initializers.size());
	for (size_t arg_idx = 0; arg_idx < initializers.size(); ++arg_idx) {
		const ASTNode& arg = initializers[arg_idx];
		// Classification: constructor-overload bridge for braced initialization.
		// This now shares the same sema-first argument typing path as ordinary
		// constructor calls.
		CanonicalTypeId inferred_arg_type_id{};
		auto arg_type_opt = buildOverloadResolutionArgType(arg, &inferred_arg_type_id);
		if (!arg_type_opt.has_value()) {
			// Preserve the post-loop unique-arity recovery path for cases where sema
			// cannot infer every overload-resolution argument type yet.
			arg_types.clear();
			inferred_arg_type_ids.clear();
			break;
		}
		arg_types.push_back(std::move(*arg_type_opt));
		inferred_arg_type_ids.push_back(inferred_arg_type_id);
	}
	if (arg_types.size() != initializers.size()) {
		if (const ConstructorDeclarationNode* unique_arity_ctor = resolveUniqueArityConstructor(struct_info, initializers.size())) {
			init_list.set_resolved_constructor(unique_arity_ctor);
		}
		return;
	}

	auto try_select_same_type_ctor = [&]() -> const ConstructorDeclarationNode* {
		if (arg_types.size() != 1) {
			return nullptr;
		}

		TypeIndex target_struct_type_index{};
		if (const TypeInfo* target_type_info = findTypeByName(struct_info.getName())) {
			target_struct_type_index = target_type_info->registeredTypeIndex();
		}
		if (!target_struct_type_index.is_valid()) {
			return nullptr;
		}

		TypeSpecifierNode source_type = arg_types.front();
		source_type.set_reference_qualifier(ReferenceQualifier::None);
		if (source_type.category() != TypeCategory::Struct ||
			source_type.type_index() != target_struct_type_index) {
			return nullptr;
		}

		const Token source_token = FlashCpp::detail::ConstraintSubsumption::tryGetSourceToken(initializers.front()).value_or(Token{});
		return selectAndDiagnoseSameTypeConstructor(struct_info, initializers.front(), arg_types.front(), source_token);
	};

	if (const ConstructorDeclarationNode* same_type_ctor = try_select_same_type_ctor()) {
		init_list.set_resolved_constructor(same_type_ctor);
		return;
	}

	auto resolution = resolve_constructor_overload_using_conversion(struct_info, arg_types, ConstructorCandidates::ExcludeImplicitCopyMove, initializers,
		[this](const TypeSpecifierNode& arg, const TypeSpecifierNode& param, const ASTNode* node) {
			return buildCallArgumentConversion(arg, param, node);
		});
	bool template_ctor_ambiguous = false;
	resolution.selected_overload = parser().templateEngine().materializeMatchingConstructorTemplate(
		struct_info.getName(),
		struct_info,
		arg_types,
		resolution.selected_overload,
		template_ctor_ambiguous, TemplateEngine::ConstructorArgumentValidation::AlreadyRanked);
	if (template_ctor_ambiguous) {
		resolution.is_ambiguous = true;
	}
	if (!resolution.selected_overload && !resolution.is_ambiguous &&
		hasIncompleteConstructorArgumentTypes(arg_types)) {
		if (const ConstructorDeclarationNode* unique_arity_ctor =
				resolveUniqueArityConstructor(struct_info, initializers.size())) {
			init_list.set_resolved_constructor(unique_arity_ctor);
			return;
		}
	}
	if (resolution.is_ambiguous) {
		throw makeStructuredCompileError(
			context_.diagnostics(),
			DiagnosticId::AmbiguousConstructorCall,
			DiagnosticSeverity::Error,
			SourceLocation::fromToken(declaration_token),
			"Ambiguous constructor call",
			{});
	}
	resolution.selected_overload = ensureSelectedConstructorMaterialized(struct_info, resolution.selected_overload);
	if (!resolution.selected_overload) {
		if (!resolution.has_match && init_list.is_paren_init() && initializers.size() == 1 &&
			initializers[0].is<ExpressionNode>()) {
			const ASTNode& initializer = initializers[0];
			const ExpressionNode& initializer_expression = initializer.as<ExpressionNode>();
			const CanonicalTypeId target_type_id = canonicalizeType(target_type);
			auto has_exact_target_conversion = [&]() {
				const auto slot = getSlotBySyntaxHandle(&initializer_expression);
				if (!slot.has_value() || !slot->has_cast()) {
					return false;
				}
				const ImplicitCastInfo& cast_info = castInfoTable()[slot->cast_info_index.value - 1];
				if (cast_info.cast_kind != StandardConversionKind::UserDefined ||
					cast_info.target_type_id != target_type_id || cast_info.selected_conversion_function == nullptr ||
					cast_info.trailing_standard_conversion != StandardConversionKind::None) {
					return false;
				}
				const TypeSpecifierNode& return_type = cast_info.selected_conversion_function->decl_node().type_specifier_node();
				return return_type.category() == TypeCategory::Struct && return_type.runtime_pointer_depth() == 0 &&
					!return_type.is_reference() && !return_type.is_rvalue_reference() && canonicalizeType(return_type) == target_type_id;
			};
			if (has_exact_target_conversion() ||
				(tryAnnotateExplicitConversionByTypeId(initializer, initializer, target_type) && has_exact_target_conversion())) {
				return;
			}
		}
		// No constructor matched — restore the old scoped-enum diagnostic.
		// If any argument is a scoped enum that couldn't be implicitly converted,
		// find the closest ctor by arity and diagnose the bad arg against its
		// parameter type so the user gets a clear "use static_cast" message.
		auto arity_res = resolve_constructor_overload_arity(struct_info, initializers.size(), true);
		const ConstructorDeclarationNode* closest_ctor = arity_res.selected_overload;
		for (size_t i = 0; i < initializers.size(); ++i) {
			const ASTNode& arg = initializers[i];
			if (!arg.is<ExpressionNode>())
				continue;
			const CanonicalTypeId arg_type_id = inferred_arg_type_ids[i];
			if (!arg_type_id)
				continue;
			const CanonicalTypeDesc& arg_desc = type_context_.get(arg_type_id);
			if (arg_desc.category() != TypeCategory::Enum)
				continue;
			const TypeInfo* arg_type_info = tryGetTypeInfo(arg_desc.type_index);
			if (!arg_type_info)
				continue;
			const EnumTypeInfo* ei = arg_type_info->getEnumInfo();
			if (!ei || !ei->is_scoped)
				continue;
			// Found a scoped enum arg that caused the no-match.
			// Use the parameter type from the closest arity match for a precise error message.
			if (closest_ctor) {
				const auto& params = closest_ctor->parameter_nodes();
				if (i < params.size() && params[i].is<DeclarationNode>()) {
					const ASTNode& param_type_node = params[i].as<DeclarationNode>().type_node();
					if (param_type_node.is<TypeSpecifierNode>()) {
						const CanonicalTypeId param_type_id = canonicalizeType(param_type_node.as<TypeSpecifierNode>());
						diagnoseScopedEnumConversion(arg, param_type_id, " in constructor argument", arg_type_id);
					}
				}
			} else {
				// No arity match at all; diagnose against the first constructor parameter we can find.
				throw makeStructuredCompileError(
					context_.diagnostics(), DiagnosticId::ScopedEnumImplicitConversion,
					DiagnosticSeverity::Error, SourceLocation(),
					"cannot implicitly convert from scoped enum '" +
						std::string(StringTable::getStringView(ei->name)) +
						"' in constructor argument; use static_cast",
					{});
			}
		}
		if (struct_info.hasUserDeclaredConstructor()) {
			const std::string message = std::string(
				StringBuilder()
					.append("No matching constructor for direct initialization of '")
					.append(StringTable::getStringView(struct_info.getName()))
					.append("' with ")
					.append(initializers.size())
					.append(" argument(s)")
					.commit());
			throw makeStructuredCompileError(
				context_.diagnostics(),
				DiagnosticId::NoMatchingConstructor,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(declaration_token),
				message,
				{});
		}
		return;
	}

	init_list.set_resolved_constructor(resolution.selected_overload);

	const auto& ctor_params = resolution.selected_overload->parameter_nodes();
	auto& ref_bindings = call_ref_bindings_[&init_list];
	journalPointerCacheWrite(&init_list);
	ref_bindings.clear();
	ref_bindings.resize(initializers.size());

	for (size_t i = 0; i < initializers.size() && i < ctor_params.size(); ++i) {
		const ASTNode& arg = initializers[i];
		if (!arg.is<ExpressionNode>())
			continue;

		const ASTNode& param_node = ctor_params[i];
		if (!param_node.is<DeclarationNode>())
			continue;
		const ASTNode param_type_node = param_node.as<DeclarationNode>().type_node();
		if (!param_type_node.has_value() || !param_type_node.is<TypeSpecifierNode>())
			continue;

		const TypeSpecifierNode& param_type = param_type_node.as<TypeSpecifierNode>();
		if (param_type.is_reference() || param_type.is_rvalue_reference()) {
			if (auto binding = buildCallArgReferenceBinding(arg, param_type, " in constructor argument")) {
				ref_bindings[i] = *binding;
			}
			continue;
		}
		const CanonicalTypeId param_type_id = canonicalizeType(param_type_node.as<TypeSpecifierNode>());
		const CanonicalTypeId arg_type_id = inferred_arg_type_ids[i];
		FLASH_LOG(General, Debug, "SemanticAnalysis: init-list arg param_type=", param_type_id.value, " arg_type=", arg_type_id.value, " match=", (arg_type_id && canonical_types_match(arg_type_id, param_type_id)));
		if (arg_type_id && canonical_types_match(arg_type_id, param_type_id))
			continue;
		if (!tryAnnotateCopyInitConvertingConstructor(
				arg,
				param_type_id,
				" in constructor argument",
				arg_type_id)) {
			tryAnnotateConversionByTypeId(arg, param_type_id, arg_type_id);
		}
		diagnoseScopedEnumConversion(arg, param_type_id, " in constructor argument", arg_type_id);
	}
}

const ConstructorDeclarationNode* SemanticAnalysis::selectAndDiagnoseSameTypeConstructor(const StructTypeInfo& struct_info, const ASTNode& init_expr,
	const TypeSpecifierNode& source_type, const Token& source_token) {
	TypeIndex target_struct_type_index{};
	if (const TypeInfo* target_type_info = findTypeByName(struct_info.getName())) {
		target_struct_type_index = target_type_info->registeredTypeIndex();
	}
	if (!target_struct_type_index.is_valid()) {
		return nullptr;
	}

	const bool source_is_xvalue = source_type.is_rvalue_reference();
	TypeSpecifierNode unqualified_source_type = source_type;
	unqualified_source_type.set_reference_qualifier(ReferenceQualifier::None);
	if (unqualified_source_type.category() != TypeCategory::Struct ||
		unqualified_source_type.type_index() != target_struct_type_index) {
		return nullptr;
	}

	SemanticConstructorSelectionDetails details;
	const ValueCategory source_category = source_is_xvalue ? ValueCategory::XValue : ValueCategory::LValue;
	const ConstructorDeclarationNode* selected = selectSameTypeConstructorForInitializer(init_expr, struct_info,
		source_category, unqualified_source_type.cv_qualifier(), source_token, details);
	if (selected != nullptr) {
		diagnoseDeletedOrInaccessibleSameTypeConstructor(struct_info, *selected, details, source_token);
	} else if (sameTypeVolatileSourceHasNoViableCandidate(struct_info, unqualified_source_type.cv_qualifier(), source_category)) {
		throwNoMatchingSameTypeConstructor(context_, struct_info, source_token);
	}
	return selected;
}

void SemanticAnalysis::diagnoseDeletedOrInaccessibleSameTypeConstructor(const StructTypeInfo& struct_info,
	const ConstructorDeclarationNode& ctor, const SemanticConstructorSelectionDetails& details, const Token& source_token) const {
	if (hasFlag(details.flags, ConstructorSelectionWinnerFlags::WinnerIsDeleted)) {
		const bool is_move = sameTypeConstructorParameter(ctor).is_rvalue_reference();
		const std::string_view message = StringBuilder()
			.append("Call to deleted ")
			.append(is_move ? "move" : "copy")
			.append(" constructor of '")
			.append(StringTable::getStringView(struct_info.getName()))
			.append("'")
			.commit();
		throw makeStructuredCompileError(context_.diagnostics(), is_move ? DiagnosticId::DeletedMoveConstructor : DiagnosticId::DeletedCopyConstructor,
			DiagnosticSeverity::Error, SourceLocation::fromToken(source_token), message, {});
	}
	checkMemberAccess(details.access, struct_info, source_token, ctor.name(), false, TypeIndex{}, TypeIndex{});
}

void SemanticAnalysis::diagnoseDeletedExceptionCopySameTypeConstructor(
	const StructTypeInfo& struct_info, ValueCategory source_category, CVQualifier source_cv, const Token& source_token) {
	SemanticConstructorSelectionDetails selection_details;
	const ConstructorDeclarationNode* selected = selectSameTypeConstructorForClass(
		struct_info, source_category, source_cv, source_token, selection_details);
	if (selected == nullptr) {
		return;
	}
	diagnoseDeletedOrInaccessibleSameTypeConstructor(struct_info, *selected, selection_details, source_token);
}

void SemanticAnalysis::tryAnnotateTernaryBranchConversions(const TernaryOperatorNode& ternary_node) {
	// C++20 [expr.cond]/7: if the second and third operands have different
	// arithmetic types, the usual arithmetic conversions are applied.
	const CanonicalTypeId true_type_id = inferExpressionType(ternary_node.true_expr());
	const CanonicalTypeId false_type_id = inferExpressionType(ternary_node.false_expr());
	if (!true_type_id || !false_type_id)
		return;

	const CanonicalTypeDesc true_desc = type_context_.get(true_type_id);
	const CanonicalTypeDesc false_desc = type_context_.get(false_type_id);

	const ValueCategory true_category = conditionalCallableOperandCategory(*this, ternary_node.true_expr(),
		inferExpressionValueCategory(ternary_node.true_expr()));
	const ValueCategory false_category = conditionalCallableOperandCategory(*this, ternary_node.false_expr(),
		inferExpressionValueCategory(ternary_node.false_expr()));
	if (tryGetConditionalCallableGlvalueType(true_desc, false_desc, true_category, false_category)) {
		return;
	}

	// C++20 [expr.cond]/3: array-to-pointer conversion is applied to the second
	// and third operands before the common type is chosen. Annotate each array
	// branch so codegen emits the decay instead of copying the array object;
	// this is required even when both branches share the same array type, where
	// no branch-to-common conversion would otherwise be recorded.
	if (const std::optional<CanonicalTypeDesc> true_decayed = decayArrayToPointer(true_desc)) {
		tryAnnotateConversionByTypeId(ternary_node.true_expr(), type_context_.intern(*true_decayed), true_type_id);
	}
	if (const std::optional<CanonicalTypeDesc> false_decayed = decayArrayToPointer(false_desc)) {
		tryAnnotateConversionByTypeId(ternary_node.false_expr(), type_context_.intern(*false_decayed), false_type_id);
	}

	if (canonical_types_match(true_type_id, false_type_id))
		return;
	if (auto pointer_result = tryGetConditionalPointerType(
		true_desc,
		false_desc,
		isIntegerLiteralZeroNullPointerConstant(ternary_node.true_expr()) ||
			true_desc.category() == TypeCategory::Nullptr,
		isIntegerLiteralZeroNullPointerConstant(ternary_node.false_expr()) ||
			false_desc.category() == TypeCategory::Nullptr)) {
		const CanonicalTypeId common_type_id = type_context_.intern(*pointer_result);
		if (!canonical_types_match(true_type_id, common_type_id))
			tryAnnotateConversionByTypeId(ternary_node.true_expr(), common_type_id, true_type_id);
		if (!canonical_types_match(false_type_id, common_type_id))
			tryAnnotateConversionByTypeId(ternary_node.false_expr(), common_type_id, false_type_id);
		return;
	}

	// [expr.cond]: incompatible function pointer types have no composite pointer type.
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const auto isFunctionPointer = [&table](const CanonicalTypeDesc& desc) {
		if (!desc.structural_type_id && !desc.function_signature.has_value()) {
			return false;
		}
		const CanonicalTypeImport imported = tryImportCanonicalTypeDesc(desc);
		if (imported.status != CanonicalTypeImportStatus::Supported) {
			return false;
		}
		const CanonicalTypeNode node = nodeUnderQualifiersAndReferences(table, imported.type);
		if (node.kind != CanonicalTypeKind::Pointer || !node.child) {
			return false;
		}
		return nodeUnderQualifiersAndReferences(table, node.child).kind == CanonicalTypeKind::Function;
	};
	if (isFunctionPointer(true_desc) && isFunctionPointer(false_desc)) {
		throw makeStructuredCompileError(context_.diagnostics(), DiagnosticId::IncompatibleConditionalFunctionPointers, DiagnosticSeverity::Error,
			SourceLocation::fromToken(ternary_node.get_token()), "conditional operands have incompatible function pointer types", {});
	}

	// Only handle primitive arithmetic types (not structs, pointers, etc.)
	if (true_desc.category() == TypeCategory::Struct || false_desc.category() == TypeCategory::Struct)
		return;
	if (!true_desc.pointer_levels.empty() || !false_desc.pointer_levels.empty())
		return;
	// C++20 [expr.cond]/2: when one branch is a throw-expression (or delete-expression),
	// its type is void. The result type is the other branch's type — no conversion needed.
	if (true_desc.category() == TypeCategory::Void || false_desc.category() == TypeCategory::Void)
		return;

	TypeCategory common = get_common_type(true_desc.category(), false_desc.category());
	CanonicalTypeDesc common_desc;
	common_desc.type_index = nativeTypeIndex(common);
	CanonicalTypeId common_type_id = type_context_.intern(common_desc);

	// Annotate each branch if it needs conversion to the common type.
	if (!canonical_types_match(true_type_id, common_type_id))
		tryAnnotateConversionByTypeId(ternary_node.true_expr(), common_type_id, true_type_id);
	if (!canonical_types_match(false_type_id, common_type_id))
		tryAnnotateConversionByTypeId(ternary_node.false_expr(), common_type_id, false_type_id);
}
