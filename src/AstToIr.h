#pragma once
#include <unordered_map>
#include <unordered_set>
#include "IrGenerator.h"
#include "InlineVector.h"
#include "CanonicalArrayDecay.h"
#include "AggregateInitialization.h"
#include "CanonicalShapeTelemetry.h"
#include "SemanticTypes.h"
#include "TypeVisitSets.h"

// Forward-declare to avoid pulling SemanticAnalysis.h into every TU that includes AstToIr.h
class SemanticAnalysis;

// Runtime member-function-pointer values keep the plain callee code address
// whenever no `this` adjustment and no virtual dispatch are needed. A value that
// needs a read-only descriptor sets this tag bit; the descriptor address is the
// value with the tag cleared. x86-64 user-space text and data addresses are
// canonical below 2^63, so the sign bit cannot collide with a real address.
constexpr unsigned long long kMemberFunctionPointerDescriptorTag = 1ULL << 63;

inline std::string formatTokenLocationSuffix(const Token& token) {
	if (token.line() == 0) {
		return {};
	}
	return " at " + std::to_string(token.line()) + ":" + std::to_string(token.column());
}

// Constructor arguments arrive either as AST values or as handles into a
// FrontendContext-owned arena. Adapting both here keeps emission shared without
// copying nodes (copies would lose their sema slots).
inline const ASTNode& derefAstArgument(const ASTNode& argument) {
	return argument;
}

inline const ASTNode& derefAstArgument(const ASTNode* argument) {
	if (argument == nullptr) {
		throw InternalError("constructor argument handle is null");
	}
	return *argument;
}

// A published canonical shape is the authority for a compatibility reader's
// pointee. Bind a declaration entity when the syntax has not been stamped yet:
// that is published declaration identity, not a spelling lookup. Only nominal
// and callable shapes whose import never published a type keep the flat peel,
// which goes away with the flat projection fields. Every other status fails
// closed rather than guessing a pointee from stale projection fields.
inline std::optional<TypeId> tryImportCanonicalPointeeShape(const TypeSpecifierNode& syntax) {
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	TypeSpecifierNode bound = syntax;
	tryBindPublishedTypeEntity(bound);
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport imported = importCanonicalType(table, bound);
	if (imported.status == CanonicalTypeImportStatus::UnmigratedNominal ||
		imported.status == CanonicalTypeImportStatus::UnmigratedCallable) {
		return std::nullopt;
	}
	if (imported.status != CanonicalTypeImportStatus::Supported) {
		throw InternalError(std::string(StringBuilder()
			.append("canonical pointee import status: ")
			.append(canonicalTypeImportStatusName(imported.status))
			.commit()));
	}
	transaction.commit();
	return imported.type;
}

inline bool projectCanonicalPointee(TypeSpecifierNode& result, const TypeSpecifierNode& syntax) {
	const std::optional<TypeId> shape = tryImportCanonicalPointeeShape(syntax);
	if (!shape.has_value()) {
		return false;
	}
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	const std::optional<TypeId> pointee = canonicalPointee(table, *shape);
	if (!pointee.has_value()) {
		throw InternalError("canonical pointer pointee is missing");
	}
	if (&result != &syntax) {
		result = syntax;
	}
	projectCanonicalDerivedShape(result, table, *pointee, DerivedArrayRankZero::ClearArray);
	return true;
}

class AstToIr {
	// Explicit storage for the object an expression constructs. A local
	// initializer names its variable; a return expression names the function's
	// hidden return slot. Only the expression that constructs the result may
	// consume it, so receivers and arguments keep their own storage. The type is
	// the interned semantic descriptor (CanonicalTypeId): class identity must not
	// depend on the parser-local TypeIndex or on spelling.
	struct ResultDestination {
		enum class Kind : uint8_t { LocalObject, HiddenReturnSlot };
		Kind kind = Kind::LocalObject;
		LocalVarId local_id;
		CanonicalTypeId canonical_type_id;

		bool isLocalObject() const {
			return kind == Kind::LocalObject;
		}
		bool isHiddenReturnSlot() const {
			return kind == Kind::HiddenReturnSlot;
		}
	};

public:
	AstToIr() = delete;	// Require valid references
	AstToIr(SymbolTable& global_symbol_table, CompileContext& context, Parser& parser, SemanticAnalysis& semantic_analysis);

	void visit(const ASTNode& node);

	const Ir& getIr() const { return ir_; }

	void generateCollectedLambdas();

	void generateCollectedLocalStructMembers();
	void generateImplicitDestructors();

	void generateDeferredMemberFunctions();

	// Drain sema-published ODR-used implicit/defaulted copy and move
	// constructors into the deferred emission queue. Sema owns the ODR-use
	// decision; codegen only materializes the published declarations.
	void queueOdrUsedSpecialMembers();
	bool hasPendingOdrUsedSpecialMembers() const;

	void generateCollectedTemplateInstantiations();
	void normalizePendingSemanticRoots();

	// Queue a freshly-materialized member function/constructor body for
	// deferred codegen. Uses declaration-site namespace metadata and falls back
	// to the owning struct's namespace when needed.
	void queueDeferredMemberFunctionFromNode(
		StringHandle struct_name,
		ASTNode function_node,
		NamespaceHandle namespace_handle);
	void queueConstructorDefinition(
		const TypeInfo& type_info,
		const ConstructorDeclarationNode* constructor);
	const ConstructorDeclarationNode* ensureSynthesizedBaseConstructor(const TypeInfo& base_type_info, StructTypeInfo& base_struct_info, bool move);
	const FunctionDeclarationNode* ensureSynthesizedAssignment(const TypeInfo& type_info, StructTypeInfo& struct_info, bool move);

	// ODR-use emission for inline definitions: skip bodies until a call (or other
	// use) marks them needed, then emit from the deferred queue. In-class member
	// definitions are implicitly inline ([class.mfct]/1) and are queued on the
	// deferred member-function queue so they keep their owning class context.
	void requestInlineFunctionEmission(const FunctionDeclarationNode& node);

	// A class this TU compiled a member body for publishes a vftable that names
	// every virtual slot ([basic.def.odr]/4, [class.virtual]/11). Request the
	// deferred inline bodies of those slots so the definition references only
	// functions this TU emits.
	void requestVtableSlotMemberBodies(const StructTypeInfo& struct_info);

	// [class.dtor]/1: an in-class destructor definition is inline, so its body is
	// emitted only for classes this TU destroys. Destructor calls are IR
	// instructions, so the ODR-use scan only visits instructions appended since
	// the previous drain iteration.
	void requestDestructorBody(StringHandle owner_name);
	void requestOdrUsedDestructorBodies();

	// The backend copies a class object for a throw operand and for a catch-by-value
	// parameter outside any ConstructorCallOp. Those same-type constructors are
	// inline and ODR-used here nevertheless, so request their bodies explicitly.
	void requestSameTypeConstructorBodies(const StructTypeInfo& struct_info, CVQualifier source_cv);
	void generateDeferredInlineFunctions();
	size_t deferredMemberFunctionsPending() const {
		return deferred_member_functions_.size() - deferred_member_functions_processed_;
	}
	size_t deferredInlineFunctionsPending() const {
		return inline_emission_worklist_.size() - inline_emission_worklist_processed_;
	}

	void reserveInstructions(size_t capacity) {
		ir_.reserve(capacity);
	}

	void generateStaticMemberDeclarations();

	// Validate the special-member records of every sema-ready class entity
	// without emitting anything. Implicit default-constructor bodies are
	// emitted only on ODR-use, so the eager pass is limited to invariant checks.
	void validateImplicitDefaultConstructorEntities();

	// [class.default.ctor]/1: an implicit default constructor is an inline
	// function, so its body is emitted only for classes this TU constructs.
	void requestTrivialDefaultConstructor(const StructTypeInfo& struct_info);
	void generateTrivialDefaultConstructors();
	size_t pendingTrivialDefaultConstructors() const {
		return pending_trivial_default_constructors_.size();
	}

	/// Recursion depth cap for typeIndexContainsDependentPlaceholder checks.
	/// Public so that file-local helpers outside the class can use the same limit.
	static constexpr int kMaxPlaceholderRecursionDepth = 8;

private:
	struct MultiDimSubscriptChain {
		const ExpressionNode* root_expression = nullptr;
		std::vector<const ArraySubscriptNode*> subscripts;  // From the base dimension outward
	};

	struct MultiDimArrayAccess {
		VariableKey base_array_name;
		const DeclarationNode* base_decl = nullptr;
		PointerToArrayShape base_shape{};
	};

	struct MultiDimMemberArrayAccess {
		VariableKey object_key;
		StringHandle qualified_member_name;
		const StructMember* member_info = nullptr;
		int64_t object_relative_offset = 0;
		// True when the object named by object_key is a reference/pointer, so the
		// base operand holds an address rather than inline member storage.
		bool object_is_address = false;
		PointerToArrayShape member_shape{};
	};

	// A subscript chain rooted at a pointer-to-array dereference, e.g.
	// (*p)[i][j] with p of type T(*)[2][4] (C++20 [dcl.ptr]/1, [expr.sub]).
	struct MultiDimPointeeDerefArrayAccess {
		CanonicalTypeDesc pointee_desc{};
		PointerToArrayShape shape{};
		const ExpressionNode* deref_operand = nullptr;  // Expression yielding the pointer
	};

	struct AddressComponents {
		std::variant<StringHandle, TempVar, LocalVarId> base;			  // Base variable or temp
		ValueStorage base_storage = ValueStorage::ContainsData; // Whether the base names storage or contains an address
		std::vector<ComputeAddressOp::ArrayIndex> array_indices;	 // Array indices
		int total_member_offset = 0;						 // Accumulated member offsets
		TypeIndex final_type_index{};					  // Type identity of final result (TypeCategory embedded)
		SizeInBits final_size_bits;							// Size in bits
		PointerDepth pointer_depth;							// Pointer depth of final result
	};

	enum class DestructorSkip : uint8_t { None, OnSuccessfulReturn };

	struct ScopeVariableInfo {
		VariableKey variable_key;
		StringHandle struct_name;
		DestructorSkip skip = DestructorSkip::None;
	};

	struct FullExpressionTempDestructorInfo {
		StringHandle struct_name;
		std::variant<StringHandle, TempVar, LocalVarId> object;
		bool object_is_pointer = false;
	};

	struct ActiveSwitchContext {
		StringHandle default_label;
		std::unordered_map<const void*, StringHandle> case_label_names;
	};

	struct GlobalStaticBindingInfo {
		bool is_global_or_static = false;
		bool is_pointer_like = false;
		// A reference object's storage holds the referent's address, so a store to
		// the name must go through that address instead of replacing it.
		bool is_reference = false;
		StringHandle store_name;
		// TypeCategory is embedded in type_index; default = Void to preserve original sentinel.
		TypeIndex type_index = nativeTypeIndex(TypeCategory::Void);
		SizeInBits size_in_bits;

		// Returns the TypeCategory derived from the embedded TypeIndex.
		TypeCategory bindingType() const { return type_index.category(); }
	};

	// A statically allocated object named by an lvalue expression, resolved to
	// the storage symbol that holds it plus the byte offset of the addressed
	// subobject. A reference initializer needs the object's address, not its
	// current value, so the offset can come from a member or an array element.
	struct StaticStorageAddress {
		StringHandle symbol;
		int64_t byte_addend = 0;
		// The resolved object is itself an array, so a pointer initializer
		// performs an array-to-pointer decay instead of copying a value.
		bool is_array_object = false;
	};

	struct StructCodegenFrame {
		StringHandle saved_enclosing_function;
		StringHandle saved_enclosing_function_mangled;
		StringHandle saved_struct_name;
		bool saved_sema_normalized = false;
	};

	// Generate aggregate initialization of a struct from an InitializerListNode as a default argument.
	// Emits ConstructorCallOp + MemberStoreOps for the struct, returns a TypedValue for the temporary.
	std::optional<TypedValue> generateDefaultStructArg(const InitializerListNode& init_list, const TypeSpecifierNode& param_type);

	// Fill in default arguments for parameters that weren't explicitly provided.
	// Iterates from arg_idx to the end of param_nodes, evaluating each parameter's
	// default value and appending it to call_op.args. Stops at a trailing function
	// parameter pack (which may be omitted). Throws InternalError if a non-pack
	// parameter without a default value is encountered (indicates an overload
	// resolution bug).
	void fillInDefaultArguments(CallOp& call_op, std::span<const ASTNode> param_nodes, size_t arg_idx);
	void populateReferenceReturnInfo(CallOp& call_op, const TypeSpecifierNode& return_type);
	void populateReferenceReturnInfo(VirtualCallOp& call_op, const TypeSpecifierNode& return_type);
	TypeSpecifierNode buildFunctionSignatureReturnType(const FunctionSignature& signature) const;
	TypeIndex getFunctionSignatureReturnTypeIndex(const FunctionSignature& signature) const;
	int getFunctionSignatureReturnSizeBits(const FunctionSignature& signature) const;
	CallOp createCallOp(TempVar result, StringHandle function_name, const TypeSpecifierNode& return_type, bool is_member_function, bool is_variadic);
	CallOp createCallOp(TempVar result, StringHandle function_name, TypeIndex return_type_index, SizeInBits return_size_in_bits, bool is_member_function, bool is_variadic);
	void populateCallReturnInfo(CallOp& call_op, const TypeSpecifierNode& return_type);
	void populateIndirectCallReturnInfo(IndirectCallOp& call_op, const FunctionSignature& signature);
	ExprResult buildIndirectCallReturnResult(const FunctionSignature& signature, TempVar ret_var);
	CVReferenceQualifier functionSignatureParamRefQualifier(const FunctionSignature* signature, size_t arg_index) const;
	ExpressionContext indirectCallArgumentContext(const FunctionSignature* signature, size_t arg_index) const;
	TypedValue buildIndirectCallArgumentFromResult(const ExprResult& argument_result, const FunctionSignature* signature, size_t index, const Token& token);
	TypedValue buildIndirectCallArgument(const ASTNode& argument, const FunctionSignature* signature, size_t arg_index, const Token& token);
	void appendIndirectCallArguments(std::vector<TypedValue>& arguments, const CallExprNode& callExprNode, const FunctionSignature* signature);

	// Shared helper: build the ExprResult for a function call given its return type
	// and the TempVar holding the raw call result.  Handles:
	//   1. Reference-returning functions: sets lvalue/xvalue metadata on ret_var,
	//      auto-dereferences when context != LValueAddress, and returns the
	//      appropriate ContainsAddress / ContainsData result.
	//   2. Non-reference returns: computes result_size, type_index, ValueStorage
	//      and returns a ContainsData / ContainsAddress result.
	// Used by both generateFunctionCallIr and generateMemberFunctionCallIr to
	// avoid duplicating the ~40-line return-result epilogue.
	ExprResult buildCallReturnResult(
		const TypeSpecifierNode& return_type,
		TempVar ret_var,
		ExpressionContext context,
		const Token& source_token);
	void fillInDefaultConstructorArguments(ConstructorCallOp& ctor_op, const StructTypeInfo& struct_info);
	void emitImplicitDefaultBaseConstructorCall(const ImplicitDefaultBaseInitialization& initialization, LocalVarId owner_flag, const Token& source_token);
	// Emit the runtime dispatch-pointer stores (vtable or hidden virtual-base
	// table) for a constructor body. Shared by explicit/spelled constructors and
	// the synthetic trivial default constructor emitted after semantic analysis.
	enum class VirtualBaseDispatch : uint8_t { Exclude, Include, MostDerivedOnly };
	void emitRuntimeDispatchStores(const StructTypeInfo* struct_info, const TypeInfo* struct_type_info, StringHandle struct_name_for_ctor,
		const Token& source_token, VirtualBaseDispatch virtual_bases);
	void configureMsvcConstructorAbi(FunctionDeclOp& declaration, const StructTypeInfo* record);
	StringHandle emitMsvcMostDerivedConstructorGuard(const Token& token);
	void finalizeConstructorCallOp(
		ConstructorCallOp& ctor_op,
		const StructTypeInfo& target_struct_info,
		const Token& source_token);
	// Fill trailing default arguments for a constructor overload that has already
	// been selected, starting after the explicitly provided arguments.
	void fillInConstructorDefaultArguments(
		ConstructorCallOp& ctor_op,
		const ConstructorDeclarationNode& ctor_node,
		size_t explicit_arg_count);
	TypedValue materializeDefaultArgument(
		const ASTNode& default_expr,
		const TypeSpecifierNode& param_type_spec,
		std::string_view error_context);

	std::vector<std::vector<ScopeVariableInfo>> scope_stack_;
	TemplateVector<StructCodegenFrame, 8> struct_codegen_frame_stack_;
	TemplateVector<ActiveSwitchContext, 4> active_switch_context_stack_;

	void enterScope() {
		scope_stack_.push_back({});
	}

	void exitScope();

	// RAII guard for lazily entering and automatically exiting an IR block scope.
	// Calls enter() to open the scope (idempotent); the destructor closes it.
	// Use this when a scope is conditionally needed (e.g., range-for init-statement).
	struct IrScopeGuard {
		AstToIr& ir;
		Token token;
		bool active = false;

		explicit IrScopeGuard(AstToIr& ir_ref, Token token_arg = Token())
			: ir(ir_ref), token(token_arg) {}

		void enter() {
			if (active) {
				return;
			}
			ir.symbol_table.enter_scope(ScopeType::Block);
			ir.enterScope();
			ir.ir_.addInstruction(IrOpcode::ScopeBegin, {}, token);
			active = true;
		}

		~IrScopeGuard() {
			if (active) {
				ir.exitScope();
				ir.ir_.addInstruction(IrOpcode::ScopeEnd, {}, token);
				ir.symbol_table.exit_scope();
			}
		}

		IrScopeGuard(const IrScopeGuard&) = delete;
		IrScopeGuard& operator=(const IrScopeGuard&) = delete;
	};
	void emitActiveCatchScopeDestructors();

	// Captures function-body-scope vars (for cleanup LP), then calls exitScope().
	// Stores captured vars in pending_function_cleanup_vars_ for later LP emission.
	void exitFunctionScope();

	// Emits FunctionCleanupLP if cleanup actions or typed catch handlers are pending.
	// Must be called AFTER the function's return instruction.
	void emitPendingFunctionCleanupLP(const Token& token);
	// Registers the hidden return-slot object as an unwind cleanup action. The
	// caller must already have constructed it; the synthetic flag records that
	// completion so earlier exceptional exits do not destroy unconstructed storage.
	void registerHiddenReturnSlotCleanup(const Token& token);

	void registerVariableWithDestructor(VariableKey variable_key, StringHandle struct_name);
	void registerVariableWithDestructor(VariableKey variable_key, StringHandle struct_name, DestructorSkip skip);
	enum class ConstructorSubobject : uint8_t { Base, Member };
	LocalVarId trackConstructorObject(const Token& token);
	void markConstructorObjectConstructed(LocalVarId flag, const Token& token);
	void finishTrackedConstructor(LocalVarId owner_flag, const Token& token);
	void emitTrackedSubobjectConstruction(ConstructorCallOp&& call, const TypeInfo& type, LocalVarId owner_flag, ConstructorSubobject subobject,
		const Token& token);
	void registerFullExpressionTempDestructor(StringHandle struct_name,
											  std::variant<StringHandle, TempVar, LocalVarId> object,
											  bool object_is_pointer = false);
	void emitAndClearFullExpressionTempDestructors();

	struct CatchScopeContext {
		size_t base_depth;
		size_t try_depth;
	};

	// Phase 1 capture state: vars declared in the innermost try block scope
	bool capture_try_cleanup_ = false;
	size_t capture_try_cleanup_depth_ = 0;
	std::vector<ScopeVariableInfo> captured_try_cleanup_vars_;

	// Phase 2 capture state: vars captured by exitFunctionScope() awaiting LP emission
	std::vector<CleanupAction> pending_function_cleanup_vars_;
	std::vector<CleanupAction> pending_return_slot_cleanup_actions_;
	std::vector<CleanupAction> pending_subobject_cleanup_actions_;
	uint32_t next_synthetic_construction_flag_id_ = 0x80000000u;
	std::vector<FullExpressionTempDestructorInfo> pending_full_expression_temp_dtors_;
	TemplateVector<CatchScopeContext, 4> catch_scope_stack_;
	size_t active_try_statement_depth_ = 0;
	// Set by visitTryStatementNode() when any typed (non-catch-all) handlers are present.
	// Used by emitPendingFunctionCleanupLP() to ensure FunctionCleanupLP is always emitted
	// on ELF when ElfCatchNoMatch references need resolving.
	bool function_has_typed_catch_ = false;

	void visitFunctionDeclarationNode(const FunctionDeclarationNode& node);
	void emitUnionObjectRepresentationCopy(
		const StructTypeInfo& struct_info,
		StringHandle source_object,
		StringHandle destination_object,
		const Token& token);
	bool beginStructDeclarationCodegen(const StructDeclarationNode& node);
	void endStructDeclarationCodegen(const StructDeclarationNode& node);
	void visitStructDeclarationNode(const StructDeclarationNode& node);
	void visitNonStructOrNamespaceNode(const ASTNode& node);
	void visitEnumDeclarationNode([[maybe_unused]] const EnumDeclarationNode& node);
	void visitConstructorDeclarationNode(const ConstructorDeclarationNode& node);
	void visitDestructorDeclarationNode(const DestructorDeclarationNode& node);
	void visitNamespaceDeclarationNode(const NamespaceDeclarationNode& node);
	void visitUsingDirectiveNode(const UsingDirectiveNode& node);
	void visitUsingDeclarationNode(const UsingDeclarationNode& node);
	void visitUsingEnumNode(const UsingEnumNode& node);
	void visitNamespaceAliasNode(const NamespaceAliasNode& node);
	void visitReturnStatementNode(const ReturnStatementNode& node);
	void prepareNRVOCandidates(const ASTNode& body, const TypeSpecifierNode& return_type, const Token& owner_token);
	// Block-scope locals have no published DeclId/EntityId, and template
	// instantiations do not carry a reliable ScopeId on the copied declarator.
	// The declarator's source position is the stable, pointer-free lookup key
	// that resolves the existing per-function LocalVarId at the declaration site.
	using NRVOCandidateKey = NrvoCandidateKey;
	std::optional<NRVOCandidateKey> tryNRVOCandidateKey(const DeclarationNode& declaration) const;
	bool isPendingNRVOCandidate(const DeclarationNode& declaration) const {
		if (!pending_nrvo_candidate_) {
			return false;
		}
		const std::optional<NRVOCandidateKey> key = tryNRVOCandidateKey(declaration);
		return key.has_value() && *key == *pending_nrvo_candidate_;
	}
	void visitBlockNode(const BlockNode& node);
	void visitIfStatementNode(const IfStatementNode& node);
	void visitForStatementNode(const ForStatementNode& node);
	void visitWhileStatementNode(const WhileStatementNode& node);
	void visitDoWhileStatementNode(const DoWhileStatementNode& node);
	void visitSwitchStatementNode(const SwitchStatementNode& node);
	void visitRangedForStatementNode(const RangedForStatementNode& node);
	ASTNode makeRangedForArrayEndpoint(std::string_view array_name, const ASTNode& index, const TypeSpecifierNode& element_type);
	void visitRangedForArray(const RangedForStatementNode& node, std::string_view array_name,
							 const DeclarationNode& array_decl, StringHandle loop_start_label,
							 StringHandle loop_body_label, StringHandle loop_increment_label,
							 StringHandle loop_end_label, size_t counter);
	void visitRangedForOrderedArray(const RangedForStatementNode& node, std::string_view array_name, const DeclarationNode& array_decl,
									StringHandle loop_start_label, StringHandle loop_body_label, StringHandle loop_increment_label, StringHandle loop_end_label, size_t counter);
	void visitRangedForBeginEnd(const RangedForStatementNode& node, ASTNode range_object_expr,
								const TypeSpecifierNode& range_type, StringHandle loop_start_label,
								StringHandle loop_body_label, StringHandle loop_increment_label,
								StringHandle loop_end_label, size_t counter);
	void visitBreakStatementNode(const BreakStatementNode& node);
	void visitContinueStatementNode(const ContinueStatementNode& node);
	void visitGotoStatementNode(const GotoStatementNode& node);
	void visitLabelStatementNode(const LabelStatementNode& node);
	void visitCaseLabelNode(const CaseLabelNode& node);
	void visitDefaultLabelNode(const DefaultLabelNode& node);
	void visitTryStatementNode(const TryStatementNode& node);
	void visitThrowStatementNode(const ThrowStatementNode& node);
	void visitSehTryExceptStatementNode(const SehTryExceptStatementNode& node);
	void visitSehTryFinallyStatementNode(const SehTryFinallyStatementNode& node);
	void visitSehLeaveStatementNode(const SehLeaveStatementNode& node);
	void visitVariableDeclarationNode(const ASTNode& ast_node);
	void visitStructuredBindingNode(const ASTNode& ast_node);
	ExprResult visitExpressionNode(const ExpressionNode& exprNode,
								   ExpressionContext context = ExpressionContext::Load);
	// Lower the expression that constructs a result object directly into the
	// destination. Nested receivers and arguments still use visitExpressionNode.
	ExprResult visitExpressionNodeWithDestination(const ExpressionNode& exprNode, ExpressionContext context,
		const std::optional<ResultDestination>& destination);
	bool resultDestinationMatchesType(const ResultDestination& destination, const TypeSpecifierNode& type);
	CanonicalTypeId canonicalResultTypeId(const TypeSpecifierNode& type);
	ExprResult generateNoexceptExprIr(const NoexceptExprNode& noexcept_node);
	ExprResult generatePseudoDestructorCallIr(const PseudoDestructorCallNode& dtor);
	ExprResult generatePointerToMemberAccessIr(const PointerToMemberAccessNode& ptmNode, ExpressionContext context);
	ExprResult generateCallExprIr(const CallExprNode& callExprNode, ExpressionContext context);
	ExprResult generateCallExprIr(const CallExprNode& callExprNode, ExpressionContext context,
		const std::optional<ResultDestination>& destination);
	int calculateIdentifierSizeBits(const TypeSpecifierNode& type_node, bool is_array, std::string_view identifier_name);
	ExprResult generateIdentifierIr(const ExpressionNode& exprNode, const IdentifierNode& identifierNode, ExpressionContext context);
	// Boundary-4 conversion lowering: emit the function pointer described by a
	// sema-published captureless closure fact. No closure name-table lookup.
	ExprResult emitPublishedLambdaFunctionPointer(const SemanticLambdaConversionFact& fact, const Token& source_token);
	// Compatibility adapter for generic lambdas only (boundaries 6 and 8A),
	// whose target-dependent __invoke signature is materialized during lowering.
	std::optional<ExprResult> decayLambdaStructToFunctionPointer(
		const StructTypeInfo& struct_info, const FunctionSignature& target_signature, const Token& source_token);
	// Applies the sema-published captureless-closure to pointer-to-function
	// conversion when the source expression denotes a lambda closure and the
	// target is a function pointer. Returns nullopt for every other conversion.
	std::optional<ExprResult> tryDecayLambdaClosureToFunctionPointer(const ExprResult& source, const Token& token);
	std::optional<ExprResult> tryDecayLambdaClosureToFunctionPointer(const ExprResult& source, const TypeSpecifierNode& target_type, const Token& token);
	std::optional<ExprResult> tryDecayLambdaClosureToFunctionPointer(const ExprResult& source, TypeCategory target_category, const Token& token);
	ExprResult generateQualifiedIdentifierIr(const QualifiedIdentifierNode& qualifiedIdNode,
											ExpressionContext context);
	// Lower an access through a reference whose stored referent address is
	// already available (a frame name for a reference variable, or the loaded
	// word of a namespace-scope reference). Loads dereference once;
	// LValueAddress yields an indirect lvalue so stores reach the referent.
	ExprResult emitReferenceAccessFromAddress(std::variant<StringHandle, TempVar, LocalVarId> stored_address, const TypeSpecifierNode& type_node,
		bool referent_is_array_object, ExpressionContext context, const Token& token);
	// Load the word that a namespace-scope reference object stores: the address
	// of its referent. The result is address-only, not a dereferenceable value.
	TempVar emitGlobalStoredAddressLoad(StringHandle global_name, const Token& token);
	// Take the address of a namespace-scope object. A Load-context global value is
	// a copy in a temporary, so a consumer that needs the object's storage must
	// ask for its RIP-relative address instead of addressing that copy.
	TempVar emitGlobalObjectAddress(StringHandle global_name, const Token& token);
	// Explicit address temp for a published unqualified named-storage fact. The
	// designator is resolved by lowering; the sema kind is the authority to
	// produce an address at all.
	ExprResult emitNamedStorageLValue(StringHandle storage_name, const TypeSpecifierNode& type_node, bool is_array_object, const Token& token);
	// Resolve a statically allocated lvalue to its storage symbol and the byte
	// offset of the addressed subobject. Returns nullopt for values, temporaries,
	// and objects without static storage; callers fail closed instead of storing
	// a value where an address is required.
	std::optional<StaticStorageAddress> resolveStaticStorageAddress(const ASTNode& node, ConstExpr::EvaluationContext& evaluation_context);
	// Emitted storage symbol for a namespace-scope object or static member.
	StringHandle resolveStaticStorageSymbol(std::string_view name);
	// Emitted storage symbol for a resolved declaration symbol. Explicit asm
	// names and C language linkage stay verbatim; other data declarations use
	// their canonical namespace or static-member data symbol.
	StringHandle resolveDeclarationStorageSymbol(const ASTNode& symbol);
	ExprResult generateNumericLiteralIr(const NumericLiteralNode& numericLiteralNode);
	ExprResult generateTypeConversion(const ExprResult& operands, TypeCategory fromType, TypeCategory toType, const Token& source_token);
	// Variant that carries the sema cast kind. [conv.bool] is routed to the
	// shared zero test from the cast kind rather than from operand metadata,
	// because an object pointer is otherwise indistinguishable from a struct
	// object (both Struct category, Struct IR type, pointer depth 0).
	ExprResult generateTypeConversion(const ExprResult& operands, TypeCategory fromType, TypeCategory toType, StandardConversionKind cast_kind, const Token& source_token);
	// Materialize a normalized bool8 prvalue from an integer/pointer-like value
	// by testing it against zero (C++20 [conv.bool]). Shared by the contextual
	// bool path and by pointer/array-to-bool standard conversions.
	ExprResult emitNonZeroBoolValue(ExprResult operand, const Token& source_token);
	// Apply sema-annotated contextual bool conversion to a condition expression.
	// If the sema pass annotated the condition with BooleanConversion (e.g. float→bool),
	// emit the proper type conversion.  Falls back to a local conversion for
	// floating-point types when no annotation is present.
	ExprResult applyConditionBoolConversion(ExprResult condition, const ASTNode& cond_node, const Token& source_token);
	// Apply sema-annotated or standard implicit conversion for a constructor/function
	// argument. Checks the sema slot for the argument expression first; falls back to
	// can_convert_type for plain primitive scalars. Returns the (possibly converted)
	// ExprResult. param_type must not be null.
	ExprResult applyConstructorArgConversion(ExprResult arg_result, const ASTNode& arg_expr,
											 const TypeSpecifierNode& param_type, const Token& source_token);
	std::optional<ExprResult> materializeSelectedConvertingConstructor(
		ExprResult source_result,
		const ASTNode& source_expr,
		const TypeSpecifierNode& target_type,
		const ConstructorDeclarationNode& selected_ctor,
		const Token& source_token,
		bool use_return_slot,
		std::optional<int64_t> source_base_class_offset);
	std::optional<ExprResult> tryMaterializeSemaSelectedConvertingConstructor(
		ExprResult source_result,
		const ASTNode& source_expr,
		const TypeSpecifierNode& target_type,
		const Token& source_token,
		bool use_return_slot = false);
	/// Convert a scalar source value to the referred-to type of a const/rvalue-reference
	/// parameter and materialize it into a stack temporary, returning the address as a TypedValue.
	/// Precondition: ref_param_type.is_reference() || ref_param_type.is_rvalue_reference()
	TypedValue materializeConvertedReferenceArgument(
		ExprResult source_result,
		const TypeSpecifierNode& ref_param_type,
		const Token& source_token);
	// Read the sema-annotated conversion target type for an expression node.
	// Returns TypeCategory::Invalid if no annotation exists or if either endpoint is a struct.
	TypeCategory getSemaAnnotatedTargetType(const ASTNode& node) const;
	ExprResult generateStringLiteralIr(const StringLiteralNode& stringLiteralNode);
	GlobalStaticBindingInfo resolveGlobalOrStaticBinding(const IdentifierNode& identifier);
	std::optional<AddressComponents> analyzeAddressExpression(
		const ExpressionNode& expr,
		int accumulated_offset);
	std::optional<AddressComponents> makeAddressComponentsFromEvaluatedResult(
		const ExprResult& expr_result,
		int accumulated_offset) const;
	bool exprResultAlreadyHoldsRuntimeAddress(const ExprResult& expr_result) const;
	ExprResult materializeAddressResult(
		const ExpressionNode& expr,
		ExprResult expr_result,
		const Token& token);
	ExprResult generateUnaryOperatorIr(const UnaryOperatorNode& unaryOperatorNode,
									   ExpressionContext context = ExpressionContext::Load);
	ExprResult generateTernaryOperatorIr(const TernaryOperatorNode& ternaryNode,
										ExpressionContext context);
	ExprResult generateLogicalOperatorIr(const BinaryOperatorNode& binaryOperatorNode);
	ExprResult generateBinaryOperatorIr(const BinaryOperatorNode& binaryOperatorNode, const ExpressionNode& expression_node);
	std::string_view generateMangledNameForCall(std::string_view name, const TypeSpecifierNode& return_type, std::span<const TypeSpecifierNode> param_types, bool is_variadic, StringHandle struct_name, NamespaceHandle namespace_handle, bool is_const_method);
	std::string_view generateMangledNameForCall(std::string_view name, const TypeSpecifierNode& return_type, std::span<const ASTNode> param_nodes, bool is_variadic, StringHandle struct_name, NamespaceHandle namespace_handle, bool is_const_method);
	std::string_view generateMangledNameForCall(const FunctionDeclarationNode& func_node, StringHandle struct_name_override, NamespaceHandle namespace_handle);
	std::optional<ExprResult> tryGenerateIntrinsicIr(std::string_view func_name, const CallExprNode& callExprNode);
	ExprResult generateBuiltinAbsIntIntrinsic(const CallExprNode& callExprNode);
	ExprResult generateBuiltinAbsFloatIntrinsic(const CallExprNode& callExprNode, std::string_view func_name);
	bool isVaListPointerType(const ASTNode& arg, const ExprResult& ir_result) const;
	ExprResult generateVaArgIntrinsic(const CallExprNode& callExprNode);
	ExprResult generateBuiltinBitCastIntrinsic(const CallExprNode& callExprNode);
	ExprResult generateVaStartIntrinsic(const CallExprNode& callExprNode);
	ExprResult generateBuiltinNoOpIntrinsic(const CallExprNode& callExprNode, std::string_view func_name);
	ExprResult generateBuiltinUnreachableIntrinsic(const CallExprNode& callExprNode);
	ExprResult generateBuiltinAssumeIntrinsic(const CallExprNode& callExprNode);
	ExprResult generateBuiltinExpectIntrinsic(const CallExprNode& callExprNode);
	ExprResult generateBuiltinIdentityIntrinsic(const CallExprNode& callExprNode, std::string_view func_name);
	ExprResult generateBuiltinLaunderIntrinsic(const CallExprNode& callExprNode);
	ExprResult generateGetExceptionCodeIntrinsic(const CallExprNode& callExprNode);
	ExprResult generateAbnormalTerminationIntrinsic(const CallExprNode& callExprNode);
	ExprResult generateGetExceptionInformationIntrinsic(const CallExprNode& callExprNode);

	ExprResult generateFunctionCallIr(const CallExprNode& callExprNode, ExpressionContext context);

	ExprResult generateMemberFunctionCallIr(const CallExprNode& callExprNode, ExpressionContext context);
	ExprResult generateFunctionCallIr(const CallExprNode& callExprNode, ExpressionContext context, const void* sema_call_key);
	ExprResult generateFunctionCallIr(const CallExprNode& callExprNode, ExpressionContext context, const void* sema_call_key,
		const std::optional<ResultDestination>& destination);
	ExprResult generateMemberFunctionCallIr(const CallExprNode& callExprNode, ExpressionContext context, const void* sema_call_key);
	ExprResult generateMemberFunctionCallIr(const CallExprNode& callExprNode, ExpressionContext context, const void* sema_call_key,
		TypeIndex receiver_owner_type_index);
	ExprResult generateMemberFunctionCallIr(const CallExprNode& callExprNode, ExpressionContext context, const void* sema_call_key,
		TypeIndex receiver_owner_type_index, const std::optional<ResultDestination>& destination);
	ExprResult generateMemberFunctionCallIr(const CallExprNode& callExprNode, ExpressionContext context,
		const std::optional<ResultDestination>& destination);
	ExprResult generateMemberFunctionCallIr(const CallExprNode& callExprNode, ExpressionContext context, const void* sema_call_key,
		const std::optional<ResultDestination>& destination);
	ExprResult generateMemberFunctionCallIrBody(const CallExprNode& callExprNode, ExpressionContext context, const void* sema_call_key,
		TypeIndex receiver_owner_type_index, const ExprResult* precomputed_receiver,
		const std::optional<ResultDestination>& destination);
	std::optional<ExprResult> tryGenerateMemberPointerCallIr(const CallExprNode& callExprNode, const PointerToMemberAccessNode& access,
		const std::optional<ResultDestination>& destination);
	MultiDimSubscriptChain collectMultiDimSubscriptChain(const ArraySubscriptNode& subscript);
	std::optional<MultiDimMemberArrayAccess> resolveMultiDimMemberArrayBase(
		const MultiDimSubscriptChain& chain);
	std::optional<MultiDimArrayAccess> resolveMultiDimIdentifierArrayBase(
		const MultiDimSubscriptChain& chain);
	std::optional<MultiDimPointeeDerefArrayAccess> resolveMultiDimPointeeDerefArrayBase(
		const MultiDimSubscriptChain& chain);
	std::vector<size_t> getEffectiveArrayDimensionsForCodegen(const DeclarationNode& decl) const;
	size_t getEffectiveArrayDimensionCountForCodegen(const DeclarationNode& decl) const;
	// The published canonical type of an expression operand, read from the
	// declaration for an identifier and from the sema slot otherwise. Pointer
	// presence and [conv.array] decay both classify from this identity.
	TypeId canonicalOperandStructuralTypeId(const ASTNode& operand) const;
	// The one canonical [conv.array]/[expr.sub] step for an operand: array
	// element or pointer pointee, with its object stride. Consumers that need to
	// decay an array or index through a pointer read this instead of deriving a
	// stride from the expression result type.
	std::optional<CanonicalArrayDecayStep> canonicalArrayDecayStepForOperand(const ASTNode& operand) const;
	TypedValue lowerSubscriptIndex(const ArraySubscriptNode& subscript);
	TempVar emitRowMajorSubscriptIndex(const MultiDimSubscriptChain& chain, std::span<const size_t> dimensions,
		std::span<const std::optional<TypedValue>> leading_indices, const Token& token);
	ExprResult emitSubscriptAccess(ArrayAccessOp access, TypeIndex result_type, SizeInBits result_size, PointerDepth result_pointer_depth,
		ValueStorage result_storage, ExpressionContext context, const Token& token);
	ExprResult generateArraySubscriptIr(const ArraySubscriptNode& arraySubscriptNode,
										ExpressionContext context = ExpressionContext::Load);
	bool validateAndSetupIdentifierMemberAccess(
		std::string_view object_name,
		std::variant<StringHandle, TempVar, LocalVarId>& base_object,
		TypeIndex& base_type_index,
		bool& is_pointer_dereference);
	bool extractBaseFromOperands(
		const ExprResult& operands,
		std::variant<StringHandle, TempVar, LocalVarId>& base_object,
		TypeIndex& base_type_index,
		std::string_view error_context);
	static ExprResult makeMemberResult(SizeInBits size_bits, TempVar result_var, TypeIndex type_index, PointerDepth pointer_depth, ValueStorage storage);
	bool setupBaseFromIdentifier(
		const IdentifierNode& identifier,
		const Token& member_token,
		std::variant<StringHandle, TempVar, LocalVarId>& base_object,
		TypeIndex& base_type_index,
		bool& is_pointer_dereference);
	ExprResult generateMemberAccessIr(const MemberAccessNode& memberAccessNode,
									  ExpressionContext context = ExpressionContext::Load);
	ExprResult generateSizeofIr(const SizeofExprNode& sizeofNode);
	ExprResult generateAlignofIr(const AlignofExprNode& alignofNode);
	ExprResult generateOffsetofIr(const OffsetofExprNode& offsetofNode);
	bool isScalarType(TypeCategory type, bool is_reference, size_t pointer_depth) const;
	bool isArithmeticType(TypeCategory type) const;
	bool isFundamentalType(TypeCategory type) const;
	bool shouldDeferImplicitConstructorCodegen(const ConstructorDeclarationNode& ctor) const;
	ExprResult generateTypeTraitIr(const TypeTraitExprNode& traitNode);
	ExprResult generateNewExpressionIr(const ExpressionNode& node, const NewExpressionNode& newExpr);
	ExprResult generateDeleteExpressionIr(const DeleteExpressionNode& deleteExpr);
	bool requestImplicitDestructor(const StructTypeInfo& record);
	bool needsDestructorCleanup(const StructTypeInfo& record);
	enum class DeletingDestructorLinkage : uint8_t { Inline, OutOfLine };
	void emitCoffDeletingDestructors(StringHandle owner, const StructTypeInfo& record, DeletingDestructorLinkage linkage, const Token& token);
	void emitReverseArrayDestructors(IrValue pointer, IrValue count, StringHandle struct_name, size_t element_size, const Token& token);
	void emitArrayDestructionAndDeallocation(IrValue pointer, StringHandle struct_name, size_t element_size, const Token& token);
	std::variant<StringHandle, TempVar, LocalVarId> extractBaseOperand(
		const ExprResult& expr_operands,
		TempVar fallback_var,
		const char* cast_name = "cast");
	void markReferenceMetadata(
		const ExprResult& expr_operands,
		TempVar result_var,
		TypeCategory target_type,
		int target_size,
		bool is_rvalue_ref,
		const char* cast_name = "cast");
	void generateAddressOfForReference(
		const std::variant<StringHandle, TempVar, LocalVarId>& base,
		TempVar result_var,
		TypeCategory target_type,
		int target_size,
		const Token& token,
		const char* cast_name = "cast");
	ExprResult handleRValueReferenceCast(
		const ExprResult& expr_operands,
		int target_size,
		TypeIndex target_type_index,
		const Token& token,
		const char* cast_name);
	ExprResult handleLValueReferenceCast(
		const ExprResult& expr_operands,
		int target_size,
		TypeIndex target_type_index,
		const Token& token,
		const char* cast_name);
	ExprResult generateStaticCastIr(const StaticCastNode& staticCastNode);
	ExprResult generateTypeidIr(const TypeidNode& typeidNode);
	ExprResult generateDynamicCastIr(const DynamicCastNode& dynamicCastNode);
	ExprResult generateConstCastIr(const ConstCastNode& constCastNode);
	ExprResult generateReinterpretCastIr(const ReinterpretCastNode& reinterpretCastNode);
	LambdaInfo collectLambdaForDeferredGeneration(const LambdaExpressionNode& lambda);
	ExprResult generateLambdaExpressionIr(const LambdaExpressionNode& lambda, std::string_view target_var_name, LocalVarId target_var_id);
	void generateLambdaFunctions(LambdaInfo& lambda_info);
	void generateLambdaOperatorCallFunction(LambdaInfo& lambda_info);
	void generateLambdaInvokeFunction(LambdaInfo& lambda_info);
	StringHandle computeLambdaInvokeMangledName(const LambdaInfo& lambda_info);
	LambdaInfo& materializeLambdaInstantiation(LambdaInfo& base, std::span<const FunctionType> target_parameters,
		const TypeSpecifierNode& target_return_type);
	LambdaInfo& materializeLambdaCallInstantiation(
		LambdaInfo& base, std::span<const std::pair<size_t, TypeSpecifierNode>> deduced_types);
	void addCapturedVariablesToSymbolTable(std::span<const LambdaCaptureNode> captures,
										   std::span<const ASTNode> captured_var_decls);

	// Creates an EvaluationContext pre-populated with parser and sema for codegen use.
	ConstExpr::EvaluationContext makeEvalContext(const SymbolTable& symbols) const;

	// ── inline private helpers (IrGenerator_Visitors_TypeInit.cpp) ──
	// Helper: resolve self-referential struct types in template instantiations.
	// When a template member function references its own class (e.g., const W& in W<T>::operator+=),
	// the type_index may point to the unfinalized template base. This resolves it to the
	// enclosing instantiated struct's type_index by mutating `type` in-place.
	// Delegates to resolveSelfRefParamIndex's exact declaration identity for [temp.local].
	static void resolveSelfReferentialType(TypeSpecifierNode& type, TypeIndex enclosing_type_index);

	// Helper: generate a member function call for user-defined operator++/-- overloads on structs.
	// Returns the IR operands {result_type, SizeInBits{result_size}, ret_var, result_type_index} on success,
	// or std::nullopt if no overload was found.
	std::optional<ExprResult> generateUnaryIncDecOverloadCall(
		OverloadableOperator op_kind,  // Increment or Decrement
		TypeCategory operandType,
		const ExprResult& operandIrResult,
		bool is_prefix);

	// Helper: generate built-in pointer or integer increment/decrement IR.
	// Handles pointer arithmetic (add/subtract element_size) and integer pre/post inc/dec.
	// is_increment: true for ++, false for --
	ExprResult generateBuiltinIncDec(
		bool is_increment,
		bool is_prefix,
		bool operandHandledAsIdentifier,
		const UnaryOperatorNode& unaryOperatorNode,
		const ExprResult& operandIrResult,
		TypeCategory operandType,
		TempVar result_var);

	// Helper function to resolve template parameter size from struct name
	// This is used by both ConstExpr evaluator and IR generation for sizeof(T)
	// where T is a template parameter in a template class member function
	static size_t resolveTemplateSizeFromStructName(std::string_view struct_name);

	// Helper function to try evaluating sizeof/alignof using ConstExprEvaluator
	// Returns the evaluated operands if successful, empty vector otherwise
	ExprResult makeScalarConstexprEvalResult(const ConstExpr::EvalResult& eval_result) {
		if (eval_result.success() &&
			!eval_result.is_array &&
			!eval_result.object_type_index.is_valid() &&
			!eval_result.pointer_to_var.isValid()) {
			TypeCategory cat = TypeCategory::UnsignedLongLong;
			int size_bits = 64;
			if (eval_result.exact_type.has_value()) {
				const TypeSpecifierNode& exact = *eval_result.exact_type;
				cat = exact.category();
				size_bits = exact.size_in_bits();
			} else {
				return ExprResult{};
			}
			if (!is_primitive_type(cat) && cat != TypeCategory::Enum) {
				return ExprResult{};
			}

			IrOperand operand_value{0ULL};
			if (std::holds_alternative<bool>(eval_result.value)) {
				operand_value = IrOperand{std::get<bool>(eval_result.value) ? 1ULL : 0ULL};
			} else if (std::holds_alternative<long long>(eval_result.value)) {
				operand_value = IrOperand{static_cast<unsigned long long>(std::get<long long>(eval_result.value))};
			} else if (std::holds_alternative<unsigned long long>(eval_result.value)) {
				operand_value = IrOperand{std::get<unsigned long long>(eval_result.value)};
			} else if (std::holds_alternative<double>(eval_result.value)) {
				operand_value = IrOperand{std::get<double>(eval_result.value)};
			}

			return makeExprResult(
				nativeTypeIndex(cat),
				SizeInBits{size_bits},
				std::move(operand_value),
				PointerDepth{},
				ValueStorage::ContainsData);
		}
		return ExprResult{};
	}

	template <typename NodeType>
	ExprResult tryEvaluateAsConstExpr(const NodeType& node) {
		// Try to evaluate as a constant expression first
		ConstExpr::EvaluationContext ctx = makeEvalContext(symbol_table);

		// Pass global symbol table for resolving global variables in sizeof etc.
		if (global_symbol_table_) {
			ctx.global_symbols = global_symbol_table_;
		}

		// If we're in a member function, set the struct_info in the context
		// This allows sizeof(T) to resolve template parameters from the struct
		if (current_struct_name_.isValid()) {
			auto struct_type_it = getTypesByNameMap().find(current_struct_name_);
			if (struct_type_it != getTypesByNameMap().end()) {
				const TypeInfo* struct_type_info = struct_type_it->second;
				ctx.struct_info = struct_type_info->getStructInfo();
			}
		}

		auto expr_node = ASTNode::emplace_node<ExpressionNode>(node);
		auto eval_result = ConstExpr::Evaluator::evaluate(expr_node, ctx);

		if (eval_result.success() &&
			!eval_result.is_array &&
			!eval_result.object_type_index.is_valid() &&
			!eval_result.pointer_to_var.isValid()) {
			// For general expression folding we require exact_type to preserve sema
			// conversion behavior. For sizeof/alignof, evaluator results are always
			// size_t-like integer constants, so allow missing exact_type and use model-aware size_t.
			constexpr bool allow_untyped_sizeof_alignof =
				std::is_same_v<NodeType, SizeofExprNode> ||
				std::is_same_v<NodeType, AlignofExprNode>;

			TypeCategory cat = TypeCategory::UnsignedLongLong;
			int size_bits = 64;
			if (eval_result.exact_type.has_value()) {
				const TypeSpecifierNode& exact = *eval_result.exact_type;
				cat = exact.category();
				size_bits = exact.size_in_bits();
			} else if (allow_untyped_sizeof_alignof) {
				// sizeof/alignof return size_t, which is model-dependent.
				cat = (g_target_data_model == TargetDataModel::LLP64)
					? TypeCategory::UnsignedLongLong
					: TypeCategory::UnsignedLong;
				size_bits = get_type_size_bits(cat);
			} else {
				return ExprResult{};
			}
			if (!eval_result.exact_type.has_value()) {
				eval_result.set_exact_type(TypeSpecifierNode(cat, TypeQualifier::None, size_bits, Token{}, CVQualifier::None));
			}
			// Non-primitive types (structs, etc.) cannot be folded to a scalar constant.
			if (!is_primitive_type(cat) && cat != TypeCategory::Enum) {
				return ExprResult{};
			}

			// Build the IrOperand with the correctly typed value
			IrOperand operand_value{0ULL};
			if (std::holds_alternative<bool>(eval_result.value)) {
				operand_value = IrOperand{std::get<bool>(eval_result.value) ? 1ULL : 0ULL};
			} else if (std::holds_alternative<long long>(eval_result.value)) {
				operand_value = IrOperand{static_cast<unsigned long long>(std::get<long long>(eval_result.value))};
			} else if (std::holds_alternative<unsigned long long>(eval_result.value)) {
				operand_value = IrOperand{std::get<unsigned long long>(eval_result.value)};
			} else if (std::holds_alternative<double>(eval_result.value)) {
				operand_value = IrOperand{std::get<double>(eval_result.value)};
			}

			return makeExprResult(nativeTypeIndex(cat), SizeInBits{size_bits}, std::move(operand_value), PointerDepth{}, ValueStorage::ContainsData);
		}

		// Return default ExprResult if evaluation failed
		return ExprResult{};
	}

	// Pack a struct aggregate initializer into raw bytes for static/global storage.
	// Callers provide the scalar evaluator so the same member walk can be reused for
	// globals, inline static members, and template-instantiated static members.
	template <typename EvalFn>
	void fillAggregateInitData(
		std::vector<char>& init_data,
		const StructTypeInfo& struct_info,
		const InitializerListNode& init_list,
		EvalFn& eval_to_value,
		size_t base_offset = 0,
		size_t depth = 0) {
		constexpr size_t kFillStructMaxDepth = 64;
		if (depth >= kFillStructMaxDepth) {
			FLASH_LOG(Codegen, Warning, "fillAggregateInitData: maximum nesting depth (", kFillStructMaxDepth, ") exceeded, skipping remaining members");
			return;
		}

		// This fallback runs when constant evaluation cannot materialize the
		// aggregate, so it still has to place every clause at the layout offset of
		// the base subobject or member it appertains to. Base clauses are not one
		// per base: a brace-elided base consumes every clause its own aggregate
		// leaves need. Reuse the shared partition so the fallback cannot shift
		// later clauses onto the wrong member.
		const AggregateInitialization::BasePartition partition = AggregateInitialization::partitionBases(
			struct_info,
			init_list,
			[this](const AggregateElements::Element& element, const ASTNode& clause) {
				const std::optional<TypeSpecifierNode> source_type = tryBuildCodegenOverloadResolutionArgType(clause);
				return source_type.has_value() && AggregateInitialization::acceptsWholeExpression(element, *source_type, clause);
			});
		if (partition.excess_clause.has_value()) {
			throw InternalError("aggregate fallback initializer has more clauses than aggregate elements");
		}
		if (partition.empty_element_clause.has_value()) {
			throw InternalError("aggregate fallback initializer needs explicit braces for an empty element");
		}
		for (size_t base_index = 0; base_index < struct_info.base_classes.size(); ++base_index) {
			const AggregateInitialization::ElementAssignment& assignment = partition.base_elements[base_index];
			if (assignment.range.empty()) {
				continue;
			}
			const BaseClassSpecifier& base = struct_info.base_classes[base_index];
			const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
			const StructTypeInfo* base_struct_info = base_type_info != nullptr ? base_type_info->getStructInfo() : nullptr;
			if (base_struct_info == nullptr) {
				throw InternalError("aggregate fallback base has no struct type metadata");
			}
			const size_t abs_base_offset = base_offset + base.offset;
			if (assignment.form == AggregateInitialization::InitializationForm::Braced) {
				const InitializerListNode& base_init_list = init_list.initializers()[assignment.range.begin].as<InitializerListNode>();
				fillAggregateInitData(init_data, *base_struct_info, base_init_list, eval_to_value, abs_base_offset, depth + 1);
			} else if (assignment.form == AggregateInitialization::InitializationForm::BraceElided) {
				InitializerListNode base_init_list;
				for (size_t clause_index = assignment.range.begin; clause_index < assignment.range.end; ++clause_index) {
					base_init_list.add_initializer(init_list.initializers()[clause_index]);
				}
				fillAggregateInitData(init_data, *base_struct_info, base_init_list, eval_to_value, abs_base_offset, depth + 1);
			} else {
				// A whole-expression base initializer denotes an object, not a scalar
				// leaf this fallback can pack. Materialization handles it before this
				// path; reaching here means that value could not be evaluated.
				throw InternalError("aggregate fallback cannot lower a whole-expression base initializer");
			}
		}

		size_t positional_index = 0;
		for (size_t i = partition.member_begin; i < init_list.size(); ++i) {
			StringHandle member_name;
			if (init_list.is_designated(i)) {
				member_name = init_list.member_name(i);
			} else if (positional_index < struct_info.members.size()) {
				member_name = struct_info.members[positional_index].getName();
				++positional_index;
			} else {
				break;
			}

			for (const auto& member : struct_info.members) {
				if (member.getName() != member_name) {
					continue;
				}

				size_t abs_offset = base_offset + member.offset;
				const ASTNode& member_init = init_list.initializers()[i];
				if (member_init.is<InitializerListNode>() &&
					isIrStructType(toIrType(member.memberType()))) {
					if (const TypeInfo* nested_type_info = tryGetTypeInfo(member.type_index)) {
						const StructTypeInfo* nested_struct = nested_type_info->getStructInfo();
						if (nested_struct) {
							fillAggregateInitData(init_data, *nested_struct, member_init.as<InitializerListNode>(), eval_to_value, abs_offset, depth + 1);
						}
						break;
					}
				}

				const bool member_object_pointer = member.memberType() == TypeCategory::MemberObjectPointer ||
					(member.canonical_type_id &&
						isCanonicalMemberObjectPointerType(requireFrontendContext().canonicalTypes(), member.canonical_type_id));
				unsigned long long value = eval_to_value(member_init, member_object_pointer ? TypeCategory::MemberObjectPointer : member.memberType());
				if (member.bitfield_width.has_value()) {
					size_t width = *member.bitfield_width;
					size_t bit_offset = member.bitfield_bit_offset;
					unsigned long long mask = (width < 64) ? ((1ULL << width) - 1) : ~0ULL;
					value &= mask;
					unsigned long long existing = 0;
					for (size_t byte_index = 0; byte_index < member.size && (abs_offset + byte_index) < init_data.size(); ++byte_index) {
						existing |= (static_cast<unsigned long long>(static_cast<unsigned char>(init_data[abs_offset + byte_index])) << (byte_index * 8));
					}
					existing |= (value << bit_offset);
					for (size_t byte_index = 0; byte_index < member.size && (abs_offset + byte_index) < init_data.size(); ++byte_index) {
						init_data[abs_offset + byte_index] = static_cast<char>((existing >> (byte_index * 8)) & 0xFF);
					}
				} else {
					for (size_t byte_index = 0; byte_index < member.size && (abs_offset + byte_index) < init_data.size(); ++byte_index) {
						init_data[abs_offset + byte_index] = static_cast<char>((value >> (byte_index * 8)) & 0xFF);
					}
				}
				break;
			}
		}
	}

	// Materialize a struct initializer for static/global storage emission.
	// Tries constructor-based materialization first so non-aggregate types keep
	// C++20 constructor semantics; if no matching constructor exists, falls back
	// to aggregate materialization for true aggregates.
	ConstExpr::EvalResult materializeStructInitializerForStaticStorage(
		const StructTypeInfo& target_struct_info,
		TypeIndex target_type_index,
		const InitializerListNode& target_init_list,
		ConstExpr::EvaluationContext& evaluation_context) {
		ChunkedVector<ASTNode> ctor_args;
		for (const ASTNode& arg : target_init_list.initializers()) {
			ctor_args.push_back(arg);
		}
		if (auto ctor_result = ConstExpr::Evaluator::try_materialize_struct_from_ctor_args(
				&target_struct_info,
				target_type_index,
				ctor_args,
				evaluation_context,
				false,
				nullptr,
				nullptr,
				false)) {
			return std::move(*ctor_result);
		}
		return ConstExpr::Evaluator::materialize_aggregate_object_value(
			&target_struct_info,
			target_type_index,
			target_init_list,
			evaluation_context,
			nullptr);
	}

	// Recursively zero-initialize all scalar leaf members of a struct.
	// For sub-members that are themselves structs (> 64 bits), recurse instead of
	// emitting a single MemberStore with 0ULL (which would only zero the first 8 bytes).
	void emitRecursiveZeroFill(
		const StructTypeInfo& struct_info,
		StringHandle base_object,
		int base_offset,
		const Token& token);
	void emitRecursiveZeroFill(
		const StructTypeInfo& struct_info,
		std::variant<StringHandle, TempVar, LocalVarId> base_object,
		int base_offset,
		bool base_object_is_pointer,
		const Token& token);
	void emitZeroInitializedMember(
		const StructMember& member,
		std::variant<StringHandle, TempVar, LocalVarId> base_object,
		int base_offset,
		bool base_object_is_pointer,
		const Token& token);

	// Implementation of recursive nested member store generation
	bool tryEmitArrayMemberStores(
		const StructMember& member,
		const InitializerListNode& init_list,
		std::variant<StringHandle, TempVar, LocalVarId> base_object,
		int base_offset,
		const Token& token);
	bool tryEmitArrayMemberStores(
		const StructMember& member,
		const InitializerListNode& init_list,
		std::variant<StringHandle, TempVar, LocalVarId> base_object,
		int base_offset,
		bool base_object_is_pointer,
		const Token& token);

	void generateNestedMemberStores(
		const StructTypeInfo& struct_info,
		const InitializerListNode& init_list,
		std::variant<StringHandle, TempVar, LocalVarId> base_object,
		int base_offset,
		const Token& token);
	void generateNestedMemberStores(
		const StructTypeInfo& struct_info,
		const InitializerListNode& init_list,
		std::variant<StringHandle, TempVar, LocalVarId> base_object,
		int base_offset,
		bool base_object_is_pointer,
		const Token& token);
	ExprResult convertAggregateMemberInitializer(const StructMember& member, const ExprResult& initializer, const Token& token);

	// Helper function to route a misparsed member-call syntax through ordinary free-call lowering.
	// When available, the original unified CallExprNode is preferred so the fallback preserves
	// shared call metadata without re-materializing an ad-hoc legacy-style call node.
	ExprResult convertMemberCallToFunctionCall(const CallExprNode& callExprNode,
											   ExpressionContext context,
											   const void* sema_call_key);

	// Resolve a TypeIndex to the concrete StructTypeInfo*, chasing aliases.
	// Returns nullptr if the type is not a struct.
	const TypeInfo* resolveToConcreteStructTypeInfo(TypeIndex type_idx) const;

	// Convert a scalar ConstExpr::EvalResult value to a raw unsigned long long.
	static unsigned long long evalResultScalarToRaw(const ConstExpr::EvalResult& r);

	// Convert one aggregate leaf to the bytes stored in static storage. A leaf of
	// canonical data-member-pointer type carries the ABI null sentinel when it is
	// zero-initialized or explicit-null, so an offset-zero member stays distinct.
	unsigned long long aggregateMemberLeafRawValue(const StructMember& member, const ConstExpr::EvalResult& leaf) const;

	// Fill a static-storage object with its zero-initialized object
	// representation: every byte zero except data-member-pointer leaves, which
	// receive the ABI null sentinel. Returns true when at least one sentinel was
	// written, so the object cannot remain an all-zero .bss definition.
	bool fillStaticStorageZeroRepresentation(std::vector<char>& data, const TypeSpecifierNode& type_node, size_t byte_count);
	bool fillStaticStorageZeroRepresentation(std::vector<char>& data, TypeIndex type_index, TypeId canonical_type_id, size_t byte_count);
	bool staticStorageTypeHasMemberPointerLeaf(TypeIndex type_index, TypeId canonical_type_id, size_t byte_count);

	// Collect one relocation per polymorphic base subobject for a statically
	// zero-initialized object. Returns false when the layout needs dynamic
	// initialization, has virtual bases, or needs vptr sites this path cannot
	// publish.
	bool collectStaticVptrRelocations(const StructTypeInfo& struct_info, std::vector<DataRelocation>& relocations) const;

	struct VptrSite {
		uint32_t offset = 0;
		StringHandle symbol{};
	};

	// Enumerate the primary and secondary vptr sites of a complete object. The
	// class name must be the same authority used to build `vtable_symbol`.
	std::vector<VptrSite> collectPolymorphicVptrSites(const StructTypeInfo& struct_info, StringHandle complete_name,
		bool include_virtual_bases) const;

	// Collect the byte sites of every data-member-pointer leaf in the
	// zero-initialized representation. A null site vector is detection only.
	bool collectStaticStorageZeroRepresentationSites(TypeIndex type_index, TypeId canonical_type_id, size_t byte_count,
		std::vector<std::pair<size_t, size_t>>* sentinel_sites);

	// Materialise a successful consteval aggregate/struct EvalResult into IR:
	// emits VariableDecl + MemberStore instructions and returns the ExprResult
	// pointing at the fresh temp variable.  Returns an empty ExprResult if the
	// type is not a recognised struct (caller should fall through to the scalar path).
	ExprResult materializeConstevalAggregateResult(
		const ConstExpr::EvalResult& eval_result,
		const TypeSpecifierNode& ret_spec,
		TypeCategory ret_type,
		SizeInBits ret_size,
		const Token& call_token);

	// Helper: compare class identity, including canonical template instantiations.
	bool isSameClassOrInstantiation(const StructTypeInfo* a, const StructTypeInfo* b) const;

	// Get the current function name for codegen diagnostics.
	std::string_view getCurrentFunctionName() const {
		return current_function_name_.isValid() ? StringTable::getStringView(current_function_name_) : std::string_view();
	}

	// Helper function to check if a variable is a reference by looking it up in the symbol table
	// Returns true if the variable is declared as a reference (&  or &&)
	bool isVariableReference(std::string_view var_name) const;

	// Helper function to resolve the struct type and member info for a member access chain
	// Handles nested member access like o.inner.callback by recursively resolving types
	// Returns true if successfully resolved, with the struct_info and member populated
	bool resolveMemberAccessType(const MemberAccessNode& member_access,
								 const StructTypeInfo*& out_struct_info,
								 const StructMember*& out_member) const;
	std::optional<TypeSpecifierNode> buildCodegenOverloadResolutionArgType(const ASTNode& arg) const;
	std::optional<TypeSpecifierNode> tryBuildCodegenOverloadResolutionArgType(const ASTNode& arg) const;
	bool isSameStructTypeForInitialization(TypeIndex lhs_type_index, TypeIndex rhs_type_index) const;
	bool resolvedConstructorMatchesTargetType(const ConstructorDeclarationNode& ctor, TypeIndex target_type_index) const;
	// Resolve a constructor for an AST argument range using sema-aware/codegen-aware
	// argument types, falling back to arity matching when precise types are
	// unavailable. Returns nullptr when no viable constructor can be recovered.
	template <typename ArgRange>
	const ConstructorDeclarationNode* resolveCodegenConstructorFromArgs(
		const StructTypeInfo& target_struct_info,
		const ArgRange& args) {
		auto queueResolvedConstructor = [this, &target_struct_info](
			const ConstructorDeclarationNode* constructor) {
			if (constructor != nullptr &&
				!constructor->has_template_parameters() &&
				constructor->is_materialized()) {
				queueDeferredMemberFunctionFromNode(
					target_struct_info.name,
					ASTNode(constructor),
					target_struct_info.namespace_handle);
			}
			return constructor;
		};
		const size_t num_args = args.size();
		std::vector<TypeSpecifierNode> arg_types;
		arg_types.reserve(num_args);

		for (const auto& arg : args) {
			auto arg_type_opt = buildCodegenOverloadResolutionArgType(arg);
			if (!arg_type_opt.has_value()) {
				arg_types.clear();
				break;
			}
			arg_types.push_back(std::move(*arg_type_opt));
		}

		if (arg_types.size() == num_args) {
			auto resolution = resolve_constructor_overload(target_struct_info, arg_types, false);
			if (resolution.is_ambiguous) {
				throw makeStructuredCompileError(
					context_->diagnostics(),
					DiagnosticId::AmbiguousConstructorCall,
					DiagnosticSeverity::Error,
					SourceLocation(),
					"Ambiguous constructor call",
					{});
			}
			bool template_ctor_ambiguous = false;
			const ConstructorDeclarationNode* materialized_ctor =
				parser_.templateEngine().materializeMatchingConstructorTemplate(
					target_struct_info.name,
					target_struct_info,
					std::span<const TypeSpecifierNode>(arg_types.data(), arg_types.size()),
					resolution.selected_overload,
					template_ctor_ambiguous, TemplateEngine::ConstructorArgumentValidation::Validate);
			if (template_ctor_ambiguous) {
				throw makeStructuredCompileError(
					context_->diagnostics(),
					DiagnosticId::AmbiguousConstructorCall,
					DiagnosticSeverity::Error,
					SourceLocation(),
					"Ambiguous constructor call",
					{});
			}
			if (materialized_ctor) {
				return queueResolvedConstructor(materialized_ctor);
			}
			if (resolution.selected_overload &&
				!resolution.selected_overload->has_template_parameters()) {
				return queueResolvedConstructor(resolution.selected_overload);
			}
		}

		if (!target_struct_info.hasUserDefinedConstructor()) {
			return nullptr;
		}

		auto arity_resolution = resolve_constructor_overload_arity(target_struct_info, num_args, false);
		return queueResolvedConstructor(arity_resolution.selected_overload);
	}
	// Materialize explicit constructor arguments for an already-selected constructor.
	// resolved_ctor may be null, in which case arguments are lowered without parameter-
	// type-guided conversions/reference binding. args must contain expression AST nodes.
	// This also appends trailing default arguments when resolved_ctor provides them.
	template <typename ArgRange>
	void appendConstructorCallArguments(
		ConstructorCallOp& ctor_op,
		const ConstructorDeclarationNode* resolved_ctor,
		const ArgRange& args,
		const Token& source_token) {
		appendConstructorCallArguments(ctor_op, resolved_ctor, args, source_token, nullptr);
	}
	template <typename ArgRange>
	void appendConstructorCallArguments(ConstructorCallOp& ctor_op, const ConstructorDeclarationNode* resolved_ctor,
		const ArgRange& args, const Token& source_token, const void* binding_key) {
		ctor_op.resolved_constructor = resolved_ctor;
		const std::span<const ASTNode> ctor_params = resolved_ctor ? resolved_ctor->parameter_nodes() : std::span<const ASTNode>();
		size_t arg_index = 0;
		for (const auto& arg_handle : args) {
			const ASTNode& arg = derefAstArgument(arg_handle);
			if (!arg.is<ExpressionNode>()) {
				throw InternalError(std::string("Constructor argument is not an expression at index ") + std::to_string(arg_index));
			}

			const TypeSpecifierNode* param_type = nullptr;
			if (arg_index < ctor_params.size() &&
				ctor_params[arg_index].is<DeclarationNode>()) {
				param_type = &ctor_params[arg_index].as<DeclarationNode>().type_specifier_node();
			}

			const CallArgReferenceBindingInfo* ref_binding = getSemaCallRefBinding(binding_key, arg_index);
			if (ref_binding != nullptr && ref_binding->is_valid()) {
				ctor_op.arguments.push_back(buildSemaAwareConstructorArgument(arg, param_type, ref_binding, source_token));
			} else {
				ExpressionContext arg_context = ExpressionContext::Load;
				if (param_type && (param_type->is_reference() || param_type->is_rvalue_reference())) {
					arg_context = ExpressionContext::LValueAddress;
				}
				ExprResult argument_result = visitExpressionNode(arg.as<ExpressionNode>(), arg_context);
				if (param_type) {
					const TypeCategory param_base_type = param_type->type();
					if (resolved_ctor && param_type->pointer_depth() == 0 &&
						argument_result.typeEnum() != param_base_type &&
						is_standard_arithmetic_type(argument_result.typeEnum()) &&
						is_standard_arithmetic_type(param_base_type)) {
						TypeConversionResult conv = can_convert_type(argument_result.typeEnum(), param_base_type);
						if (conv.is_valid && conv.rank != ConversionRank::UserDefined) {
							argument_result = generateTypeConversion(argument_result, argument_result.typeEnum(), param_base_type, source_token);
						} else {
							argument_result = applyConstructorArgConversion(argument_result, arg, *param_type, source_token);
						}
					} else {
						argument_result = applyConstructorArgConversion(argument_result, arg, *param_type, source_token);
					}
				}
			ctor_op.arguments.push_back(buildConstructorArgumentValue(argument_result, arg, param_type, source_token));
			}
			arg_index++;
		}

		if (resolved_ctor && resolved_ctor->parameter_nodes().size() > ctor_op.arguments.size()) {
			fillInConstructorDefaultArguments(ctor_op, *resolved_ctor, ctor_op.arguments.size());
		}
	}
	std::optional<bool> getSameTypeConstructorPreference(const ASTNode& init_node, const TypeSpecifierNode& target_type) const;
	const ConstructorDeclarationNode* getPublishedSameTypeConstructor(const ASTNode& init_node, const TypeSpecifierNode& target_type) const;
	const ConstructorDeclarationNode* selectPublishedOrClassSameTypeConstructor(const ASTNode& init_expr, const TypeSpecifierNode& target_type,
		const StructTypeInfo& struct_info, bool prefer_move, const Token& token, SemanticConstructorSelectionDetails& selection_details);
	bool isSameTypeXValueSource(const ASTNode& init_node, const ExprResult& init_operands, const TypeSpecifierNode& target_type) const;

	// Helper function to handle assignment using lvalue metadata
	// Queries LValueInfo::Kind and routes to appropriate store instruction
	// Returns true if assignment was handled via lvalue metadata, false otherwise
	//
	// USAGE: Call this after evaluating both LHS and RHS expressions.
	//        If it returns true, the assignment was handled and caller should skip normal assignment logic.
	//        If it returns false, fall back to normal assignment or special-case handling.
	//
	// CURRENT LIMITATIONS:
	// - ArrayElement and Member cases need additional metadata (index, member_name) not currently in LValueInfo
	// - Only Indirect (dereference) case is fully implemented
	// - Future work: Extend LValueInfo or pass additional context to handle all cases
	bool handleLValueAssignment(const ExprResult& lhs_operands,
								const ExprResult& rhs_operands,
								const Token& token);

	// Handle compound assignment to lvalues (e.g., v.x += 5, arr[i] += 5)
	// Supports Member kind (struct member access), Indirect kind (dereferenced pointers - already supported), and ArrayElement kind (array subscripts - added in this function)
	// This is similar to handleLValueAssignment but also performs the arithmetic operation
	bool handleLValueCompoundAssignment(const ExprResult& lhs_operands,
										const ExprResult& rhs_operands,
										const Token& token,
										std::string_view op,
										const ExpressionNode& expression_node);

	// Helper functions to emit store instructions
	// These can be used by both the unified handler and special-case code

	// Emit ArrayStore instruction
	void emitArrayStore(TypeCategory element_type, int element_size_bits,
						std::variant<StringHandle, TempVar, LocalVarId> array,
						const TypedValue& index, const TypedValue& value,
						int64_t member_offset, bool base_holds_address,
						const Token& token);

	// Emit MemberStore instruction
	void emitMemberStore(const TypedValue& value,
						 std::variant<StringHandle, TempVar, LocalVarId> object,
						 StringHandle member_name, int offset,
						 CVReferenceQualifier ref_qualifier = CVReferenceQualifier::None,
						 bool is_pointer_to_member = false,
						 const Token& token = Token(),
						 std::optional<size_t> bitfield_width = std::nullopt,
						 size_t bitfield_bit_offset = 0);

	// Emit DereferenceStore instruction
	void emitDereferenceStore(const TypedValue& value, TypeCategory pointee_type, [[maybe_unused]] int pointee_size_bits,
							  std::variant<StringHandle, TempVar, LocalVarId> pointer,
							  const Token& token);

	const DeclarationNode& requireDeclarationNode(const ASTNode& node, std::string_view context) const;

	// Helper to generate FunctionAddress IR for a lambda's __invoke function
	// Returns the TempVar holding the function pointer address
	TempVar generateLambdaInvokeFunctionAddress(const LambdaExpressionNode& lambda);

	// Emit a call to a user-defined conversion operator and return the converted ExprResult.
	// Returns nullopt if the selected conversion cannot be emitted.
	// source           - ExprResult for the source struct object
	// source_type_info - TypeInfo of the source struct (for struct name / mangling)
	// target_type_index - TypeIndex of target (carrying the TypeCategory; use nativeTypeIndex(cat) for primitives)
	// target_size_bits - size in bits of the target type
	// token            - source token for IR instruction location
	std::optional<ExprResult> emitConversionOperatorCall(const ExprResult& source, const TypeInfo& source_type_info,
		const FunctionDeclarationNode& conversion_function, TypeIndex target_type_index, int target_size_bits, const Token& token,
		ExpressionContext return_context, std::optional<LocalVarId> result_destination, StandardConversionKind trailing_conversion);
	TempVar adjustConversionOperatorReceiver(TempVar address, const TypeInfo& source_type, TypeIndex owner_type_index, const Token& token);
	std::optional<ExprResult> emitSemaSelectedConversionOperatorCall(const ExprResult& source, const TypeInfo& source_type_info,
		const ImplicitCastInfo& cast_info, TypeCategory destination_type_category, const Token& token, ExpressionContext return_context);
	std::optional<ExprResult> emitSemaSelectedConversionOperatorCall(const ExprResult& source, const TypeInfo& source_type_info,
		const ImplicitCastInfo& cast_info, TypeCategory destination_type_category, const Token& token,
		LocalVarId result_destination);
	std::optional<ExprResult> emitSemaSelectedConversionOperatorCallInternal(const ExprResult& source, const TypeInfo& source_type_info,
		const ImplicitCastInfo& cast_info, TypeCategory destination_type_category, const Token& token,
		ExpressionContext return_context, std::optional<LocalVarId> result_destination);

	// Helper to get the size of a type in bytes
	// Reuses the same logic as sizeof() operator
	// Used for pointer arithmetic (++/-- operators need sizeof(pointee_type))
	size_t getSizeInBytes(TypeIndex type_index, int size_in_bits) const;
	int getPointerElementSize(TypeIndex type_index, int pointer_depth) const;
	TypeCategory getRuntimeValueType(TypeIndex semantic_type_index, PointerDepth pointer_depth) const;
	int getRuntimeValueSizeBits(TypeIndex type_index, int semantic_size_bits, PointerDepth pointer_depth) const;
	std::optional<ExprResult> tryMakeEnumeratorConstantExpr(const TypeSpecifierNode& type_node, StringHandle identifier_handle) const;
	std::optional<ExprResult> tryMakeEnumeratorConstantExpr(const EnumTypeInfo& enum_info, StringHandle identifier_handle) const;
	std::optional<ExprResult> tryApplySemaCallArgReferenceBinding(ExprResult arg_result,
																			  const ASTNode& arg_expr,
																			  const TypeSpecifierNode& param_type,
																			  const CallArgReferenceBindingInfo* binding_info,
																			  const Token& source_token);
	ExprResult adjustDerivedToBaseAddress(ExprResult source_address,
																	 TypeIndex source_type_index,
																	 TypeIndex target_type_index,
																	 SizeInBits target_size_bits,
																	 const Token& source_token);
	ExprResult adjustDerivedToBasePointer(ExprResult source_pointer,
													 TypeIndex source_type_index,
													 TypeIndex target_type_index,
													 PointerDepth target_pointer_depth,
													 const Token& source_token);
	ExprResult adjustMemberObjectPointerForCanonicalBaseConversion(
		ExprResult source_member_pointer,
		TypeId source_member_pointer_type,
		TypeId target_member_pointer_type,
		const Token& source_token);
	bool tryAdjustMemberObjectPointerCast(const ImplicitCastInfo& cast_info, ExprResult& result, const Token& token);
	bool tryAdjustMemberObjectPointerTypes(TypeId source_member_pointer, TypeId target_member_pointer, ExprResult& result, const Token& token);
	const FunctionDeclarationNode* findCurrentStructStaticMemberFunction(StringHandle member_name) const {
		if (!current_struct_name_.isValid()) {
			return nullptr;
		}

		auto current_struct_it = getTypesByNameMap().find(current_struct_name_);
		if (current_struct_it == getTypesByNameMap().end() ||
			!current_struct_it->second ||
			!current_struct_it->second->isStruct()) {
			return nullptr;
		}

		const StructTypeInfo* current_struct_info = current_struct_it->second->getStructInfo();
		if (!current_struct_info) {
			return nullptr;
		}

		const auto member_function_result =
			current_struct_info->findMemberFunctionRecursive(member_name);
		const StructMemberFunction* member_function = member_function_result.first;
		if (!member_function || !member_function->function_decl.is<FunctionDeclarationNode>()) {
			return nullptr;
		}

		const auto& function_decl = member_function->function_decl.as<FunctionDeclarationNode>();
		return function_decl.is_static() ? &function_decl : nullptr;
	}

	std::optional<TypeSpecifierNode> tryBuildCurrentStructStaticMemberFunctionPointerType(
		StringHandle member_name) const {
		const FunctionDeclarationNode* function_decl =
			findCurrentStructStaticMemberFunction(member_name);
		if (!function_decl) {
			return std::nullopt;
		}

		FunctionSignature signature;
		const TypeSpecifierNode& return_type = function_decl->decl_node().type_specifier_node();
		signature.setReturnType(makeFunctionTypeFromSpecifier(return_type));
		std::vector<FunctionType> parameter_types;
		for (const auto& param_node : function_decl->parameter_nodes()) {
			if (!param_node.is<DeclarationNode>()) {
				continue;
			}
			const auto& param_type =
				param_node.as<DeclarationNode>().type_specifier_node();
			parameter_types.push_back(makeFunctionTypeFromSpecifier(param_type));
		}
		signature.setParameterTypes(std::move(parameter_types));
		signature.is_noexcept = function_decl->is_noexcept();
		if (function_decl->has_noexcept_expression()) {
			signature.noexcept_expression = *function_decl->noexcept_expression();
		}

		TypeSpecifierNode function_pointer_type(
			TypeCategory::FunctionPointer,
			TypeQualifier::None,
			64,
			function_decl->decl_node().identifier_token(),
			CVQualifier::None);
		function_pointer_type.set_function_signature(signature);
		return function_pointer_type;
	}

	ExprResult emitFunctionAddress(const FunctionDeclarationNode& function_decl, StringHandle function_name, const Token& token) {
		requestInlineFunctionEmission(function_decl);
		const std::string_view mangled = function_decl.has_mangled_name() ? function_decl.mangled_name() :
			generateMangledNameForCall(function_decl, StringHandle{}, function_decl.namespace_handle());
		TempVar func_addr_var = var_counter.next();
		FunctionAddressOp op;
		op.result.setType(TypeCategory::FunctionPointer);
		op.result.ir_type = IrType::FunctionPointer;
		op.result.size_in_bits = SizeInBits{64};
		op.result.value = func_addr_var;
		op.function_name = function_name;
		op.mangled_name = StringTable::getOrInternStringHandle(mangled);
		ir_.addInstruction(IrInstruction(IrOpcode::FunctionAddress, std::move(op), token));
		setTempVarMetadata(func_addr_var,
			TempVarMetadata::makeAddressOnly(nativeTypeIndex(TypeCategory::FunctionPointer), SizeInBits{64}, ValueCategory::PRValue));

		return makeExprResult(nativeTypeIndex(TypeCategory::FunctionPointer), SizeInBits{64}, IrOperand{func_addr_var}, PointerDepth{},
			ValueStorage::ContainsAddress);
	}

	std::optional<ExprResult> tryEmitCurrentStructStaticMemberFunctionAddress(StringHandle member_name, const Token& token) {
		const FunctionDeclarationNode* function_decl = findCurrentStructStaticMemberFunction(member_name);
		if (!function_decl) {
			return std::nullopt;
		}
		return emitFunctionAddress(*function_decl, member_name, token);
	}

	// ========== Lambda Capture Helper Functions ==========

	// Get the current lambda's closure StructTypeInfo, or nullptr if not in a lambda
	const StructTypeInfo* getCurrentClosureStruct() const;

	// Check if we're in a lambda with [*this] capture
	bool isInCopyThisLambda() const;

	// Check if we're in a lambda with [this] pointer capture
	bool isInThisPointerLambda() const {
		return current_lambda_context_.isActive() && current_lambda_context_.has_this_pointer;
	}

	// Get the offset of a member in the current lambda closure struct
	// Returns 0 if not found or not in a lambda context
	int getClosureMemberOffset(std::string_view member_name) const;

	// Emit IR to load __copy_this from current lambda closure into a TempVar.
	// Returns the TempVar holding the copied object, or std::nullopt if not applicable.
	// The Token parameter is used for source location in the IR instruction.
	std::optional<TempVar> emitLoadCopyThis(const Token& token);

	// Manage lambda context push/pop for nested lambdas
	void pushLambdaContext(const LambdaInfo& lambda_info);

	void popLambdaContext();

	// Emit IR to load __this pointer from current lambda closure into a TempVar.
	// Returns the TempVar holding the this pointer, or std::nullopt if not applicable.
	std::optional<TempVar> emitLoadThisPointer(const Token& token);

	// ========== Auto Type Deduction Helpers ==========

	// Try to extract a LambdaExpressionNode from an initializer ASTNode.
	// Returns nullptr if the node is not a lambda expression.
	static const LambdaExpressionNode* extractLambdaFromInitializer(const ASTNode& init);

	// Deduce the actual closure type from an auto-typed lambda variable.
	// Given a symbol from the symbol table, if it's an auto-typed variable
	// initialized with a lambda, returns the TypeSpecifierNode for the closure struct.
	// Returns std::nullopt if type cannot be deduced.
	std::optional<TypeSpecifierNode> deduceLambdaClosureType(const ASTNode& symbol,
															 const Token& fallback_token) const;

	// ── inline private helpers (IrGenerator_Lambdas.cpp) ──
	/// Unified symbol lookup: searches local scope first, then falls back to global scope
	std::optional<ASTNode> lookupSymbol(StringHandle handle) const;

	std::optional<ASTNode> lookupSymbol(std::string_view name) const;

	/// Lookup + extract DeclarationNode in one step (returns nullptr if not found or not a declaration)
	const DeclarationNode* lookupDeclaration(StringHandle handle) const {
		auto symbol = lookupSymbol(handle);
		return symbol.has_value() ? get_decl_from_symbol(*symbol) : nullptr;
	}

	const DeclarationNode* lookupDeclaration(std::string_view name) const {
		auto symbol = lookupSymbol(name);
		return symbol.has_value() ? get_decl_from_symbol(*symbol) : nullptr;
	}

#ifndef NDEBUG
	static bool hasInstantiationBindings(const TypeInfo* type_info) {
		if (!type_info) {
			return false;
		}

		for (const auto* inst_ctx = type_info->instantiationContext(); inst_ctx; inst_ctx = inst_ctx->parent) {
			if (!inst_ctx->param_names.empty() || !inst_ctx->param_args().empty()) {
				return true;
			}
		}

		return false;
	}
#endif

	/// Emit an AddressOf IR instruction and return the result TempVar holding the address.
	TempVar emitAddressOf(TypeCategory type, int size_in_bits, IrValue source, Token token = Token());

	// Emit, once per (target, adjustment), the read-only descriptor that a
	// runtime member-function pointer value names. Layout: {target, this
	// adjustment, dispatch flags}; `target` is the function's code address for a
	// direct call or the declaring class's vtable byte offset for a virtual one.
	// The deterministic symbol keeps equal member pointers comparable and lets
	// cross-TU definitions merge through vague linkage.
	StringHandle ensureMemberFunctionPointerDescriptor(
		const FunctionDeclarationNode& function, int64_t this_adjustment, bool is_virtual, int32_t vtable_index);

	// ============================================================================
	// Array-to-pointer decay helper
	// ============================================================================
	/// Resolve the element size in bits for array-to-pointer decay.
	/// Uses get_type_size_bits first, then falls back to the stored size_in_bits.
	/// Throws InternalError if no valid size can be determined.
	static int resolveArrayElementSizeBits(const TypeSpecifierNode& elem_type_spec);

	/// Emit an AddressOf for array-to-pointer decay: resolves element size and calls emitAddressOf.
	TempVar emitArrayToPointerDecay(const TypeSpecifierNode& elem_type_spec, IrValue source, Token token = Token());

	// ============================================================================
	// Call return-type resolution helpers
	// ============================================================================

	/// Fetch the expression-level return type annotation for a call expression.
	/// Queries sema first, then the parser's expression-type cache.
	/// Returns an empty optional when no concrete type is available.
	std::optional<TypeSpecifierNode> getCallExpressionReturnType(const ASTNode& callNode) const;

	/// Return true when `expr_type` is a better return-type choice than `decl_type`.
	/// Keeps pointer-depth and reference-qualifier consistency rules in one place.
	static bool shouldPreferExpressionReturnType(
		const TypeSpecifierNode& expr_type,
		const TypeSpecifierNode& decl_type);
	static bool isNullPointerConstantExpr(
		const ExprResult& expr_result,
		const ASTNode& node);

	/// Emit a Dereference IR instruction and return the result TempVar holding the loaded value.
	TempVar emitDereference(TypeCategory pointee_type, int pointer_size_bits, int pointer_depth, IrValue pointer_value, Token token = Token());
	ExprResult materializeAddressResultForValueContext(
		const ExprResult& result,
		TypeIndex target_type_index,
		TypeCategory target_category,
		SizeInBits target_size,
		PointerDepth target_pointer_depth,
		ReferenceQualifier target_reference_qualifier,
		const Token& token);

	// ============================================================================
	// Return IR helper
	// ============================================================================
	void emitReturn(
		IrValue return_value,
		TypeIndex return_type_index,
		int return_size,
		const Token& token,
		ValueStorage return_storage);
	[[noreturn]] void throwReferenceMemberBindsTemporary();
	bool initializerBindsTemporary(const ASTNode& init_node);

	void emitVoidReturn(const Token& token) {
		ReturnOp ret_op;
		ir_.addInstruction(IrInstruction(IrOpcode::Return, std::move(ret_op), token));
	}

	void finishFunctionControlFlow(size_t body_begin, StringHandle function_name, const Token& token, bool is_main);

	Ir ir_;
	TempVar var_counter{0};
	// Numeric identity for function-local objects. Every named local declaration
	// receives a per-function LocalVarId, and references to that declaration are
	// lowered with the id rather than the spelling, so a shadowing declaration
	// cannot be confused with an outer one. The id also keys the converter's
	// frame table. A display name is published per id so IR dumps stay readable.
	//
	// A function declares only a handful of locals, so identities are a dense
	// array with a linear scan rather than a hash table.
	uint32_t next_local_var_id_ = 0;
	std::vector<const DeclarationNode*> local_var_declarations_;
	struct LocalVarSpellingUse {
		StringHandle spelling;
		uint32_t declarations;
	};
	std::vector<LocalVarSpellingUse> local_var_spelling_uses_;
	// Isolates per-function local identity while an enclosed function body
	// (lambda operator()/__invoke, nested out-of-line body) is generated.
	// The enclosing function's table is saved on construction and restored on
	// destruction, so the enclosed body cannot discard ids that the enclosing
	// function still needs, and the two bodies cannot reuse the same ids.
	struct ScopedLocalVarIdReset {
		AstToIr& self;
		std::vector<const DeclarationNode*> saved_declarations;
		std::vector<LocalVarSpellingUse> saved_spelling_uses;
		uint32_t saved_next_local_var_id;
		std::optional<size_t> saved_local_debug_name_table;
		explicit ScopedLocalVarIdReset(AstToIr& s)
			: self(s),
			  saved_declarations(std::move(s.local_var_declarations_)),
			  saved_spelling_uses(std::move(s.local_var_spelling_uses_)),
			  saved_next_local_var_id(s.next_local_var_id_),
			  saved_local_debug_name_table(s.ir_.activeLocalDebugNameTable()) {
			s.next_local_var_id_ = 0;
			s.ir_.activateLatestLocalDebugNameTable();
		}
		~ScopedLocalVarIdReset() {
			self.local_var_declarations_ = std::move(saved_declarations);
			self.local_var_spelling_uses_ = std::move(saved_spelling_uses);
			self.next_local_var_id_ = saved_next_local_var_id;
			self.ir_.activateLocalDebugNameTable(saved_local_debug_name_table);
		}
		ScopedLocalVarIdReset(const ScopedLocalVarIdReset&) = delete;
		ScopedLocalVarIdReset& operator=(const ScopedLocalVarIdReset&) = delete;
	};
	// Claims a numeric identity for a local declaration and publishes its
	// display name. The first declaration of a spelling keeps the spelling for
	// display; later declarations get a '#' suffix so a dump can tell shadowing
	// declarations apart. '#' rather than '$': '$' is the template-instantiation
	// separator, so a display name must not look like instantiation metadata.
	LocalVarId declareLocalVarId(const ASTNode& declaration, StringHandle spelling);
	// Numeric id for a resolved symbol, or LocalVarId{} when the symbol is not a
	// named local (parameter, `this`, global, static local, function, ...).
	LocalVarId localVarIdFor(const ASTNode& resolved_symbol, StringHandle spelling) const;
	const DeclarationNode* localDeclarationFor(LocalVarId id) const;
	const DeclarationNode* declarationForVariableKey(const VariableKey& key) const;
	// Storage key for a name resolved through the scope chain: the declaration's
	// id when it is a named local, otherwise the spelling.
	VariableKey resolvedVariableKey(StringHandle name) const;
	VariableKey resolvedVariableKey(std::string_view name) const;
	VariableKey variableKeyForSymbol(const ASTNode& resolved_symbol, StringHandle spelling) const;
	// Clears per-function local identity together with the temporary counter.
	void resetLocalVarIds();
	uint32_t string_literal_counter_ = 0;  // Counter for unique .str.N global names
	uint32_t reference_temporary_counter_ = 0;	// Counter for unique .gref.N reference-temporary names
	SymbolTable symbol_table;
	SymbolTable* global_symbol_table_;  // Reference to the global symbol table for function overload lookup
	CompileContext* context_;  // Reference to compile context for flags
	Parser& parser_;	 // Reference to parser for template instantiation
	SemanticAnalysis& sema_;  // Required semantic-analysis results for codegen
	bool sema_normalized_current_function_ = false;	// Phase 15: true when sema visited the current function body

	// Current function name (plain, used for friend access checks and diagnostics)
	StringHandle current_function_name_;
	const FunctionDeclarationNode* current_function_node_ = nullptr;
	// Current function mangled name (used for static local variable namespacing)
	StringHandle current_function_mangled_name_;
	StringHandle current_struct_name_;  // For tracking which struct we're currently visiting member functions for
	int current_function_return_size_;   // Current function's return size in bits
	TypeIndex current_function_return_type_index_{0, TypeCategory::Void};  // Type index for struct/class return types (TypeCategory embedded)
	ReturnValueMode current_function_return_value_mode_ = ReturnValueMode::None;

	TypeCategory currentFunctionReturnType() const {
		return currentFunctionReturnsFunctionPointer() ? TypeCategory::FunctionPointer : current_function_return_type_index_.category();
	}
	TypeIndex currentFunctionReturnTypeIndex() const {
		return current_function_return_type_index_;
	}
	bool current_function_has_hidden_return_param_ = false;	// True if function uses hidden return parameter
	bool currentFunctionReturnsPointer() const { return hasReturnValueMode(current_function_return_value_mode_, ReturnValueMode::Pointer); }
	bool currentFunctionReturnsReference() const { return hasReturnValueMode(current_function_return_value_mode_, ReturnValueMode::Reference); }  // True if function returns a reference type (T& or T&&)
	bool currentFunctionReturnsFunctionPointer() const { return hasReturnValueMode(current_function_return_value_mode_, ReturnValueMode::FunctionPointer); }

	// Current namespace path stack (for proper name mangling of namespace-scoped functions)
	std::vector<std::string> current_namespace_stack_;

	// Static local variable information
	struct StaticLocalInfo {
		StringHandle mangled_name;  // Phase 4: Using StringHandle
		SizeInBits size_in_bits;
		TypeIndex type_index{};	// TypeCategory embedded; replaces Type type
		TypeCategory type() const { return type_index.category(); }
	};

	// Map from local static variable name to info
	// Key: local variable name, Value: static local info
	// Phase 4: Using StringHandle for keys
	std::unordered_map<StringHandle, StaticLocalInfo> static_local_names_;

	// Map from simple global variable name to mangled name
	// Key: simple identifier (e.g., "value"), Value: mangled name (e.g., "_ZN12_GLOBAL__N_15valueE")
	// This is needed because anonymous namespace variables need special mangling
	// Phase 4: Using StringHandle
	std::unordered_map<StringHandle, StringHandle> global_variable_names_;

	// Map from global function pointer variable name to the mangled function name it was
	// initialized with.  This enables copy-initialization of one global function pointer
	// from another: int (*fp2)(int,int) = fp1;
	// Key: variable name StringHandle,  Value: reloc target (mangled function name)
	std::unordered_map<StringHandle, StringHandle> global_func_ptr_reloc_map_;

	struct CachedParamInfo {
		StringHandle name{};
		CVReferenceQualifier ref_qualifier = CVReferenceQualifier::None;
		bool is_parameter_pack = false;
		bool has_default_value = false;
		ASTNode default_value;
		ASTNode type_node;

		bool is_reference() const { return ref_qualifier != CVReferenceQualifier::None; }
		bool is_rvalue_reference() const { return ref_qualifier == CVReferenceQualifier::RValueReference; }
		bool is_lvalue_reference() const { return ref_qualifier == CVReferenceQualifier::LValueReference; }
	};
	// Cache parameter reference info by mangled function name to aid call-site lowering
	std::unordered_map<StringHandle, std::vector<CachedParamInfo>> function_param_cache_;
	struct CallParamView {
		const DeclarationNode* declaration = nullptr;
		const CachedParamInfo* cached = nullptr;
		std::optional<TypeSpecifierNode> deduced_type;
		CVReferenceQualifier ref_qualifier = CVReferenceQualifier::None;

		const TypeSpecifierNode* type() const;
	};
	CallParamView resolveCallParamView(std::span<const ASTNode> param_nodes,
									   size_t arg_index,
									   const std::vector<TypeSpecifierNode>* deduced_param_types,
									   const std::vector<CachedParamInfo>* cached_params) const;
	CVReferenceQualifier callParameterRefQualifier(const TypeSpecifierNode* param_type) const;
	void applyTypeNodeMetadata(TypedValue& value, const TypeSpecifierNode& type_node);
	void applyCallParameterBindingMetadata(TypedValue& value, const TypeSpecifierNode& param_type);
	TypedValue buildCallValueArgument(const ExprResult& result, const TypeSpecifierNode* param_type, const Token& token);
	// ABI: member 'this' is always a pointer to the class object, never a by-value aggregate.
	TypedValue makeMemberThisCallArgument(TypeIndex object_type_index, IrValue this_ptr_value);
	std::optional<TypedValue> tryBuildSemaBoundCallArgument(ExprResult argument_result, const ASTNode& argument, const TypeSpecifierNode& param_type, const CallArgReferenceBindingInfo* sema_ref_binding, const Token& token);
	const CallArgReferenceBindingInfo* getSemaCallRefBinding(const void* key, size_t arg_index) const;
	TypedValue buildSemaAwareConstructorArgument(const ASTNode& argument, const TypeSpecifierNode* param_type,
		const CallArgReferenceBindingInfo* sema_ref_binding, const Token& token);
	TypedValue buildSemaAwareConstructorArgument(ExprResult argument_result, const ASTNode& argument,
		const TypeSpecifierNode* param_type, const CallArgReferenceBindingInfo* sema_ref_binding, const Token& token);
	ExprResult applyCallArgumentConversions(ExprResult argument_result, const ASTNode& argument, const TypeSpecifierNode* param_type, const Token& token);
	TypedValue buildOrdinaryCallArgument(const ASTNode& argument, const TypeSpecifierNode* param_type, const std::optional<ExprResult>& evaluated_arg, const Token& token);
	TypedValue buildReferenceCallArgumentFromDeclaration(const DeclarationNode& decl_node, VariableKey identifier_key);
	TypedValue buildReferenceCallArgumentFromResult(const ExprResult& argument_result, const Token& token, bool reuse_address_valued_temp);
	bool callArgumentBindsArrayReferenceFromPointer(const ASTNode& argument, const TypeSpecifierNode& param_type,
		const CallArgReferenceBindingInfo* sema_ref_binding);
	bool callArgumentBindsArrayReferenceFromPointer(const ASTNode& argument, const FunctionSignature* signature, size_t arg_index);
	TypedValue buildArrayReferencePointerCallArgument(const ExprResult& argument_result, const TypeSpecifierNode& param_type, const Token& token);
	bool canUseDirectIdentifierCallArgument(const DeclarationNode* decl_node, CVReferenceQualifier param_ref_qualifier, const CallArgReferenceBindingInfo* sema_ref_binding) const;
	TypedValue buildDirectIdentifierCallArgument(const DeclarationNode& arg_decl_node, VariableKey identifier_key, CVReferenceQualifier param_ref_qualifier, const ASTNode& argument, const Token& token);
	TypedValue buildConstructorArgumentValue(const ExprResult& argument_result,
											 const ASTNode& argument,
											 const TypeSpecifierNode* param_type,
											 const Token& token);
	void fillInCachedDefaultArguments(CallOp& call_op, std::span<const CachedParamInfo> cached_params, size_t arg_idx);

	// Collected lambdas for deferred generation
	std::vector<LambdaInfo> collected_lambdas_;
	std::unordered_set<size_t> generated_lambda_ids_;  // Track emitted lambda generations to prevent duplicate definitions
	// Variant instantiations use a disjoint key range so duplicate collections
	// of the same lambda AST (for example while emitting operator() and
	// __invoke) still share one generated definition.
	static constexpr size_t kLambdaVariantGenerationBase = size_t{1} << 62;
	size_t next_lambda_generation_id_ = kLambdaVariantGenerationBase;

	// Track generated functions to prevent duplicate codegen
	// Key: mangled function name - prevents generating the same function body multiple times
	// Phase 4: Using StringHandle
	std::unordered_set<StringHandle> generated_function_names_;
	std::vector<TypeIndex> pending_implicit_destructors_;
	TypeIndexSet requested_implicit_destructors_;
	// Synthetic implicit default-constructor bodies wait for the first
	// construction of their class in this TU.
	std::vector<TypeIndex> pending_trivial_default_constructors_;
	TypeIndexSet requested_trivial_default_constructors_;

	// Member-function-pointer descriptors already emitted in this translation unit.
	std::unordered_set<StringHandle> emitted_member_function_pointer_descriptors_;

	// Structure to hold info for local struct member functions
	struct LocalStructMemberInfo {
		StringHandle struct_name;
		StringHandle enclosing_function_name;
		ASTNode member_function_node;
		OverloadableOperator operator_kind = OverloadableOperator::None;
	};

	// Collected local struct member functions for deferred generation
	std::vector<LocalStructMemberInfo> collected_local_struct_members_;

	// Deferred member functions discovered during function call resolution
	// When generateFunctionCallIr resolves a static member call via struct search,
	// the function body may not have been generated yet (e.g., for template specializations).
	// These are collected here and generated in a deferred pass.
	struct DeferredMemberFunctionInfo {
		StringHandle struct_name;
		ASTNode function_node;
		NamespaceHandle namespace_handle = NamespaceRegistry::GLOBAL_NAMESPACE;
	};
	std::vector<DeferredMemberFunctionInfo> deferred_member_functions_;
	std::unordered_set<const void*> deferred_member_function_nodes_;
	size_t deferred_member_functions_processed_ = 0;
	size_t odr_used_special_members_processed_ = 0;
	std::unordered_map<const StructTypeInfo*, ImplicitSameTypeConstructors> synthesized_implicit_base_constructors_;
	std::unordered_map<const StructTypeInfo*, ImplicitSameTypeAssignments> synthesized_implicit_assignments_;

	// Free inline/__inline definitions deferred until ODR-use (call / address-of).
	// Keyed by FunctionDeclarationNode identity so forward-referenced needed flags
	// still force emission when the definition is visited later.
	std::unordered_map<const void*, ASTNode> deferred_inline_function_nodes_;
	std::unordered_set<const void*> needed_inline_function_nodes_;
	std::vector<ASTNode> inline_emission_worklist_;
	size_t inline_emission_worklist_processed_ = 0;

	// Classes whose vftable-slot bodies were requested because this TU compiled a
	// member body for the class and therefore publishes its vftable definition.
	std::unordered_set<const StructTypeInfo*> vtable_slot_bodies_requested_;

	// IR instruction count already scanned for ODR-used destructor calls.
	size_t destructor_use_scan_processed_ = 0;

	// Structure to hold template instantiation info for deferred generation
	struct TemplateInstantiationInfo {
		StringHandle qualified_template_name;  // e.g., "Container::insert"
		StringHandle mangled_name;  // e.g., "insert_int"
		StringHandle struct_name;	  // e.g., "Container"
		std::vector<TypeCategory> template_args;	 // Concrete types
		SaveHandle body_position;  // Handle to saved position where the template body starts
		std::vector<std::string_view> template_param_names;	// e.g., ["U"]
		const TemplateFunctionDeclarationNode* template_node_ptr;  // Pointer to the template
	};

	// Collected template instantiations for deferred generation
	std::vector<TemplateInstantiationInfo> collected_template_instantiations_;

	// Track canonical emission names of static members, inherited static storage,
	// and global variable definitions to avoid duplicate GlobalVariableDeclOps.
	std::unordered_set<StringHandle> emitted_static_members_;
	bool claimGlobalStorageEmission(StringHandle emission_name) {
		return emitted_static_members_.insert(emission_name).second;
	}

	// Track emitted static local storage. A non-capturing lambda body is
	// lowered for both operator() and __invoke, but its statics share one object.
	std::unordered_set<StringHandle> emitted_static_locals_;

	// The named local whose storage is constructed directly in the hidden
	// return slot. LocalVarId is the stable per-function declaration identity
	// already used for frame slots; both state fields are rebuilt per body.
	std::optional<NRVOCandidateKey> pending_nrvo_candidate_;
	std::optional<LocalVarId> nrvo_candidate_declarations_;
	// The elidable sema fact for the current body, cached from the same key-based
	// lookup that supplies pending_nrvo_candidate_. Its exit ExprIds are the
	// single authority for gating an NRVO return edge.
	const SemanticNrvoFact* current_nrvo_fact_ = nullptr;
	bool emit_return_slot_return_ = false;

	// Track processed TypeInfo pointers to avoid processing the same struct twice
	// (same struct can be registered under multiple keys in getTypesByNameMap())
	std::unordered_set<const TypeInfo*> processed_type_infos_;

	// Deduplication guard for visitConstructorDeclarationNode: tracks which ctor AST
	// node raw pointers have already been emitted so that a ctor visited during
	// beginStructDeclarationCodegen is never re-emitted from the deferred queue.
	std::unordered_set<const void*> emitted_constructor_nodes_;

	// Current lambda context (for tracking captured variables)
	// When generating lambda body, this contains the closure type name and capture metadata
	struct LambdaContext {
		StringHandle closure_type;
		std::unordered_set<StringHandle> captures;
		std::unordered_map<StringHandle, LambdaCaptureNode::CaptureKind> capture_kinds;
		std::unordered_map<StringHandle, TypeSpecifierNode> capture_types;
		TypeIndex enclosing_struct_type_index{};	 // For [this] capture type resolution
		bool has_copy_this = false;
		bool has_this_pointer = false;
		bool is_mutable = false;	 // Whether the lambda is mutable (allows modifying captures)
		bool isActive() const { return closure_type.isValid(); }
	};
	LambdaContext current_lambda_context_;
	std::vector<LambdaContext> lambda_context_stack_;
	// Branch decisions for the lambda specialization currently being lowered.
	// Null outside lambda bodies, where AST-recorded decisions remain valid.
	const std::unordered_map<const IfStatementNode*, bool>* current_if_constexpr_decisions_ = nullptr;

	// SEH (Structured Exception Handling) context tracking
	// Tracks the current __try block context for __leave statement resolution
	struct SehContext {
		std::string_view try_end_label;		// Label at the end of the __try block (where __leave jumps to)
		std::string_view finally_label;		// Label for __finally handler (empty if no __finally)
		bool has_finally;					  // True if this __try has a __finally clause
	};
	std::vector<SehContext> seh_context_stack_;	// Stack of active SEH contexts

	// Paired loop-entry snapshot: SEH and scope depths are always pushed/popped
	// together, so they are kept in one vector of structs to enforce the invariant.
	struct LoopDepthEntry {
		size_t seh_depth;	  // seh_context_stack_.size() at loop entry
		size_t scope_depth;	// scope_stack_.size() at loop entry
	};
	std::vector<LoopDepthEntry> loop_depth_stack_;

	// SEH filter/except body context tracking for GetExceptionCode() disambiguation
	bool seh_in_filter_funclet_ = false;		 // True while visiting the filter expression inside a filter funclet
	bool seh_has_saved_exception_code_ = false; // True when a saved exception code var is available
	TempVar seh_saved_exception_code_var_;	   // Temp var holding exception code saved during filter, usable in except body

	// SEH context helper methods
	void pushSehContext(std::string_view end_label, std::string_view finally_label, bool has_finally);

	void popSehContext();

	const SehContext* getCurrentSehContext() const;

	// Emit SehFinallyCall for all enclosing __try/__finally blocks before a return statement.
	// Walks from innermost to outermost, calling each __finally funclet in order.
	// Returns true if any finally calls were emitted.
	bool emitSehFinallyCallsBeforeReturn(const Token& token);

	// Track SEH context depth when entering/leaving loops
	void pushLoopSehDepth() {
		loop_depth_stack_.push_back({seh_context_stack_.size(), scope_stack_.size()});
	}

	void popLoopSehDepth();

	// Emit SehFinallyCall for __try/__finally blocks between break/continue and the enclosing loop.
	// Only calls finally blocks that were pushed AFTER the loop began (i.e., inside the loop body).
	bool emitSehFinallyCallsBeforeBreakContinue(const Token& token);

	// Emit destructor calls for all local variables in scopes from the current innermost scope
	// down to (but not including) target_depth, WITHOUT modifying scope_stack_.
	// Used by break, continue, return, and goto to ensure destructors run before non-local jumps.
	void emitDestructorsForNonLocalExit(size_t target_depth, DestructorSkip skip);

	// Per-function map from label name → scope_stack_.size() when the label is defined.
	// Populated by prescanLabels() before visiting a function body; cleared at each new function.
	// Allows visitGotoStatementNode to know how deep the target label is so it can emit
	// the correct scope-exit destructors before the unconditional branch.
	std::unordered_map<StringHandle, size_t> label_scope_depth_map_;

	// Walk a statement subtree and record every LabelStatementNode in label_scope_depth_map_
	// using the scope depth that the label would have during the main visitor pass.
	// Called once per function body before the main visit loop.
	void prescanLabels(const ASTNode& node, size_t depth);

	// Generate just the function declaration for a template instantiation (without body)
	// This is called immediately when a template call is detected, so the IR converter
	// knows the full function signature before the call is converted to object code
	void generateTemplateFunctionDecl(const TemplateInstantiationInfo& inst_info);

	// Generate an instantiated member function template
	void generateTemplateInstantiation(const TemplateInstantiationInfo& inst_info);

	ExprResult generateTemplateParameterReferenceIr(const TemplateParameterReferenceNode& templateParamRefNode);

	// Generate IR for std::initializer_list construction
	// This is the "compiler magic" that creates a backing array on the stack
	// and constructs an initializer_list pointing to it
	ExprResult generateInitializerListConstructionIr(const InitializerListConstructionNode& init_list);

	ExprResult generateArrayAggregatePrvalueIr(const ConstructorCallNode& constructorCallNode);
	ExprResult generateConstructorCallIr(const ConstructorCallNode& constructorCallNode,
		const std::optional<ResultDestination>& destination);
};
