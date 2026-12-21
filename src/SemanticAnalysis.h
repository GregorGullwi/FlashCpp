#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "AstNodeTypes_Core.h"
#include "MemberFunctionLookupShared.h"
#include "SemanticTypes.h"
#include "TemplateRegistry_Types.h"

class Parser;
class CompileContext;
class SymbolTable;

TypeSpecifierNode materializeCanonicalTypeSpecifier(const CanonicalTypeDesc& desc);
enum class CanonicalTemplatePartialOrdering : uint8_t;
enum class ConstraintSatisfaction : uint8_t;

class StructDeclarationNode;
struct ArgumentConversionInfo;
struct UserDefinedConversionOperatorSelection;
class FunctionDeclarationNode;
class TemplateFunctionDeclarationNode;
class ConstructorDeclarationNode;
class IdentifierNode;
class QualifiedIdentifierNode;
class DestructorDeclarationNode;
class BlockNode;
class NamespaceDeclarationNode;
class ArraySubscriptNode;
class MemberAccessNode;
class BinaryOperatorNode;
struct BinaryOperatorCallTarget;
struct OperatorOverloadResult;
class UnaryOperatorNode;
class StructuredBindingNode;
class StaticCastNode;

class ConstructorCallNode;
class InitializerListNode;
class RangedForStatementNode;
class VariableDeclarationNode;
struct StructMember;
struct StructTypeInfo;
struct LambdaInfo;
struct CallInfo;
class SemanticAnalysis;
class PostParseSemanticNormalizer;

namespace FlashCpp::Tests {
class ScratchTransactionParserFixture;
}

// Runtime lowering facts for one `&Owner::member` address that materializes a
// member-function pointer. The declaring class and the member-pointer owner are
// semantic identities; their difference is the `this` adjustment that the value
// must carry ([conv.mem] only permits a non-virtual base-to-derived owner
// change). `adjustment_resolved` is false when the published canonical class
// graph cannot prove the offset, so codegen fails closed instead of guessing.
struct MemberFunctionPointerAddressPlan {
	int64_t this_adjustment = 0;
	int32_t vtable_index = -1;
	bool is_virtual = false;
	bool adjustment_resolved = true;
};

namespace ConstExpr {
struct EvaluationContext;
}

namespace AggregateElements {
struct Element;
}

struct ResolvedFunctionQueryResult {
	enum class State : uint8_t {
		NotYetAnalyzed,
		AnalyzedAbsent,
		Available,
	};

	State state = State::NotYetAnalyzed;
	const FunctionDeclarationNode* function = nullptr;

	bool hasValue() const {
		return state == State::Available && function != nullptr;
	}
};

struct ResolvedMemberAccessQueryResult {
	enum class State : uint8_t {
		NotYetAnalyzed,
		AnalyzedAbsent,
		Available,
	};

	State state = State::NotYetAnalyzed;
	const StructTypeInfo* owner_struct_info = nullptr;
	const StructMember* member = nullptr;

	bool hasValue() const {
		return state == State::Available &&
			owner_struct_info != nullptr &&
			member != nullptr;
	}
};

struct TypeSpecifierQueryResult {
	enum class State : uint8_t {
		NotYetAnalyzed,
		AnalyzedAbsent,
		Available,
	};

	State state = State::NotYetAnalyzed;
	std::optional<TypeSpecifierNode> type;

	bool hasValue() const {
		return state == State::Available && type.has_value();
	}
};

struct DataMemberPointerAccessPlan {
	struct VirtualBase {
		TypeIndex receiver_layout_type;
		TypeIndex anchor_layout_type;
		uint32_t table_index;
	};

	TypeId receiver_class;
	TypeId member_owner;
	TypeId member_pointee;
	bool decay_array_receiver = false;
	// Offset from the receiver, or from the virtual anchor after a table lookup.
	int64_t fixed_offset_bytes = 0;
	std::optional<VirtualBase> virtual_base;
};

// Semantic ODR-use publication for implicitly-declared (or explicitly
// defaulted) copy/move constructors and assignment operators.
//
// Codegen must not decide on its own whether one of these special members was
// ODR-used: semantic analysis resolves every construction/assignment and records
// the selected declaration here. `owner_type_id` is the canonical class TypeId
// when published and is the identity used for deduplication. `declaration` is
// only the materialization handle consumed by the deferred emission queue.
enum class SpecialMemberKind : uint8_t {
	CopyConstructor = 0,
	MoveConstructor = 1,
	CopyAssignment = 2,
	MoveAssignment = 3,
};

struct OdrUsedSpecialMember {
	TypeId owner_type_id{};
	SpecialMemberKind kind = SpecialMemberKind::CopyConstructor;
	StringHandle owner_name;
	NamespaceHandle namespace_handle;
	ASTNode declaration;
};

class ParserSemanticServices final {
public:
	ParserSemanticServices() = delete;
	explicit ParserSemanticServices(SemanticAnalysis& owner);

	size_t normalizePendingSemanticRoots();

	TypeSpecifierQueryResult getExpressionTypeQuery(const ASTNode& node) const;
	// Consumers that still encode value category as a reference qualifier apply
	// it explicitly to the unmarked published expression type instead of
	// decoding a parser-facing marker from the query result.
	std::optional<TypeSpecifierNode> getExpressionTypeWithCategory(const ASTNode& node, ValueCategory category) const;
	// Forwarding deduction and constexpr exact types use the expression's own
	// source category; overload-argument typing uses the published result category.
	std::optional<TypeSpecifierNode> getForwardingDeductionType(const ASTNode& node) const;
	std::optional<TypeSpecifierNode> getExpressionType(const ASTNode& node) const;
	SemanticExprInfo getExpressionSemantics(const ASTNode& node) const;
	// Boundary-4 captureless closure conversion facts. The first fails closed
	// for an expression with no published lambda result; the second is a
	// lowering lookup from a closure value whose syntax node is not in scope.
	const SemanticLambdaConversionFact* getLambdaClosureConversion(const ASTNode& node) const;
	const SemanticLambdaConversionFact* findLambdaClosureConversion(TypeIndex closure_type_index) const;
	ValueCategory getExpressionValueCategory(const ASTNode& node) const;
	TypeSpecifierNode applyDecltypeAutoReturnValueCategory(
		const ASTNode& expression,
		TypeSpecifierNode type);
	TypeSpecifierQueryResult getOverloadResolutionArgTypeQuery(const ASTNode& arg) const;
	std::optional<TypeSpecifierNode> getOverloadResolutionArgType(const ASTNode& arg) const;

	ResolvedFunctionQueryResult getResolvedOpCallQuery(const void* key) const;
	ResolvedFunctionQueryResult getResolvedOpCallQuery(const CallExprNode* key) const;
	const FunctionDeclarationNode* getResolvedOpCall(const void* key) const;
	const FunctionDeclarationNode* getResolvedOpCall(const CallExprNode* key) const;
	void ensureCallableOperatorResolved(const CallExprNode& call_node);
	ResolvedFunctionQueryResult getResolvedOpSubscriptQuery(const ArraySubscriptNode* key) const;
	const FunctionDeclarationNode* getResolvedOpSubscript(const ArraySubscriptNode* key) const;
	ResolvedFunctionQueryResult getResolvedDirectCallQuery(const void* key) const;
	ResolvedFunctionQueryResult getResolvedDirectCallQuery(const CallExprNode* key) const;
	const FunctionDeclarationNode* getResolvedDirectCall(const void* key) const;
	const FunctionDeclarationNode* getResolvedDirectCall(const CallExprNode* key) const;

	std::optional<ASTNode> ensureMemberFunctionMaterialized(
		StringHandle struct_name,
		const FunctionDeclarationNode& function_decl);
	std::optional<ASTNode> ensureMemberFunctionMaterialized(
		StringHandle struct_name,
		const ConstructorDeclarationNode& ctor_decl);
	std::optional<ASTNode> ensureMemberFunctionMaterialized(
		StringHandle struct_name,
		StringHandle member_name,
		std::optional<bool> is_const_member);
	// Try to instantiate a lazy static member registered for the given owner and
	// member name. Returns true only when parser-backed lazy-static instantiation
	// actually materialized the member; returns false when no matching lazy entry
	// exists or no materialization was needed. This parser-phase helper does not
	// normalize pending semantic roots; callers should trigger normalization if
	// they depend on updated semantic side tables immediately after true.
	// Requires parser attachment and valid interned StringHandles.
	bool tryInstantiateLazyStaticMember(
		StringHandle struct_name,
		StringHandle member_name);

	void markResolvedOperatorOverloadOdrUsed(const StructMemberFunction& member_overload);

	// ODR-used implicit/defaulted copy and move constructors and assignment
	// operators selected by this semantic pass. Codegen drains this list instead
	// of inferring ODR use from its own lowering paths.
	std::span<const OdrUsedSpecialMember> odrUsedSpecialMembers() const;

	bool isParserAttached() const;
	bool hasPostParseNormalizationStarted() const;
	bool hasPostParseNormalizationCompleted() const;

private:
	SemanticAnalysis* owner_ = nullptr;
};

// --- Semantic analysis pass ---
// Post-parse semantic normalization.  See docs/IMPLICIT_CAST_SEMA_PLAN.md for
// the full phase history.  Summary of completed phases:
//   Phase 1: Pipeline seam (AST walk, auto-return deduction)
//   Phase 2: Return-value conversions
//   Phase 3: Binary operand conversions (usual arithmetic conversions)
//   Phase 4: Shift operand promotions (independent integral promotions)
//   Phase 5: Contextual bool for primitives (if/while/for/ternary/&&/||)
//   Phase 6: Function call argument conversions + callable operator() resolution
//   Phase 7: Ternary branch conversions, assignment RHS, variable initialiser
//   Phase 8: Constructor arg conversions, enum/pointer contextual bool, float→int folding
//   Phase 9-12: Global/static assignment, sema target verification, buildConversionPlan,
//               enum→primitive annotations, identifier type inference fallback
//   Phase 13: Unary operator integral promotions, scoped enum diagnostic,
//             inferExpressionType expansion (~/!/++/--/sizeof/alignof)

class SemanticAnalysis {
public:
	SemanticAnalysis(CompileContext& context, SymbolTable& symbols);
	~SemanticAnalysis();
	void attachParser(Parser& parser);
	ParserSemanticServices parserSemanticServices() { return ParserSemanticServices(*this); }
	ArgumentConversionInfo buildCallArgumentConversion(const TypeSpecifierNode& argument_type, const TypeSpecifierNode& parameter_type,
		const ASTNode* argument_node);
	SemanticExprInfo expressionSemantics(const ASTNode& node);
	// Published named-storage fact for an expression. Fails closed: no fact
	// means no authority for lowering a designator.
	std::optional<SemanticAddressability> expressionAddressability(const ASTNode& node) const;
	// Qualified lowering also holds the variant alternative directly, without
	// the enclosing ExpressionNode that keys the general slot.
	std::optional<SemanticAddressability> expressionAddressability(const QualifiedIdentifierNode* node) const;
	ValueCategory expressionSourceValueCategory(const ASTNode& node);
	ValueCategory expressionValueCategory(const ASTNode& node) { return expressionSourceValueCategory(node); }
	std::optional<SemanticBinaryOperationFacts> getPublishedBinaryOperationFacts(const ExpressionNode& node);
	// Rewritten comparison fact, keyed by the binary expression's ExprId.
	const SemanticComparisonRewriteFact* getPublishedComparisonRewrite(const ExpressionNode& node) const;
	// Allocation facts for a sema-normalized new-expression, keyed by the
	// expression slot's ExprId. Fails closed (nullptr) when sema published none.
	const SemanticNewExpressionFact* getPublishedNewExpressionFacts(const ExpressionNode& node) const;
	// Per-leaf initializer plan for a brace/constructor-initialized
	// new-expression, keyed by the same ExprId as the allocation fact. Fails
	// closed (nullptr) when sema published no plan.
	const SemanticNewExpressionInitializerFact* getPublishedNewExpressionInitializerFacts(const ExpressionNode& node) const;
	// NRVO fact for a normalized function body. Fails closed (nullptr) when
	// sema published none for that body/return-type identity.
	const SemanticNrvoFact* findNrvoFact(const NrvoFactKey& key) const;
	// True when the return expression's published slot ExprId is one of the exit
	// ExprIds sema published for this elidable fact. Fails closed for a missing
	// fact, a non-elidable fact, or an expression without a published slot.
	bool isPublishedNrvoExit(const SemanticNrvoFact* fact, const ASTNode& return_expression) const;
	std::optional<TypeSpecifierNode> resolveBinaryOperatorOverloadResultType(const ExpressionNode& expression_node,
		const BinaryOperatorNode& binary, const TypeSpecifierNode* lhs_type, const TypeSpecifierNode* rhs_type) const;
	std::optional<TypeSpecifierNode> resolveBuiltinAssignmentOrCommaResultType(const BinaryOperatorNode& binary, const TypeSpecifierNode* lhs_type,
		const TypeSpecifierNode* rhs_type) const;
	bool isParserAttached() const { return parser_ != nullptr; }
	bool hasPostParseNormalizationStarted() const;
	bool hasPostParseNormalizationCompleted() const;

	// Main entry point: run the translation-unit semantic pass.
	// Phase 1 boundary guard: starts with a lightweight walk over the sema-owned
	// post-parse AST surface and reports forbidden surviving template-only
	// expression nodes before semantic normalization begins.
	void run();
	size_t normalizePendingSemanticRoots();

	// Access collected statistics after run().
	const SemanticPassStats& stats() const { return stats_; }

	// Access the type interning context.
	const TypeContext& typeContext() const { return type_context_; }
	BinaryOperatorCallTarget ensureBinaryOperatorCallTarget(BinaryOperatorNode& binary);

	// Resolve the pointer-to-array shape of a descriptor from its published
	// structural TypeId. A pointer-to-array descriptor with no published
	// identity fails closed rather than reading the flat projection.
	PointerToArrayShape pointerToArrayShape(const CanonicalTypeDesc& desc) const;

	// [over.match.sub] and [expr.sub]: the element type selected by a built-in
	// subscript through a class conversion to a pointer. The published pointer's
	// pointee is the result, so a pointer-to-array yields that array. Returns an
	// invalid id when the conversion result is not a pointer.
	CanonicalTypeId structPointerConversionElementType(CanonicalTypeId return_type_id);

	// Canonical array-object predicate. True for an array type and for a
	// reference whose referent is an array. Codegen must not re-derive this from
	// ordered declarator syntax; the published TypeId is authoritative.
	bool typeDenotesArrayObject(const TypeSpecifierNode& type);
	bool declarationDenotesArrayObject(const DeclarationNode& decl);

	// C++20 [temp.deduct.partial] ordering between two function templates.
	// Shares the member-ranking comparison, including canonical pack import.
	CanonicalTemplatePartialOrdering compareFunctionTemplatePartialOrdering(
		const TemplateFunctionDeclarationNode& first,
		const TemplateFunctionDeclarationNode& second);
	bool functionTemplateConstraintsProven(const TemplateFunctionDeclarationNode& function_template,
		std::span<const TemplateParameterNode> parameters, const TemplateArgumentVector& arguments, const TemplateArgumentVector& own_arguments);
	ConstraintSatisfaction functionTemplateConstraintState(const TemplateFunctionDeclarationNode& function_template,
		std::span<const TemplateParameterNode> parameters, const TemplateArgumentVector& arguments, const TemplateArgumentVector& own_arguments);

	// C++20 [expr.unary.op]/1 with [conv.array]: the result type of builtin
	// unary * on the given operand type. Array operands decay before the
	// indirection is applied.
	std::optional<TypeSpecifierNode> builtinDereferenceResultType(const TypeSpecifierNode& operand_type);
	std::optional<TypeSpecifierNode> builtinDereferenceResultType(CanonicalTypeId operand_type_id);

	// Resolve the pointer-to-array shape of a non-static data member. The member
	// carries no canonical id, so its descriptor is interned (publishing
	// structural identity) before the shape is read.
	PointerToArrayShape memberPointerToArrayShape(const StructMember& member);

	// Access cast info side table.
	std::span<const ImplicitCastInfo> castInfoTable() const { return cast_info_table_; }
	// Sema-authoritative class entities that may participate in IR. Lookup and
	// shape probes never enter this collection.
	std::span<const StructTypeInfo* const> codegenReadyTypes() const {
		return codegen_ready_types_;
	}
	// Implicit/defaulted copy and move constructors and assignment operators that
	// semantic analysis selected at an ODR-use site, published for codegen's
	// deferred emission.
	std::span<const OdrUsedSpecialMember> odrUsedSpecialMembers() const {
		return odr_used_special_members_;
	}
	// Refresh sema-owned implicit special-member records after an existing late
	// materialization gateway admits additional class entities.
	void finalizeImplicitDefaultConstructors();

	// Look up the semantic slot for an expression node. The returned slot is a
	// transient projection of the pinned SemanticExprInfo record, not stored state.
	std::optional<SemanticSlot> getSlot(const ASTNode& node) const;
	// Explicit syntax-handle bridge for boundaries that only own the address of
	// an ExpressionNode variant. The bridge maps the handle to an ExprId and is
	// journaled with the frontend publication transaction; it stores no semantics.
	std::optional<SemanticSlot> getSlotBySyntaxHandle(const void* handle) const;
	// Arena-direct projection for callers that already hold a stable ExprId.
	std::optional<SemanticSlot> getSlotByExprId(ExprId id) const;
	// Codegen-ready class entities are appended during normalization; a
	// speculative transaction truncates the collection on rollback.
	size_t codegenReadyTypeCount() const {
		return codegen_ready_types_.size();
	}
	void rollbackCodegenReadyTypesTo(size_t count);
	size_t beginPendingReceiverCallAnnotationSnapshot();
	void commitPendingReceiverCallAnnotationsFrom(size_t mark);
	void rollbackPendingReceiverCallAnnotationsTo(size_t mark);
	size_t beginPendingCopyInitAnnotationSnapshot();
	void commitPendingCopyInitAnnotationsFrom(size_t mark);
	void rollbackPendingCopyInitAnnotationsTo(size_t mark);
	void rollbackDiscardedAstState();
	size_t pointerCacheJournalMark() const;
	void clearPointerCacheJournal();
	void rollbackPointerCacheJournal(size_t mark);
	size_t odrUsedSpecialMemberCount() const;
	void rollbackOdrUsedSpecialMembersTo(size_t count);
	size_t castInfoTableCount() const;
	void rollbackCastInfoTableTo(size_t count);
	// Slot journal access used by the frontend publication transaction.
	size_t expressionSlotJournalMark() const;
	// Start a new deduplication segment for record snapshots, returning the
	// enclosing segment start so nested completion can restore it.
	size_t beginExpressionSlotJournalSegment();
	void restoreExpressionSlotJournalSegment(size_t segment_start);
	void rollbackExpressionSlotJournal(size_t mark);
	void clearExpressionSlotJournal();
	// Clear stale published IDs held by syntax-handle holders before a scratch
	// rollback truncates the result arena and reuses those IDs. The journal
	// itself is restored by rollbackExpressionSlotJournal.
	void invalidatePublishedResultsAfter(ExprId mark);
	// Retire a live ExprId record when its slot is genuinely replaced: drop every
	// authority flag and the ExprId-keyed facts that depended on it. The record
	// stays in the append-only arena as an inert shell; queries must fail closed.
	void retirePublishedResult(ExprId id);
	TypeSpecifierQueryResult getExpressionTypeQuery(const ASTNode& node) const;
	// Publish a caller-derived type and value category in the pinned result
	// arena, then return the type read back through the semantic query.
	// Callers whose expression is not yet a semantic root supply the derived
	// type; failure to canonicalize fails closed.
	std::optional<TypeSpecifierNode> publishKnownExpressionType(
		const ASTNode& expression,
		const TypeSpecifierNode& type,
		ValueCategory source_category);
	// Publish a constant-expression operand's sema-inferred type and category
	// in the pinned result arena. Fails closed for an untypable expression;
	// queries then read the published result instead of parser syntax.
	std::optional<TypeSpecifierNode> publishConstantOperandType(const ASTNode& operand);
	// Validated IsResultPublished type only; the general expression type query
	// consumes the same authority and fails closed for an unpublished slot.
	std::optional<CanonicalTypeId> getPublishedExpressionTypeId(const ASTNode& node) const;
	// Validated cast info for an expression with a published result. Fails closed
	// for a missing/stale ExprId, an unpublished result, or an out-of-range index;
	// never re-derives a conversion from syntax.
	// Returns a copy: cast_info_table_ is a growing vector, not a pinned arena.
	std::optional<ImplicitCastInfo> getPublishedCastInfo(const ASTNode& node) const;
	// Converted result category from the same validated published record. Unlike
	// expressionSourceValueCategory this reads the post-conversion category.
	std::optional<ValueCategory> getPublishedResultValueCategory(const ASTNode& node) const;
	TypeSpecifierQueryResult analyzeExpressionTypeQuery(const ASTNode& node);
	std::optional<TypeSpecifierNode> getExpressionType(const ASTNode& node) const;
	std::optional<TypeSpecifierNode> getMemberPointerPointeeType(const ASTNode& node);
	std::optional<TypeSpecifierNode> projectDataMemberPointerPointee(TypeId pointee) const;
	const DataMemberPointerAccessPlan* getDataMemberPointerAccessPlan(const PointerToMemberAccessNode& access) const;
	std::optional<TypeId> getMemberPointerOwnerType(const ASTNode& node);
	TypeId getExpressionStructuralTypeId(const ASTNode& node);
	std::optional<size_t> getExpressionSizeBytes(const ASTNode& node) const;
	std::optional<size_t> getTypeSizeBytes(CanonicalTypeId type_id) const;
	std::optional<TypeSpecifierNode> getTernaryResultType(const TernaryOperatorNode& ternary_node) const;
	// Public bridge for codegen/helper paths that need the same canonical type
	// identity as sema while keeping the primary canonicalizeType helper private.
	CanonicalTypeId canonicalizeTypeForImplicitConversion(const TypeSpecifierNode& type);
	TypeId canonicalStructuralTypeId(const TypeSpecifierNode& type);
	bool isMemberObjectPointerType(CanonicalTypeId type_id) const;
	bool isMemberFunctionPointerType(CanonicalTypeId type_id) const;
	// Build the type/category view used specifically for overload-resolution arguments.
	// Unlike getExpressionType(), this preserves overload-sensitive lvalue/xvalue details
	// such as prvalue member access becoming an xvalue.
	TypeSpecifierQueryResult getOverloadResolutionArgTypeQuery(const ASTNode& arg) const;
	std::optional<TypeSpecifierNode> getOverloadResolutionArgType(const ASTNode& arg);
	void registerCodegenSynthesizedOverloadArgType(const ASTNode& arg, const TypeSpecifierNode& type);
	void registerCodegenSynthesizedLocalType(StringHandle name, const TypeSpecifierNode& type);
	void markCodegenSynthesizedSubscript(const ArraySubscriptNode& subscript_node, const TypeSpecifierNode& element_type);
	void ensureCallArgConversionsAnnotated(const CallExprNode& call_node);
	const FunctionDeclarationNode* resolveSharedDirectCallTarget(
		const CallInfo& call_info,
		const void* call_key,
		TypeIndex fallback_owner_type_index);

	enum class StructuredBindingDecompositionKind : uint8_t {
		Aggregate,
		TupleLike,
	};

	struct StructuredBindingTupleElementPlan {
		StringHandle get_mangled_name{};
		TypeCategory element_type = TypeCategory::Invalid;
		TypeIndex element_type_index{};
		SizeInBits element_size{0};
	};

	struct StructuredBindingPlan {
		StructuredBindingDecompositionKind decomposition_kind = StructuredBindingDecompositionKind::Aggregate;
		std::vector<StructuredBindingTupleElementPlan> tuple_elements;
	};

	const StructuredBindingPlan* getStructuredBindingPlan(const StructuredBindingNode* key) const;

	// Returns true if sema normalized the function body identified by its ASTNode pointer.
	// Codegen uses this to skip Phase 15 warnings for bodies sema never visited.
	bool hasNormalizedBody(const void* body_ptr) const {
		return normalized_bodies_.count(body_ptr) > 0;
	}

	bool hasNormalizedAstNode(const ASTNode& node) const {
		return node.has_value() && normalized_ast_nodes_.count(node.raw_pointer()) > 0;
	}

	// Returns true when this declaration root has crossed semantic normalization.
	// This is distinct from normalized_ast_nodes_, which records expression-level
	// analysis slots and is not an ownership marker.
	bool hasNormalizedRoot(const ASTNode& node) const {
		return node.has_value() && normalized_root_nodes_.count(node.raw_pointer()) > 0;
	}

	// Look up the pre-resolved callable operator() for a call node.
	// Returns nullptr when no positive annotation was stored. Use the Query variant
	// when the caller must distinguish "not yet analyzed" from "analyzed and absent".
	ResolvedFunctionQueryResult getResolvedOpCallQuery(const void* key) const;
	ResolvedFunctionQueryResult getResolvedOpCallQuery(const CallExprNode* key) const;
	const FunctionDeclarationNode* getResolvedOpCall(const void* key) const;

	const FunctionDeclarationNode* getResolvedOpCall(const CallExprNode* key) const;
	void ensureCallableOperatorResolved(const CallExprNode& call_node);
	ResolvedFunctionQueryResult getResolvedOpSubscriptQuery(const ArraySubscriptNode* key) const;
	struct ResolvedUnaryOperatorCall {
		const FunctionDeclarationNode* function = nullptr;
		bool is_member = false;
	};
	const ResolvedUnaryOperatorCall* getResolvedUnaryDereferenceOperator(const UnaryOperatorNode* key) const;
	const ResolvedUnaryOperatorCall* getResolvedUnaryAddressOfOperator(const UnaryOperatorNode* key) const;
	void ensureUnaryAddressOfOperatorResolved(const UnaryOperatorNode& unary_node);
	void ensureUnaryArithmeticOperatorResolved(const UnaryOperatorNode& unary_node);
	// Lower a `&Owner::member` address whose target type was resolved during
	// semantic analysis. Instantiation is deferred to this call because the
	// address may be seen while the parser is still normalizing a pattern body.
	void ensureMemberFunctionAddressMaterialized(const UnaryOperatorNode& unary_node);
	// Lowering facts published for an address-of that targets a member-function
	// pointer. Absent means the address keeps the plain function-address form
	// (no owner conversion and no virtual dispatch).
	std::optional<MemberFunctionPointerAddressPlan> getMemberFunctionPointerAddressPlan(const UnaryOperatorNode& unary_node) const;
	ResolvedFunctionQueryResult getResolvedDirectCallQuery(const void* key) const;
	ResolvedFunctionQueryResult getResolvedDirectCallQuery(const CallExprNode* key) const;
	const FunctionDeclarationNode* getResolvedDirectCall(const void* key) const;
	const FunctionDeclarationNode* getResolvedDirectCall(const CallExprNode* key) const;
	struct ResolvedIdentifierMemberInfo {
		const StructMember* member = nullptr;
		const StructTypeInfo* owner_struct = nullptr;
		size_t adjusted_offset = 0;

		explicit operator bool() const { return member != nullptr; }
	};
	struct ResolvedQualifiedIdentifierInfo {
		enum class Kind : uint8_t {
			Symbol,
			StaticMember,
			NonStaticDataMember,
			MemberFunction,
			EnumConstant,
		};

		Kind kind = Kind::Symbol;
		ASTNode symbol;
		StringHandle storage_name{};
		TypeSpecifierNode type;
		CanonicalTypeId semantic_type_id{};
		TypeCategory constant_type = TypeCategory::Invalid;
		SizeInBits constant_size{0};
		unsigned long long constant_value = 0;
		bool is_global = false;
		TypeIndex enum_owner_type_index{};  // For EnumConstant kind: TypeIndex of the owning enum type
		TypeIndex member_owner_type_index{};
		TypeIndex member_class_type_index{};
		EntityId member_owner_entity{};  // Published class identity that owns the member
		// Arena record carrying this qualified node's named-storage fact. Kept
		// on the resolution entry because a later type annotation can refresh
		// the expression slot and drop its ExprId.
		ExprId addressability_result_id{};
		const FunctionDeclarationNode* member_function = nullptr;
		AccessSpecifier member_access = AccessSpecifier::Public;
		bool is_static_member_function = false;
	};
	struct MemberContext {
		TypeIndex type_index{};
		bool has_implicit_this = false;
		CVQualifier this_base_cv = CVQualifier::None;
	};
	struct ResolvedMemberAccessObjectInfo {
		CanonicalTypeDesc object_desc;
		const TypeInfo* object_type_info = nullptr;
	};
	std::optional<ResolvedIdentifierMemberInfo> getResolvedIdentifierMember(const IdentifierNode* key) const;
	std::optional<ResolvedQualifiedIdentifierInfo> getResolvedQualifiedIdentifier(const QualifiedIdentifierNode* key) const;
	// Whether a qualified identifier may resolve to a non-static data member. A
	// nested-name-specifier operand and an address-of operand both reject those.
	enum class QualifiedDataMemberPolicy : uint8_t {
		Reject,
		Allow,
	};
	std::optional<ResolvedQualifiedIdentifierInfo> tryResolveQualifiedIdentifier(
		const QualifiedIdentifierNode& qualified_identifier, QualifiedDataMemberPolicy data_member_policy);
	ResolvedMemberAccessQueryResult getResolvedMemberAccessQuery(const MemberAccessNode* key) const;
	ResolvedMemberAccessQueryResult getResolvedMemberAccessQuery(const MemberAccessNode& key) const;
	bool resolveOrGetMemberAccess(const MemberAccessNode& key,
								  const StructTypeInfo*& out_struct_info,
								  const StructMember*& out_member);
	const CallArgReferenceBindingInfo* getCallRefBinding(const void* key, size_t arg_index) const;
	// Returns the same-type copy/move constructor published on an initializer
	// expression, or nullptr when no valid publication exists. The ExprId arena
	// record is the authority for published initializer expressions; the pointer
	// only bridges the syntax node to it.
	const ConstructorDeclarationNode* getPublishedInitializerConstructor(const ASTNode& init_expr) const;
	// Class-level view over the same candidate set as the published initializer
	// fact, for paths that have no initializer expression (implicit constructor
	// bodies, traits, catch parameters, late IR). The source shape is the target
	// class itself with the given value category and referent cv-qualification.
	// Ranking is shared with selectSameTypeInitializationConstructor, so the
	// winner agrees with a published fact for the same source shape. No canonical
	// class identity means no winner: callers must not fall back to a first-match
	// declaration order rule.
	const ConstructorDeclarationNode* selectSameTypeConstructorForClass(const StructTypeInfo& struct_info, ValueCategory source_category,
		CVQualifier source_cv, const Token& source_token, SemanticConstructorSelectionDetails& selection_details);
	// Expression-facing selection: consume the published fact when one exists,
	// otherwise rank the class-level view. Used by consumers that have a source
	// expression but no guaranteed publication.
	const ConstructorDeclarationNode* selectSameTypeConstructorForInitializer(const ASTNode& init_expr, const StructTypeInfo& struct_info,
		ValueCategory source_category, CVQualifier source_cv, const Token& source_token,
		SemanticConstructorSelectionDetails& selection_details);
	// Diagnostics for a selected same-type constructor follow that declaration's
	// deleted/access state instead of a class-wide deleted flag.
	void diagnoseDeletedOrInaccessibleSameTypeConstructor(const StructTypeInfo& struct_info, const ConstructorDeclarationNode& ctor,
		const SemanticConstructorSelectionDetails& selection_details, const Token& source_token) const;
	// [except.throw]/3 and [except.handle]/15 copy-initialize the exception object
	// or a by-value handler parameter through a same-type constructor, so a deleted
	// or inaccessible winner makes the program ill-formed at that token. This
	// selection is cv-aware, unlike the cv-less class-level view codegen still
	// uses for these two paths (tracked under the codegen cv gap in KNOWN_ISSUES).
	// It stays separate from selectAndDiagnoseSameTypeConstructor because a
	// prvalue throw operand is exempt and a function-local or anonymous class must
	// be resolved from the declaration rather than by its spelled name.
	void diagnoseDeletedExceptionCopySameTypeConstructor(const StructTypeInfo& struct_info, ValueCategory source_category,
		CVQualifier source_cv, const Token& source_token);

	const CallArgReferenceBindingInfo* getCallExprRefBinding(const CallExprNode* key, size_t arg_index) const;

	// Look up the pre-resolved operator[] for an ArraySubscriptNode.
	// Returns nullptr when the subscript is a built-in pointer/array subscript (not operator[]).
	const FunctionDeclarationNode* getResolvedOpSubscript(const ArraySubscriptNode* key) const;

	// Instantiation-time semantic hook for generic lambda parameter normalization.
	std::vector<ASTNode> normalizeGenericLambdaParams(
		std::span<const ASTNode> parameter_nodes,
		std::span<const std::pair<size_t, TypeSpecifierNode>> deduced_types) const;
	void normalizeInstantiatedLambdaBody(LambdaInfo& lambda_info);
	// Deduce the call operator's return type for a captureless generic lambda
	// after its invented and explicit template parameters were deduced from a
	// function-pointer target. Used while ranking the conversion, before IR has
	// materialized a LambdaInfo specialization.
	std::optional<TypeSpecifierNode> deduceLambdaConversionReturnType(
		const LambdaExpressionNode& lambda, std::span<const TypeSpecifierNode> parameter_types,
		std::span<const std::optional<TypeSpecifierNode>> explicit_template_arguments);
	// Evaluate a generic lambda's requires-clause with the template arguments
	// deduced from the function-pointer target.
	bool lambdaConversionConstraintsSatisfied(
		const LambdaExpressionNode& lambda,
		std::span<const std::optional<TypeSpecifierNode>> explicit_template_arguments);

	ASTNode normalizeRangedForLoopDecl(const VariableDeclarationNode& original_var_decl,
									   const TypeSpecifierNode& deduced_type) const;
	ASTNode normalizeRangedForLoopDecl(const VariableDeclarationNode& original_var_decl,
									   const TypeSpecifierNode& range_type,
									   const TypeSpecifierNode& begin_return_type,
									   const FunctionDeclarationNode* dereference_func) const;
	ASTNode normalizeRangedForLoopDecl(const RangedForStatementNode& stmt);

	// Phase 5: sema-owned lazy-member materialization.
	//
	// This is the single canonical place where a lazily-registered template member
	// (ordinary method, conversion operator, or constructor) gets its body
	// instantiated on demand and where the resulting pending roots are normalized.
	//
	// Parameters:
	//   struct_name       - interned name of the owning struct (including template args)
	//   member_name       - interned member name key as used in the lazy registry
	//                       (e.g. canonical "operator int" for conversion operators)
	//   is_const_member   - required const-ness of the target overload, or
	//                       std::nullopt when the caller is indifferent ("any-const")
	//
	// Returns the materialized ASTNode (FunctionDeclarationNode or
	// ConstructorDeclarationNode) on success, or std::nullopt when no matching
	// lazy entry needs instantiation. After Phase 5 Slices I+J there is no
	// codegen-side forwarder; all lazy-member materialization goes through
	// either sema annotation sites (see `markOdrUsed`) or the end-of-sema
	// drain in `drainLazyMemberRegistry`.
	std::optional<ASTNode> ensureMemberFunctionMaterialized(
		StringHandle struct_name,
		const FunctionDeclarationNode& function_decl);
	std::optional<ASTNode> ensureMemberFunctionMaterialized(
		StringHandle struct_name,
		const ConstructorDeclarationNode& ctor_decl);
	std::optional<ASTNode> ensureMemberFunctionMaterialized(
		StringHandle struct_name,
		StringHandle member_name,
		std::optional<bool> is_const_member);
	bool tryInstantiateLazyStaticMember(
		StringHandle struct_name,
		StringHandle member_name);

	// Phase 5 Slice G item #4: mark a resolved operator overload (member
	// function) as ODR-used in the lazy-member registry so the end-of-sema
	// drain materializes it. Safe no-op if the overload isn't a lazy-member
	// entry. Used from binary/unary/subscript/arrow/call operator
	// annotation sites after the parser resolved the overload.
	void markResolvedOperatorOverloadOdrUsed(const StructMemberFunction& member_overload);
	void markResolvedOperatorOverloadOdrUsed(const StructMemberFunction& member_overload, TypeId owner_type_id);

	// Phase 5 Slice F: Drain any remaining lazy-member registry entries by
	// materializing them before codegen's struct-visitor runs. This preempts
	// the last codegen-first materialization path (`IrGenerator_Visitors_Decl`'s
	// per-member loop) so that lazy-member ownership lives entirely in sema.
	// Returns the number of entries materialized by this call.
	size_t drainLazyMemberRegistry();

	// Returns true when both type indices represent struct types with identical
	// logical identity (same concrete index or same registered type name).
	bool isLogicallySameStructType(TypeIndex lhs_type_index, TypeIndex rhs_type_index) const;

	// Public bridge for header-only overload resolution: select the best
	// user-defined conversion, including conversion function templates, without
	// exposing the rest of sema's conversion machinery. The canonical selector
	// alone cannot rank dependent conversion-template return types.
	std::optional<UserDefinedConversionOperatorSelection> selectBestUserDefinedConversionForOverloadResolution(
		const TypeSpecifierNode& source_type, const TypeSpecifierNode& target_type, ConversionFunctionContext conversion_context,
		bool allow_explicit, ValueCategory source_value_category, FunctionTemplateInstantiation instantiation);

private:
	friend class ParserSemanticServices;
	friend struct ConstExpr::EvaluationContext;
	friend class PostParseSemanticNormalizer;
	friend class FlashCpp::Tests::ScratchTransactionParserFixture;
	void checkUnaryArithmeticOperator(const UnaryOperatorNode& unary_node);

	enum class LifecycleState : uint8_t {
		ParserDetached,
		ParserAttached,
		PostParseNormalizationStarted,
		PostParseNormalizationCompleted,
	};

	Parser& parser();
	const Parser& parser() const;

	// Top-level dispatch
	void normalizeTopLevelNode(const ASTNode& node);
	void finalizeCodegenReadyTypes();

	// Declaration handlers
	void normalizeFunctionDeclaration(const FunctionDeclarationNode& func);
	void normalizeConstructorDeclaration(const ConstructorDeclarationNode& ctor);
	void normalizeDestructorDeclaration(const DestructorDeclarationNode& dtor);
	void normalizeStructDeclaration(const StructDeclarationNode& decl);
	void normalizeNamespace(const NamespaceDeclarationNode& ns);

	// Statement handler
	void normalizeStatement(const ASTNode& node, const SemanticContext& ctx);
	void normalizeBlock(const BlockNode& block, const SemanticContext& ctx);
	void normalizeStructuredBinding(const StructuredBindingNode& binding, const SemanticContext& ctx);

	// Expression handler (counts and infers types for annotatable expressions)
	SemanticExprInfo normalizeExpression(ASTNode node, const SemanticContext& ctx);
	void annotateDataMemberPointerAccess(const PointerToMemberAccessNode& access);
	void normalizeUnevaluatedOperand(ASTNode node, const SemanticContext& ctx);

	// Helpers
	void registerParametersInScope(std::span<const ASTNode> parameter_nodes);
	void normalizeParameterExpressionsInScope(std::span<const ASTNode> parameter_nodes, const SemanticContext& ctx);
	// Registers outer template bindings, parameters, and normalizes parameter
	// expressions for any callable node that has parameter_nodes(). Used by
	// normalizeFunctionDeclaration and normalizeConstructorDeclaration.
	template <typename NodeType>
	void setupNormalizedParameterScope(const NodeType& node, const SemanticContext& ctx) {
		registerOuterTemplateBindingsInScope(node);
		registerParametersInScope(node.parameter_nodes());
		normalizeParameterExpressionsInScope(node.parameter_nodes(), ctx);
	}
	CanonicalTypeId canonicalizeType(const TypeSpecifierNode& type);
	void resolveRemainingAutoReturns();
	void resolveRemainingAutoReturnsInNode(ASTNode& node);
	// Retry deferred copy-init converting-constructor annotations after lazy-member
	// drain and auto-return resolution so every call to an auto-return function that
	// was a lazy stub at annotation time is correctly annotated.
	void resolvePendingCopyInitAnnotations();
	void queuePendingReceiverCallAnnotation(const CallExprNode& call);
	size_t resolvePendingReceiverCallAnnotations();
	// When if_constexpr_decisions is provided, branch decisions are recorded in
	// that specialization-local map instead of the shared AST node.
	std::optional<TypeSpecifierNode> deducePlaceholderReturnType(const ASTNode& body, TypeCategory placeholder_type,
		std::unordered_map<const IfStatementNode*, bool>* if_constexpr_decisions);
	TypeSpecifierNode applyDecltypeAutoReturnValueCategory(
		const ASTNode& expression,
		TypeSpecifierNode type);
	TypeSpecifierNode finalizePlaceholderDeduction(TypeCategory placeholder_type, const TypeSpecifierNode& deduced_type) const;
	std::optional<TypeSpecifierNode> resolveCallableReturnType(const FunctionDeclarationNode& callable);
	std::optional<TypeSpecifierNode> resolveCallReturnType(
		const FunctionDeclarationNode& callable,
		const CallExprNode& call_expr);
	// Infer the canonical type of a simple expression without full evaluation.
	// Handles: NumericLiteralNode, BoolLiteralNode, IdentifierNode (via scope stack).
	// Returns invalid CanonicalTypeId if inference is not possible.
	CanonicalTypeId inferExpressionType(const ASTNode& node);
	SemanticAddressability inferExpressionAddressability(const ASTNode& node) const;
	void validateAggregateInitializerAppertainment(
		const StructTypeInfo& struct_info,
		const InitializerListNode& init_list,
		Token diagnostic_token);
	bool aggregateElementAppertainsWhole(const AggregateElements::Element& element, const ASTNode& clause);
	CanonicalTypeId inferExpressionResultCallType(const CallExprNode& call);
	CanonicalTypeId inferResolvedSymbolType(const ASTNode& symbol);
	CanonicalTypeId inferStaticMemberTypeFromContext(const IdentifierNode& identifier);
	CanonicalTypeId inferStaticMemberFunctionTypeFromContext(const IdentifierNode& identifier);
	ValueCategory inferExpressionValueCategory(const ASTNode& node);
	const MemberContext* getCurrentMemberContext() const;
	std::optional<ResolvedMemberAccessObjectInfo> resolveMemberAccessObjectInfo(const MemberAccessNode& member_access);
	void registerOuterTemplateBindingsInScope(const LambdaExpressionNode& lambda);
	void registerOuterTemplateBindingsInScope(const LambdaInfo& lambda_info);
	void registerOuterTemplateBindingsInScope(const StructDeclarationNode& decl);
	void registerOuterTemplateBindingsInScope(const VariableDeclarationNode& var);
	void registerOuterTemplateBindingsInScope(const FunctionDeclarationNode& func);
	void registerOuterTemplateBindingsInScope(const ConstructorDeclarationNode& ctor);
	void registerOuterTemplateBindingsInScope(const DestructorDeclarationNode& dtor);
	const void* getOverloadResolutionArgQueryKey(const ASTNode& arg) const;
	CanonicalTypeId getCodegenSynthesizedLocalType(StringHandle name) const;
	void markOverloadResolutionArgQueryAnalyzed(const ASTNode& arg);
	void cacheOverloadResolutionArgType(const ASTNode& arg, const TypeSpecifierNode& type);
	std::optional<TypeSpecifierNode> buildOverloadResolutionArgType(
		const ASTNode& arg,
		CanonicalTypeId* inferred_type_id = nullptr);
	bool tryCollectOverloadResolutionArgTypes(
		const ChunkedVector<ASTNode>& arguments,
		OverloadResolutionArgTypeVector& arg_types_out);
	bool tryCollectPointOfInstantiationOverloadResolutionArgTypes(
		const ChunkedVector<ASTNode>& arguments,
		OverloadResolutionArgTypeVector& arg_types_out);

	// Allocate a new ImplicitCastInfo entry and return its 1-based index.
	CastInfoIndex allocateCastInfo(const ImplicitCastInfo& info);
	CastInfoIndex allocateNonUserDefinedCastInfo(CanonicalTypeId source_type_id,
												 CanonicalTypeId target_type_id,
												 StandardConversionKind cast_kind);
	// Return a descriptor whose category is the member-pointer kind when
	// type_id denotes a data-member pointer, so a standard conversion records
	// the member-pointer value rather than its pointee projection.
	CanonicalTypeId memberPointerConversionRecordTypeId(CanonicalTypeId type_id);

	// Update the pinned result record that owns this expression's slot. A record
	// is published when the expression has none; dependent facts are retired when
	// the record's result identity is genuinely replaced.
	void setSlot(const ASTNode& node, const SemanticSlot& slot);
	void setSlotBySyntaxHandle(const void* handle, const SemanticSlot& slot);
	// Snapshot one pinned result record as a Kind::Record journal entry before
	// an in-place semantic refresh while a publication transaction is open, so
	// ordinary parsing does not grow the journal. Returns null for a missing or
	// stale ExprId so every caller fails closed without writing through it.
	SemanticExprInfo* beginExpressionRecordMutation(ExprId id);
	bool expressionRecordJournaledInCurrentSegment(ExprId id) const;
	void journalExpressionRecordMutation(ExprId id, const SemanticExprInfo& previous_info);

	// Implicit conversions enter through canonical identities; source declaration lookup retains a compatibility bridge.
	bool tryAnnotateConversionByTypeId(const ASTNode& expr_node, CanonicalTypeId target_type_id, CanonicalTypeId expr_type_id);
	bool annotateConversionImpl(const ASTNode& expr_node, CanonicalTypeId target_type_id, CanonicalTypeId expr_type_id);
	// Apply post-selection access, base-path, and ODR-use policy to one selected
	// conversion operator. Reference-binding consumers that record their own
	// binding instead of an expression slot still need this check.
	bool checkSelectedConversionOperatorAccess(const ASTNode& expr_node, CanonicalTypeId target_type_id,
		const UserDefinedConversionOperatorSelection& selected_conversion, SemanticContextFlags context_flags, TypeIndex source_type_index);
	bool currentContextCanAccessMember(const StructTypeInfo& owner, AccessSpecifier access) const;
	bool receiverBaseIsAccessible(TypeIndex source_type_index, TypeIndex declaring_type_index) const;
	bool conversionIsExposedByUsingDeclaration(const StructTypeInfo& source, const StructTypeInfo& declaring, StringHandle member_name) const;
	// Record a sema-selected conversion operator (with its trailing standard
	// conversion) on the argument's slot so codegen can lower it without
	// re-running lookup. Shared by the builtin/enum and nominal-target paths.
	bool annotateSelectedConversionOperator(const ASTNode& expr_node, CanonicalTypeId expr_type_id, CanonicalTypeId target_type_id,
		const UserDefinedConversionOperatorSelection& selected_conversion, SemanticContextFlags context_flags);
	std::optional<TemplateArgumentVector> deduceConversionTemplateArguments(const TemplateFunctionDeclarationNode& function_template,
		const TypeSpecifierNode& target_type);
	std::optional<UserDefinedConversionOperatorSelection> trySelectConversionFunctionTemplate(
		const TypeSpecifierNode& source_type, const TypeSpecifierNode& target_type, ConversionFunctionContext conversion_context,
		ValueCategory source_value_category, FunctionTemplateInstantiation instantiation);
	std::optional<UserDefinedConversionOperatorSelection> selectBestUserDefinedConversion(
		const TypeSpecifierNode& source_type, const TypeSpecifierNode& target_type, ConversionFunctionContext conversion_context,
		bool allow_explicit, ValueCategory source_value_category, FunctionTemplateInstantiation instantiation);
	struct ConversionFunctionTemplateCandidate;
	std::optional<UserDefinedConversionOperatorSelection> selectConversionFunctionTemplate(
		std::span<const ConversionFunctionTemplateCandidate> templates, const TypeSpecifierNode& target_type,
		ConversionFunctionContext conversion_context, ValueCategory source_value_category, FunctionTemplateInstantiation instantiation);
	std::vector<ConversionFunctionTemplateCandidate> collectConversionFunctionTemplates(const TypeSpecifierNode& source_type,
		ValueCategory source_value_category);
	std::optional<UserDefinedConversionOperatorSelection> selectBuiltinSubscriptConversionTemplate(
		const CanonicalTypeDesc& source, TypeId target, ValueCategory source_category, std::span<const ConversionFunctionTemplateCandidate> templates,
		FunctionTemplateInstantiation instantiation);
	// Explicit conversions start selection from canonical source and target TypeIds.
	bool tryAnnotateExplicitConversionByTypeId(const ASTNode& slot_expression, const ASTNode& source_expression, const TypeSpecifierNode& target_type);
	// Semantic ODR-use publication for implicitly-declared/defaulted copy and
	// move constructors and assignment operators. Identity is the owner's
	// canonical TypeId; the selected declaration is retained only as the codegen
	// emission handle.
	TypeId structuralTypeIdForStruct(const StructTypeInfo& struct_info) const;
	TypeId canonicalOwnerTypeIdForDeclaration(const FunctionDeclarationNode& function);
	void recordOdrUsedSpecialMember(TypeId owner_type_id, const StructTypeInfo& struct_info, SpecialMemberKind kind, ASTNode declaration);
	void markOdrUsedImplicitSpecialMember(const StructTypeInfo& struct_info, const ConstructorDeclarationNode& ctor);
	void markOdrUsedObjectDestructor(const TypeSpecifierNode& type);
	void markOdrUsedClassDestructor(const TypeInfo* info);
	void markOdrUsedImplicitAssignment(TypeId owner_type_id, const StructMemberFunction& assignment);
	void markOdrUsedSameTypeConstructor(const StructTypeInfo& struct_info, bool prefer_move, CVQualifier source_cv);
	bool tryAnnotateCopyInitConvertingConstructor(const ASTNode& expr_node,
												  CanonicalTypeId target_type_id,
												  const char* context_description,
												  CanonicalTypeId expr_type_id);
	// [dcl.init]/17.6.1: a glvalue of the same class initializes its destination
	// through a copy/move constructor that codegen must consume as a semantic fact.
	// By-value parameters keep the existing ABI: an implicit copy there is still a
	// plain object copy. Local initialization publishes the selected special member
	// even when it is implicit so the IR prefers that fact; a narrow
	// TypeSpecifierNode marker fallback remains for shapes with no selection.
	const ConstructorDeclarationNode* selectSameTypeInitializationConstructor(const StructTypeInfo& struct_info, const TypeSpecifierNode& source_type,
		ValueCategory source_category, bool include_implicit, const Token& source_token, SemanticConstructorSelectionDetails& selection_details);
	const ConstructorDeclarationNode* rankSameTypeConstructorCandidates(const StructTypeInfo& struct_info, TypeSpecifierNode argument_type,
		ValueCategory source_category, bool include_implicit, const Token& source_token, SemanticConstructorSelectionDetails& selection_details);
	const SemanticConstructorSelectionFact* findPublishedConstructorSelectionFact(const ASTNode& init_expr) const;
	const SemanticLambdaConversionFact* getPublishedLambdaClosureConversion(const ASTNode& node) const;
	const SemanticLambdaConversionFact* findPublishedLambdaClosureConversion(TypeIndex closure_type_index) const;
	bool tryAnnotateSameTypeCopyInitConstructor(const ASTNode& expr_node, CanonicalTypeId arg_type_id, CanonicalTypeId param_type_id,
		const TypeSpecifierNode& arg_type, const TypeSpecifierNode& param_type, bool allow_implicit_special_member, ValueCategory source_category);
	void publishInitializerConstructor(const ASTNode& init_expr, const SemanticConstructorSelectionDetails& details, CanonicalTypeId source_type_id,
		CanonicalTypeId target_type_id, ValueCategory source_category, TypeId owner_type_id, SourceLocation use_location);
	// Publish a named-storage fact at resolution time so it survives expressions
	// that never receive a general type/category result slot. The result arena
	// is the authority; the syntax-handle bridge only resolves an ExprId.
	void publishExpressionAddressability(const ASTNode& node, SemanticAddressability addressability);
	void publishQualifiedIdentifierAddressability(const ASTNode& node, SemanticAddressability addressability);
	void publishQualifiedStaticMemberQueryShape(const ASTNode& node, const QualifiedIdentifierNode& qualified_identifier);
	// [except.throw]/3: publish the operand's own canonical type before lowering.
	// The fact is validity-flagged in the scratch-journaled result arena and is
	// cleared when a later slot refresh changes the operand's semantic type.
	void publishThrowOperandType(const ASTNode& operand);
	// [expr.prim.lambda.closure]/8: publish the closure type, category, and the
	// captureless conversion result on the expression's pinned ExprId. Generic
	// lambdas keep their target-dependent conversion on boundaries 6 and 8A.
	void publishLambdaClosureConversion(const ASTNode& node, const LambdaExpressionNode& lambda);
	void publishBinaryOperationFacts(const ExpressionNode& node, const BinaryOperatorNode& bin_op);
	// Derive and publish the allocation facts of a normalized new-expression
	// from canonical array shapes. Fails closed when no structural identity or
	// representable leaf size exists; the slot must carry its ExprId by then.
	void publishNewExpressionFacts(const ExpressionNode& node, const NewExpressionNode& new_expression);
	// Publish the per-leaf initializer decisions beside the allocation fact.
	// Mirrors [dcl.init.aggr] brace elision from the published leaf count/extent
	// and uses the authoritative constructor-selection helpers; it does not
	// change lowering, which still owns emission in this slice.
	void publishNewExpressionInitializerFacts(const ExpressionNode& node, const NewExpressionNode& new_expression, const SemanticContext& ctx);
	// One policy for the operation types of a binary expression: the
	// [expr.arith.conv] type, the independent [expr.shift] RHS promotion, the
	// [expr.ass]/7 compound back-conversion, and the composite pointer type of
	// pointer comparisons. Returns nullopt when no operation type is defined.
	std::optional<SemanticBinaryOperationFacts> resolveBinaryOperationFacts(
		const BinaryOperatorNode& bin_op, CanonicalTypeId lhs_id, const CanonicalTypeDesc& lhs_desc, const CanonicalTypeDesc& rhs_desc);
	void publishResolvedBinaryOperatorResult(const ExpressionNode& node, const BinaryOperatorNode& bin_op);
	// [over.match.oper]/3.4 and /8: sema selects the `<=>` rewrite for a
	// comparison and publishes both calls on the expression's ExprId. Lowering
	// consumes the fact and fails closed when a rewritten comparison has none.
	void publishComparisonRewriteResult(const ExpressionNode& node, const BinaryOperatorNode& bin_op);
	// A slot can carry an ExprId minted by a different semantic arena (template
	// replay or speculative parsing). Validate both the arena record and its
	// CanonicalTypeId before a query materializes it through TypeContext::get().
	const SemanticExprInfo* findUsablePublishedResult(ExprId id, SemanticExprFlags required_flag) const;
	std::optional<TypeSpecifierNode> resolveBinaryOperatorOverloadResultTypeFromDeclaration(const BinaryOperatorNode& binary,
		const TypeSpecifierNode* lhs_type, const TypeSpecifierNode* rhs_type) const;
	bool tryAnnotateLocalInitSameTypeConstructor(const ASTNode& expr_node, CanonicalTypeId init_type_id, CanonicalTypeId target_type_id,
		bool allow_implicit_special_member, ValueCategory source_category);
	bool isSameTypeConstructorCallInitialization(const ASTNode& expr_node,
												 CanonicalTypeId target_type_id);
	void tryAnnotateVariableInitializationConversion(const ASTNode& init_expr,
													 CanonicalTypeId target_type_id,
													 const char* context_description,
													 bool allow_deferral);

	// Try to annotate a return expression with implicit cast info when the
	// expression type differs from the declared function return type.
	void tryAnnotateReturnConversion(const ASTNode& expr_node, const SemanticContext& ctx);

	// Annotate binary arithmetic/comparison operands with their common-type conversions.
	// The caller may pass precomputed operand type IDs to avoid re-running inference on hot paths.
	void tryAnnotateBinaryOperandConversions(const BinaryOperatorNode& bin_op, CanonicalTypeId lhs_type_id, CanonicalTypeId rhs_type_id);

	// C++20 [expr.shift]: shift operands undergo independent integral promotions,
	// NOT the usual arithmetic conversions.  Each operand is promoted separately
	// (bool/char/short → int); the result type is the promoted LHS type.
	void tryAnnotateShiftOperandPromotions(const BinaryOperatorNode& bin_op,
										   CanonicalTypeId lhs_type_id = {}, CanonicalTypeId rhs_type_id = {});

	// C++20 [expr.unary.op]: the operand of unary +, -, and ~ undergoes integral
	// promotion.  Types with conversion rank less than int (bool, char, short, etc.)
	// are promoted to int before the operator is applied.
	void tryAnnotateUnaryOperandPromotion(const UnaryOperatorNode& unary_op);

	// Annotate an expression with contextual bool conversion (C++20 [conv.bool]).
	// Used for control-flow conditions (if/while/for/do-while), ternary condition,
	// and logical operator operands (&&, ||).
	void tryAnnotateContextualBool(const ASTNode& expr_node);

	// Annotate function-call arguments with their parameter-type conversions.

	void tryAnnotateCallArgConversions(const CallExprNode& call_node);

	// Annotate member-function-call arguments with their parameter-type conversions.


	// Shared helper: annotate a single argument expression against a single parameter type.
	// Handles reference binding, converting constructors, primitive conversions, and
	// scoped-enum diagnostics.  Used by call-arg, member-call-arg, and subscript-operator
	// annotation paths.
	void tryAnnotateSingleArgConversion(const ASTNode& arg,
										const TypeSpecifierNode& param_type,
										const char* context_description);
	void annotateExpressionTypeSlot(const ASTNode& expr_node,
									CanonicalTypeId type_id,
									ValueCategory value_category);
	void annotateResolvedCallResultType(const ASTNode& call_node,
										const FunctionDeclarationNode& func_decl);
	std::optional<CallArgReferenceBindingInfo> buildCallArgReferenceBinding(const ASTNode& arg,
																			const TypeSpecifierNode& param_type,
																			const char* context_description);
	void annotateResolvedCallArgConversions(const void* call_key,
											const ChunkedVector<ASTNode>& arguments,
											const FunctionDeclarationNode& func_decl,
											const char* context_description);
	void ensureResolvedCallArgConversionsComplete(const void* call_key,
												  const ChunkedVector<ASTNode>& arguments,
												  const FunctionDeclarationNode& func_decl,
												  const char* context_description);
	void tryAnnotateCallArgConversionsImpl(const ASTNode& call_expr_node,
										   const CallInfo& call_info,
										   const void* call_key,
										   const char* context_description);
	const FunctionDeclarationNode* resolveCallArgAnnotationTarget(const CallInfo& call_info,
																 const void* call_key,
																 TypeIndex fallback_owner_type_index);
	const TypeInfo* tryResolveStructOwnerTypeInfo(const TypeInfo* type_info) const;
	const TypeInfo* tryResolveStructOwnerTypeInfoForExpression(const ASTNode& expr);
	const StructTypeInfo* tryResolveLocalCallableStructInfo(StringHandle callee_name) const;
	struct ResolvedMemberAccessInfo {
		TypeIndex owner_type_index{};
		size_t member_index = 0;
	};
	bool tryResolveMemberAccessInfo(const MemberAccessNode& member_access,
								   ResolvedMemberAccessInfo& out_info);
	TypeIndex getCurrentAccessingTypeIndex() const;
	bool sameFunctionDeclarationEntity(
		const FunctionDeclarationNode& lhs,
		const FunctionDeclarationNode& rhs) const;
	bool hasFriendClassAccess(const StructTypeInfo& member_owner,
						  TypeIndex accessing_type_index) const;
	bool hasCurrentFunctionFriendAccess(const StructTypeInfo& member_owner) const;
	void checkMemberAccess(const StructMember& member,
						   const StructTypeInfo& member_owner,
						   const Token& access_token,
						   TypeIndex object_type_index,
						   TypeIndex pointer_member_class_type_index) const;
	void checkMemberAccess(const StructStaticMember& member,
						   const StructTypeInfo& member_owner,
						   const Token& access_token) const;
	void checkMemberAccess(AccessSpecifier access,
						   const StructTypeInfo& member_owner,
						   const Token& access_token,
						   StringHandle member_name,
						   bool is_static,
						   TypeIndex object_type_index,
						   TypeIndex pointer_member_class_type_index) const;
	void checkMemberFunctionAccess(const CallExprNode& call);
	void checkMemberFunctionAddressAccess(
		const ResolvedQualifiedIdentifierInfo& member_function,
		const Token& access_token) const;
	void checkMemberFunctionAddressAccessForTarget(
		const ASTNode& expression,
		CanonicalTypeId target_type_id);
	void checkAccessControlInTemplatePattern(
		const FunctionDeclarationNode& function);
	bool isDerivedFrom(TypeIndex derived_type_index,
				   TypeIndex base_type_index,
				   bool require_accessible_path) const;
	std::optional<ResolvedIdentifierMemberInfo> tryResolveIdentifierMember(const IdentifierNode& identifier) const;

	// Annotate constructor-call arguments with their parameter-type conversions.
	void tryAnnotateConstructorCallArgConversions(const ConstructorCallNode& call_node);
	void tryAnnotateNewExpressionConstructorArgConversions(const NewExpressionNode& new_expression);
	const ConstructorDeclarationNode* tryAnnotateConstructorArgReferenceBindings(TypeId target_type, const StructTypeInfo& compatibility_struct_info,
		std::span<const ASTNode> arguments, const void* binding_key, const char* context_description, bool skip_implicit);
	const ConstructorDeclarationNode* ensureSelectedConstructorMaterialized(
		const StructTypeInfo& struct_info,
		const ConstructorDeclarationNode* ctor);

	// Phase 5 helper: if `func_decl` is a lazily-registered template member stub
	// (no definition, not implicit, belongs to a named parent struct), attempt to
	// materialize it via `ensureMemberFunctionMaterialized` and return the
	// resulting fully-defined FunctionDeclarationNode*. Returns `func_decl`
	// unchanged when the target is already materialized, not lazy, or anonymous.
	const FunctionDeclarationNode* tryMaterializeLazyCallTarget(
		const FunctionDeclarationNode* func_decl);

	const FunctionDeclarationNode* tryMaterializeLazyReceiverMemberTarget(
		const FunctionDeclarationNode* func_decl,
		const ASTNode& receiver);

	// Phase 5 Slice G item #4: receiver-aware variant. When the resolved
	// `func_decl` carries a template-pattern parent_struct_name (e.g.
	// `Box` rather than `Box$hash`), the receiver's TypeInfo gives us the
	// concrete instantiation. This marks the instantiated owner's lazy
	// member ODR-used so the drain's pass 2 can materialize it — closing
	// the coverage gap around late-materialized cross-struct member calls
	// inside substituted instantiation bodies.
	const FunctionDeclarationNode* tryMaterializeLazyCallTarget(
		const FunctionDeclarationNode* func_decl,
		const struct CallInfo& call_info);

	// Annotate InitializerListNode elements used as constructor arguments
	// with their parameter-type conversions (for direct-init syntax like `Type obj(args...)`).
	void tryAnnotateInitListConstructorArgs(
		const InitializerListNode& init_list,
		const StructTypeInfo& struct_info,
		const TypeSpecifierNode& target_type,
		const Token& declaration_token);
	void tryAnnotateParenClassTargetConversion(const InitializerListNode& init_list, const TypeSpecifierNode& target_type);
	// Selects the same-type constructor from the sema-owned fact/class view and
	// diagnoses a deleted or inaccessible winner. Returns the winner so callers
	// that ran generic overload resolution can recover it when that resolution
	// excluded every viable declaration.
	const ConstructorDeclarationNode* selectAndDiagnoseSameTypeConstructor(const StructTypeInfo& struct_info, const ASTNode& init_expr,
		const TypeSpecifierNode& source_type, const Token& source_token);

	// Annotate ternary operator branches with common-type conversions
	// (C++20 [expr.cond]/7: usual arithmetic conversions on the second and third operands).
	void tryAnnotateTernaryBranchConversions(const TernaryOperatorNode& ternary_node);

	// Resolve the callable operator() for a call expression whose callee is a struct-typed
	// variable (functor / closure). Stores the result in op_call_table_ so that codegen can
	// consume it without performing its own member-function lookup.

	void tryResolveCallableOperator(const CallExprNode& call_node);
	void tryResolveCallableOperatorImpl(const CallInfo& call_info, const void* call_key);
	void tryResolveUnaryDereferenceOperator(const UnaryOperatorNode& unary_node);
	void tryResolveUnaryAddressOfOperator(const UnaryOperatorNode& unary_node);

	// Resolve operator[] for an ArraySubscriptNode whose object is a struct type.
	// Stores the resolved FunctionDeclarationNode* in op_subscript_table_ so that codegen
	// can dispatch to the member function call path instead of pointer arithmetic.
	void tryResolveSubscriptOperator(const ArraySubscriptNode& subscript_node);
	void normalizeBuiltinSubscriptOperands(ArraySubscriptNode& subscript_node, SemanticContextFlags context_flags);
	struct BuiltinSubscriptConversion;
	std::optional<BuiltinSubscriptConversion> selectBuiltinSubscriptConversion(const CanonicalTypeDesc& source, ValueCategory source_category,
		FunctionTemplateInstantiation instantiation);

	// Scope stack for local variable type tracking (used by inferExpressionType).
	// Keys are StringHandles from the string pool (stable for the compilation lifetime).
	void pushScope();
	void popScope();
	void addLocalType(StringHandle name, CanonicalTypeId type_id);
	CanonicalTypeId lookupLocalType(StringHandle name) const;
	// True when the name resolves to a body local that can be elided on return.
	// Parameters and captures resolve outside the body scopes and cannot.
	bool namesNrvoCandidate(const IdentifierNode& identifier) const;
	// Publish one declaration-keyed NRVO fact for a normalized function body.
	// Runs after expression results exist so exit ExprIds are stable, and walks
	// statements with an explicit worklist instead of native recursion.
	void publishNrvoFact(const ASTNode& body, const NrvoFactKey& key, const NrvoReturnShape& return_shape);
	bool isNrvoCandidateVariable(const VariableDeclarationNode& variable, TypeIndex return_type_index) const;
	// True when the identifier names a by-value parameter of the innermost
	// function, which takes the rvalue-first phase of [class.copy.elision]/3.
	bool currentFunctionParameterIsByValue(const IdentifierNode& identifier) const;
	// A member declared with a template parameter type can keep the dependent
	// placeholder as its legacy TypeIndex after class-template instantiation.
	// Resolve it through the enclosing function's outer template bindings so
	// expression type inference sees the substituted type.
	std::optional<CanonicalTypeDesc> resolveDependentMemberTypeBinding(const StructMember& member) const;
	CanonicalTypeDesc materializeMemberTypeDesc(const StructMember& member, CVQualifier object_cv) const;

	// Diagnose implicit conversion from scoped enum.
	// C++11+: scoped enums do not allow implicit conversion to other types.
	// Throws CompileError if expr_node is a scoped enum and target type differs.
	void diagnoseScopedEnumConversion(const ASTNode& expr_node,
									  CanonicalTypeId target_type_id,
									  const char* context_description,
									  CanonicalTypeId expr_type_id = {});

	// Diagnose scoped enum used as operand in binary arithmetic/comparison with a
	// different type.  Per C++20, scoped enums only support relational/equality
	// operators between values of the same scoped enum type.
	void diagnoseScopedEnumBinaryOperands(BinaryOperatorNode& bin_op,
										  CanonicalTypeId lhs_type_id, CanonicalTypeId rhs_type_id);
	// [expr.static.cast]/5 admits only an implicit conversion sequence, so a
	// pointer cv conversion must be a valid [conv.qual]/3 qualification
	// conversion. C-style casts may also const_cast, so they are exempt.
	void checkStaticCastQualificationConversion(const StaticCastNode& cast_node);
	bool tryResolveLateBinaryOperatorOverload(BinaryOperatorNode& bin_op,
											  const CanonicalTypeDesc& lhs_desc,
											  const CanonicalTypeDesc& rhs_desc);
	OperatorOverloadResult tryResolveBinaryOperatorTemplateOverload(BinaryOperatorNode& bin_op,
		OverloadableOperator op_kind, const CanonicalTypeDesc& lhs_desc, const TypeSpecifierNode& rhs_type_spec);

	void journalPointerCacheWrite(const void* key);

	// State
	Parser* parser_ = nullptr;
	CompileContext& context_;
	SymbolTable& symbols_;
	TypeContext type_context_;
	CanonicalTypeId bool_type_id_{};	 // Cached canonical type for bool (interned once in constructor).
	std::vector<ImplicitCastInfo> cast_info_table_;
	SemanticPassStats stats_;
	LifecycleState lifecycle_state_ = LifecycleState::ParserDetached;
	NamespaceHandle current_definition_namespace_ = NamespaceRegistry::GLOBAL_NAMESPACE;

	// Journaled syntax-handle bridge: ExpressionNode variant address → ExprId.
	// This maps a parser-facing handle to the arena record that owns its result;
	// type, cast, category, and all published facts live only in the arena.
	struct ExpressionSlotJournalEntry {
		enum class Kind : uint8_t { Handle, Record };
		Kind kind = Kind::Handle;
		const void* handle = nullptr;
		ExprId previous_id{};
		bool had_previous = false;
		ExprId record_id{};
		SemanticExprInfo previous_info{};
	};
	std::unordered_map<const void*, ExprId> expression_handle_bridge_;
	std::vector<ExpressionSlotJournalEntry> expression_slot_journal_;
	size_t expression_slot_journal_segment_start_ = 0;

	// Side table: call-expression pointer -> resolved operator() declaration.
	// Populated by tryResolveCallableOperator for struct-typed callable objects.
	std::unordered_map<const void*, const FunctionDeclarationNode*> op_call_table_;
	std::unordered_map<const UnaryOperatorNode*, ResolvedUnaryOperatorCall> op_unary_deref_table_;
	std::unordered_map<const UnaryOperatorNode*, ResolvedUnaryOperatorCall> op_unary_address_table_;
	struct PendingMemberFunctionAddress {
		const StructTypeInfo* owner = nullptr;
		const QualifiedIdentifierNode* qualified = nullptr;
		const FunctionDeclarationNode* selected_function = nullptr;
		const TemplateFunctionDeclarationNode* selected_template = nullptr;
		std::vector<TypeSpecifierNode> target_parameter_types;
		TypeSpecifierNode target_return_type;
		TypeId target_return_type_id{};
		bool is_template = false;
	};
	std::unordered_map<const UnaryOperatorNode*, PendingMemberFunctionAddress>
		pending_member_function_addresses_;
	std::unordered_map<const UnaryOperatorNode*, MemberFunctionPointerAddressPlan>
		member_function_pointer_address_plans_;
	std::unordered_set<const UnaryOperatorNode*> analyzed_op_unary_address_queries_;
	std::unordered_map<const void*, const FunctionDeclarationNode*> resolved_direct_call_table_;
	std::unordered_set<const void*> analyzed_op_call_queries_;
	std::unordered_set<const void*> analyzed_direct_call_queries_;
	std::unordered_map<const void*, ResolvedMemberAccessInfo> resolved_member_access_table_;
	std::unordered_map<const PointerToMemberAccessNode*, DataMemberPointerAccessPlan> data_member_pointer_access_plans_;
	std::unordered_set<const void*> analyzed_member_access_queries_;
	std::unordered_map<const IdentifierNode*, ResolvedIdentifierMemberInfo> resolved_identifier_member_table_;
	bool access_check_in_template_pattern_ = false;
	std::unordered_map<const QualifiedIdentifierNode*, ResolvedQualifiedIdentifierInfo> resolved_qualified_identifier_table_;
	std::unordered_map<const void*, TypeSpecifierNode> overload_resolution_arg_types_;
	std::unordered_map<StringHandle, CanonicalTypeId> codegen_synthesized_local_types_;
	std::unordered_set<const void*> analyzed_overload_resolution_arg_queries_;
	std::unordered_map<const void*, std::vector<CallArgReferenceBindingInfo>> call_ref_bindings_;
	std::vector<OdrUsedSpecialMember> odr_used_special_members_;
	std::unordered_set<uint64_t> odr_used_special_member_keys_;
	std::unordered_map<const TernaryOperatorNode*, CanonicalTypeId> ternary_result_types_;
	std::unordered_map<const StructuredBindingNode*, StructuredBindingPlan> structured_binding_plans_;

	// Side table: ArraySubscriptNode pointer -> resolved operator[] declaration.
	// Use getResolvedOpSubscriptQuery(...) when callers must distinguish
	// "not yet analyzed" from "analyzed and no operator[] overload selected".
	std::unordered_map<const ArraySubscriptNode*, const FunctionDeclarationNode*> op_subscript_table_;
	std::unordered_set<const ArraySubscriptNode*> analyzed_op_subscript_queries_;

	// Deferred copy-init converting-constructor annotations.
	// Populated during normalizeStatement for VariableDeclarationNode when
	// tryAnnotateCopyInitConvertingConstructor fails because the init-expression
	// type is not yet known (e.g. a call to a lazy auto-return function whose
	// body has not been materialized yet). Drained by resolvePendingCopyInitAnnotations()
	// after lazy-member drain and resolveRemainingAutoReturns().
	struct PendingCopyInitAnnotation {
		ASTNode init_expr;
		CanonicalTypeId target_type_id;
	};
	std::vector<PendingCopyInitAnnotation> pending_copy_init_annotations_;
	std::vector<std::vector<PendingCopyInitAnnotation>> pending_copy_init_annotation_snapshots_;
	struct PendingReceiverCallAnnotation {
		const CallExprNode* call = nullptr;
		const FunctionDeclarationNode* owning_function = nullptr;
	};
	std::vector<PendingReceiverCallAnnotation> pending_receiver_call_annotations_;
	std::vector<std::vector<PendingReceiverCallAnnotation>> pending_receiver_call_annotation_snapshots_;
	std::vector<const void*> pointer_cache_write_journal_;
	std::vector<const FunctionDeclarationNode*> current_function_stack_;
	// Index of the scope holding the innermost function's parameters. A returned
	// name bound there is a parameter, and parameters are never NRVO candidates
	// ([class.copy.elision]), so return conversion must still select a constructor.
	std::vector<size_t> function_parameter_scope_stack_;
	std::vector<TypeIndex> private_access_context_stack_;

	// Track which function body ASTNode pointers sema has normalized.
	// Codegen uses this to skip Phase 15 warnings for functions sema never visited
	// (e.g. template instantiation member functions generated during parsing).
	std::unordered_set<const void*> normalized_bodies_;
	std::unordered_set<const void*> normalized_ast_nodes_;
	std::unordered_set<const void*> normalized_root_nodes_;
	std::vector<const StructTypeInfo*> codegen_ready_types_;
	std::unordered_set<const StructTypeInfo*> codegen_ready_type_keys_;
	std::unordered_set<const FunctionDeclarationNode*> resolving_auto_return_functions_;
	std::unordered_set<size_t> lambda_conversion_return_deductions_;

	// Scope stack: each entry maps local variable StringHandle → canonical type id.
	std::vector<std::unordered_map<StringHandle, CanonicalTypeId>> scope_stack_;

	// Enclosing implicit-member context for bodies/default initializers currently
	// being normalized. Carries both the current owner type and whether the body
	// has an implicit `this`, so sema can type both implicit members and explicit
	// `this` expressions without parser fallbacks.
	std::vector<MemberContext> member_context_stack_;
};
