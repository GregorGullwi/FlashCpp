#pragma once

#include <stdexcept>

#include "CompilerIncludes.h"

namespace FlashCpp::Tests {

class ScratchTransactionParserFixture {
public:
	explicit ScratchTransactionParserFixture(FrontendContext& context)
		: ScratchTransactionParserFixture(context, std::string_view{}) {}

	ScratchTransactionParserFixture(FrontendContext& context, std::string_view source)
		: lexer(source), semantic_analysis(compile_context, gSymbolTable), parser(lexer, compile_context, semantic_analysis) {
		if (FrontendContext::active() != &context) {
			throw std::logic_error("Scratch parser fixture requires its active frontend context");
		}
	}

	static void stampClassArguments(Parser& parser, TypeSpecifierNode& syntax, StringHandle primary, std::span<const TemplateTypeArg> args) {
		parser.tryStampTypeOnlyClassTemplateSpecialization(syntax, primary, args, {});
	}

	template <typename Function>
	void inRolledBackScratchTransaction(FrontendContext& context, Function&& function) {
		Parser::ScopedParserCheckpointDeferral checkpoint_deferral(parser);
		FrontendScratchTransaction transaction = context.beginScratchTransaction();
		Parser::ScopedParserCheckpointSuppression checkpoint_suppression(parser);
		function();
		checkpoint_suppression.suppress();
		transaction.rollback();
	}

	size_t memberContextDepthForTest() const {
		return parser.member_function_context_stack_.size();
	}

	template <typename Function>
	void runScratchTransaction(FrontendContext& context, bool commit, Function&& function) {
		Parser::ScopedParserCheckpointDeferral checkpoint_deferral(parser);
		FrontendScratchTransaction transaction = context.beginScratchTransaction();
		Parser::ScopedParserCheckpointSuppression checkpoint_suppression(parser);
		function();
		checkpoint_suppression.suppress();
		if (commit) {
			transaction.commit();
		} else {
			transaction.rollback();
		}
	}

	template <typename Function>
	void runDestructorRollbackScratchTransaction(FrontendContext& context, Function&& function) {
		Parser::ScopedParserCheckpointDeferral checkpoint_deferral(parser);
		Parser::ScopedParserCheckpointSuppression checkpoint_suppression(parser);
		{
			FrontendScratchTransaction transaction = context.beginScratchTransaction();
			function();
			checkpoint_suppression.suppress();
		}
	}

	size_t saveTokenForTest() {
		return parser.save_token_position();
	}

	void restoreTokenForTest(size_t handle) {
		parser.restore_token_position(handle);
	}

	void discardTokenForTest(size_t handle) {
		parser.discard_saved_token(handle);
	}

	void forgetSavedTokenForTest(size_t handle) {
		if (handle < parser.saved_tokens_.size()) {
			parser.saved_tokens_[handle].reset();
		}
	}

	size_t deferredFrontRootCountForTest() const {
		return parser.frontend_publication_checkpoints_.empty()
			? 0
			: parser.frontend_publication_checkpoints_.back().deferred_front_roots.size();
	}

	bool hasInstantiatedNodeKeyForTest(const ASTNode& node) const {
		return parser.instantiated_node_keys_.count(node.raw_pointer()) != 0;
	}

	size_t pendingSemanticRootCountForTest() const {
		return parser.pending_semantic_roots_.size();
	}

	bool hasPendingSemanticRootKeyForTest(const ASTNode& node) const {
		return parser.pending_semantic_root_keys_.count(node.raw_pointer()) != 0;
	}

	bool isAstNodeNormalizedForTest(const ASTNode& node) const {
		return semantic_analysis.normalized_ast_nodes_.count(node.raw_pointer()) > 0;
	}

	bool isNormalizedAstKeyForTest(const void* key) const {
		return semantic_analysis.normalized_ast_nodes_.count(key) > 0;
	}

	void normalizeExpressionForTest(const ASTNode& node) {
		SemanticContext context;
		semantic_analysis.normalizeExpression(node, context);
	}

	void normalizeTopLevelNodeForTest(const ASTNode& node) {
		semantic_analysis.normalizeTopLevelNode(node);
	}

	size_t codegenReadyTypeCountForTest() const {
		return semantic_analysis.codegen_ready_types_.size();
	}

	bool isCodegenReadyTypeForTest(const StructTypeInfo& info) const {
		return semantic_analysis.codegen_ready_type_keys_.count(&info) != 0;
	}

	void pushSemaScopeForTest() {
		semantic_analysis.pushScope();
	}

	void popSemaScopeForTest() {
		semantic_analysis.popScope();
	}

	void addSemaLocalTypeForTest(StringHandle name, const TypeSpecifierNode& type) {
		semantic_analysis.addLocalType(name, semantic_analysis.canonicalizeType(type));
	}

	void cacheOverloadResolutionArgTypeForTest(const ASTNode& arg, const TypeSpecifierNode& type) {
		semantic_analysis.cacheOverloadResolutionArgType(arg, type);
	}

	void allocateCastInfoForTest() {
		ImplicitCastInfo info{};
		(void)semantic_analysis.allocateCastInfo(info);
	}

	size_t castInfoTableCountForTest() const {
		return semantic_analysis.castInfoTableCount();
	}

	size_t odrUsedSpecialMemberCountForTest() const {
		return semantic_analysis.odrUsedSpecialMemberCount();
	}

	void recordOdrUsedSpecialMemberForTest(TypeId owner, const StructTypeInfo& info, SpecialMemberKind kind, ASTNode declaration) {
		semantic_analysis.recordOdrUsedSpecialMember(owner, info, kind, std::move(declaration));
	}

	void recordRequiredDefaultArgPublicationForTest(const TemplateParameterNode& param, std::span<const TemplateParameterNode> template_params,
		std::span<const TemplateTypeArg> template_args) {
		parser.recordRequiredDefaultArgPublication(param, template_params, template_args, NamespaceHandle{});
	}

	size_t pendingRequiredDefaultArgReplayCountForTest() const {
		return parser.pending_required_default_arg_replays_.size();
	}

	void setResolvedSubscriptCacheForTest(const ArraySubscriptNode& node, const FunctionDeclarationNode* function) {
		semantic_analysis.op_subscript_table_[&node] = function;
		semantic_analysis.journalPointerCacheWrite(&node);
	}

	OperatorOverloadResult resolveBinaryOperatorTemplateForTest(
		BinaryOperatorNode& bin_op, OverloadableOperator op_kind, const TypeSpecifierNode& lhs_type, const TypeSpecifierNode& rhs_type) {
		const CanonicalTypeId lhs_id = semantic_analysis.canonicalizeType(lhs_type);
		return semantic_analysis.tryResolveBinaryOperatorTemplateOverload(bin_op, op_kind, semantic_analysis.type_context_.get(lhs_id), rhs_type);
	}

	void resolveSubscriptOperatorForTest(const ArraySubscriptNode& subscript_node) {
		semantic_analysis.tryResolveSubscriptOperator(subscript_node);
	}

	ResolvedFunctionQueryResult resolvedSubscriptQueryForTest(const ArraySubscriptNode* subscript_node) const {
		return semantic_analysis.getResolvedOpSubscriptQuery(subscript_node);
	}

	size_t pendingReceiverCallAnnotationCountForTest() const {
		return semantic_analysis.pending_receiver_call_annotations_.size();
	}

	void queuePendingReceiverCallAnnotationForTest(const CallExprNode& call) {
		semantic_analysis.queuePendingReceiverCallAnnotation(call);
	}

	void appendPendingReceiverCallAnnotationForTest(const CallExprNode& call, const FunctionDeclarationNode* owning_function) {
		semantic_analysis.pending_receiver_call_annotations_.push_back({&call, owning_function});
	}

	void rollbackDiscardedAstStateForTest() {
		semantic_analysis.rollbackDiscardedAstState();
	}

	size_t resolvePendingReceiverCallAnnotationsForTest() {
		return semantic_analysis.resolvePendingReceiverCallAnnotations();
	}

	void clearPendingReceiverCallAnnotationsForTest() {
		semantic_analysis.pending_receiver_call_annotations_.clear();
	}

	size_t pendingCopyInitAnnotationCountForTest() const {
		return semantic_analysis.pending_copy_init_annotations_.size();
	}

	void queuePendingCopyInitAnnotationForTest(const ASTNode& init_expr) {
		semantic_analysis.pending_copy_init_annotations_.push_back({init_expr, CanonicalTypeId{}});
	}

	void resolvePendingCopyInitAnnotationsForTest() {
		semantic_analysis.resolvePendingCopyInitAnnotations();
	}

	void clearPendingCopyInitAnnotationsForTest() {
		semantic_analysis.pending_copy_init_annotations_.clear();
	}

	size_t activeParserLocalCheckpointCountForTest() const {
		return parser.active_parser_local_checkpoint_count_;
	}

	size_t activeSavedTokenCountForTest() const {
		size_t active = 0;
		for (const std::optional<Parser::SavedToken>& slot : parser.saved_tokens_) {
			if (slot.has_value()) {
				++active;
			}
		}
		return active;
	}

	std::optional<StringHandle> probeFailedTemplateTemplateArgumentForTest() {
		Token resolved_token{};
		return parser.tryConsumePublishedTemplateTemplateArgumentName(resolved_token);
	}

	void setExpressionSlotForTest(const ASTNode& node, const SemanticSlot& slot) {
		semantic_analysis.setSlot(node, slot);
	}

	CanonicalTypeId internTypeForTest(const TypeSpecifierNode& type) {
		return semantic_analysis.canonicalizeType(type);
	}

	void setExpressionResultIdForTest(const void* handle, ExprId id) {
		SemanticSlot slot;
		slot.expression_result_id = id;
		semantic_analysis.setSlotBySyntaxHandle(handle, slot);
	}

	void setPublishedExpressionSlotForTest(const void* handle, const SemanticExprInfo& published, ExprId id) {
		SemanticSlot slot;
		slot.type_id = published.type_id;
		slot.cast_info_index = published.cast_info_index;
		slot.value_category = published.value_category;
		slot.expression_result_id = id;
		semantic_analysis.setSlotBySyntaxHandle(handle, slot);
	}

	void publishExpressionAddressabilityForTest(const ASTNode& node, SemanticAddressability addressability) {
		semantic_analysis.publishExpressionAddressability(node, addressability);
	}

	void publishThrowOperandTypeForTest(const ASTNode& operand) {
		semantic_analysis.publishThrowOperandType(operand);
	}

	void publishResolvedBinaryOperatorResultForTest(const ExpressionNode& node, const BinaryOperatorNode& binary) {
		semantic_analysis.publishResolvedBinaryOperatorResult(node, binary);
	}

	size_t structContextDepthForTest() const {
		return parser.struct_parsing_context_stack_.size();
	}

	const FunctionDeclarationNode* currentFunctionForTest() const {
		return parser.current_function_;
	}

	Linkage currentLinkageForTest() const {
		return parser.current_linkage_;
	}

	void pushMemberContextForTest(StringHandle struct_name) {
		parser.member_function_context_stack_.push_back({struct_name, TypeIndex{}, nullptr, nullptr, false});
	}

	void pushStructContextForTest(StringHandle struct_name) {
		Parser::StructParsingContext context{};
		context.struct_name = StringTable::getStringView(struct_name);
		context.struct_node = nullptr;
		context.namespace_handle = NamespaceHandle{};
		parser.struct_parsing_context_stack_.push_back(std::move(context));
	}

	void setCurrentFunctionForTest(const FunctionDeclarationNode* function) {
		parser.current_function_ = function;
	}

	void setLinkageForTest(Linkage linkage) {
		parser.current_linkage_ = linkage;
	}

	size_t classTemplatePackDepthForTest() const {
		return parser.class_template_pack_stack_.size();
	}

	size_t lambdaCaptureDepthForTest() const {
		return parser.lambda_capture_stack_.size();
	}

	size_t classTemplatePackSizeForTest(size_t stack_index, size_t pack_index) const {
		return parser.class_template_pack_stack_[stack_index][pack_index].pack_size;
	}

	bool lambdaCaptureContainsForTest(
		size_t stack_index, StringHandle name, LambdaCaptureNode::CaptureKind kind) const {
		const auto& captures = parser.lambda_capture_stack_[stack_index];
		const auto found = captures.find(name);
		return found != captures.end() && found->second == kind;
	}

	void pushClassTemplatePackForTest(std::string_view pack_name, size_t pack_size) {
		parser.class_template_pack_stack_.push_back({Parser::ClassTemplatePackInfo{pack_name, pack_size}});
	}

	void pushLambdaCaptureForTest(StringHandle name, LambdaCaptureNode::CaptureKind kind) {
		Parser::LambdaCaptureBindings captures;
		captures.emplace(name, kind);
		parser.lambda_capture_stack_.push_back(std::move(captures));
	}

	void openClassTemplatePackGuardForTest(std::string_view pack_name, size_t pack_size) {
		class_pack_guard_for_test_.emplace(parser.class_template_pack_stack_);
		class_pack_guard_for_test_->push({Parser::ClassTemplatePackInfo{pack_name, pack_size}});
	}

	void closeClassTemplatePackGuardForTest() {
		class_pack_guard_for_test_.reset();
	}

	void openLambdaCaptureGuardForTest(StringHandle name, LambdaCaptureNode::CaptureKind kind) {
		lambda_capture_guard_for_test_.emplace(parser.lambda_capture_stack_);
		Parser::LambdaCaptureBindings captures;
		captures.emplace(name, kind);
		lambda_capture_guard_for_test_->push(std::move(captures));
	}

	void closeLambdaCaptureGuardForTest() {
		lambda_capture_guard_for_test_.reset();
	}

	void setPendingTemplateArgsForTest(TemplateArgumentVector args) {
		parser.pending_explicit_template_args_.emplace(std::move(args));
	}

	bool hasPendingTemplateArgsForTest() const {
		return parser.pending_explicit_template_args_.has_value();
	}

	size_t pendingTemplateArgCountForTest() const {
		return parser.pending_explicit_template_args_->size();
	}

	int64_t pendingTemplateArgValueForTest(size_t index) const {
		return (*parser.pending_explicit_template_args_)[index].value;
	}

	CallingConvention callingConventionForTest() const {
		return parser.last_calling_convention_;
	}

	void setCallingConventionForTest(CallingConvention convention) {
		parser.last_calling_convention_ = convention;
	}

	const FunctionDeclarationNode* tryMaterializeLazyCallTargetForTest(const FunctionDeclarationNode& function_decl) {
		return semantic_analysis.tryMaterializeLazyCallTarget(&function_decl);
	}

	CompileContext compile_context;
	Lexer lexer;
	SemanticAnalysis semantic_analysis;
	Parser parser;
	std::optional<Parser::ClassTemplatePackGuard> class_pack_guard_for_test_;
	std::optional<Parser::LambdaCaptureStackGuard> lambda_capture_guard_for_test_;
};

} // namespace FlashCpp::Tests
