#include "Parser.h"
#include "IrGenerator.h"
#include "CallNodeHelpers.h"
#include "SemanticAnalysis.h"
#include "TypeSizeQuery.h"

namespace {

const ExpressionNode* callExpressionReceiver(const CallExprNode& callExprNode) {
	if (!callExprNode.has_receiver()) {
		return nullptr;
	}
	const ExpressionNode* receiver = callExprNode.receiver().get_if<ExpressionNode>();
	return receiver != nullptr && std::get_if<CallExprNode>(receiver) != nullptr ? receiver : nullptr;
}

// var_counter is reset for every function, so it cannot name labels that stay
// distinct across functions. Label names are interned globally, and a repeated
// name would make the converter record only the last function's label position.
uint64_t nextMemberPointerLabelId() {
	static uint64_t next_id = 1;
	return next_id++;
}

} // namespace

std::optional<ExprResult> AstToIr::tryGenerateMemberPointerCallIr(const CallExprNode& callExprNode, const PointerToMemberAccessNode& access,
	const std::optional<ResultDestination>& destination) {
	auto sema_services = sema_.parserSemanticServices();
	const TypeSpecifierQueryResult member_pointer_query = sema_services.getExpressionTypeQuery(access.member_pointer());
	if (member_pointer_query.state != TypeSpecifierQueryResult::State::Available || !member_pointer_query.type.has_value()) {
		return std::nullopt;
	}
	const TypeSpecifierNode& member_pointer_type = *member_pointer_query.type;
	if (!member_pointer_type.is_member_function_pointer() || !member_pointer_type.has_function_signature()) {
		return std::nullopt;
	}
	const ASTNode& object_node = access.object();
	const ExpressionNode* object_expr = object_node.get_if<ExpressionNode>();
	const ExpressionNode* member_pointer_expr = access.member_pointer().get_if<ExpressionNode>();
	if (object_expr == nullptr || member_pointer_expr == nullptr) {
		return std::nullopt;
	}
	const TypeSpecifierQueryResult object_query = sema_services.getExpressionTypeQuery(object_node);
	const TypeSpecifierNode* object_type =
		object_query.state == TypeSpecifierQueryResult::State::Available && object_query.type.has_value()
			? &*object_query.type
			: nullptr;
	const TypeId member_pointer_id = sema_.canonicalStructuralTypeId(member_pointer_type);
	if (!member_pointer_id) {
		return std::nullopt;
	}
	CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
	const CanonicalTypeNode member_pointer_node = canonical_types.node(member_pointer_id);
	if (member_pointer_node.kind != CanonicalTypeKind::MemberFunctionPointer) {
		return std::nullopt;
	}
	const TypeId member_owner_id = canonical_types.memberPointerOwner(member_pointer_id);
	const EntityId member_owner_entity = canonical_types.recordEntity(member_owner_id);
	if (!member_owner_entity) {
		return std::nullopt;
	}
	const TypeInfo* member_owner_info = tryFindTypeInfoByEntityId(member_owner_entity);
	if (member_owner_info == nullptr) {
		return std::nullopt;
	}
	const TypeIndex member_owner_type_index = member_owner_info->registeredTypeIndex().withCategory(TypeCategory::Struct);

	ExprResult object_result = access.is_arrow()
		? visitExpressionNode(*object_expr, ExpressionContext::Load)
		: visitExpressionNode(*object_expr, ExpressionContext::LValueAddress);
	TypeIndex object_type_index = object_type != nullptr ? object_type->type_index() : object_result.type_index;
	if (!object_type_index.is_valid()) {
		throw InternalError("Member-function-pointer call requires canonical object type identity");
	}
	const TypeCategory object_category = object_type != nullptr ? object_type->type() : object_result.typeEnum();
	const int object_size_bits = object_type != nullptr ? static_cast<int>(object_type->size_in_bits()) : object_result.size_in_bits.value;
	IrValue this_value;
	if (access.is_arrow() || object_result.storage == ValueStorage::ContainsAddress) {
		this_value = toIrValue(object_result.value);
	} else if (const auto* global_name = std::get_if<StringHandle>(&object_result.value)) {
		// The receiver is a named lvalue. A parameter or local still lives in a
		// frame slot; only a namespace-scope/static name needs a global address.
		if (symbol_table.lookup(*global_name).has_value()) {
			this_value = IrValue(emitAddressOf(object_category, object_size_bits, toIrValue(object_result.value), callExprNode.called_from()));
		} else {
			this_value = IrValue(emitGlobalObjectAddress(*global_name, callExprNode.called_from()));
		}
	} else if (const auto* receiver_temp = std::get_if<TempVar>(&object_result.value)) {
		if (const auto lvalue_info = getTempVarLValueInfo(*receiver_temp);
			lvalue_info.has_value() && lvalue_info->kind == LValueInfo::Kind::Global) {
			const auto* metadata_global_name = std::get_if<StringHandle>(&lvalue_info->base);
			if (metadata_global_name == nullptr) {
				throw InternalError("global lvalue metadata has no global name");
			}
			this_value = IrValue(emitGlobalObjectAddress(*metadata_global_name, callExprNode.called_from()));
		} else {
			TempVar this_address = emitAddressOf(object_category, object_size_bits, toIrValue(object_result.value), callExprNode.called_from());
			this_value = IrValue(this_address);
		}
	} else {
		TempVar this_address = emitAddressOf(object_category, object_size_bits, toIrValue(object_result.value), callExprNode.called_from());
		this_value = IrValue(this_address);
	}
	if (object_type_index != member_owner_type_index) {
		if (!access.is_arrow() && std::holds_alternative<LocalVarId>(this_value)) {
			const LocalVarId object_key = std::get<LocalVarId>(this_value);
			TempVar this_address = emitAddressOf(object_category, object_size_bits, IrValue(object_key), callExprNode.called_from());
			this_value = IrValue(this_address);
		}
		const IrOperand object_pointer_value = std::visit(
			[](const auto& value) -> IrOperand { return value; },
			this_value);
		ExprResult object_pointer = makeExprResult(
			object_type_index.withCategory(TypeCategory::Struct),
			SizeInBits{POINTER_SIZE_BITS},
			object_pointer_value,
			PointerDepth{1},
			ValueStorage::ContainsAddress);
		object_pointer = adjustDerivedToBasePointer(
			object_pointer,
			object_type_index.withCategory(TypeCategory::Struct),
			member_owner_type_index,
			PointerDepth{1},
			callExprNode.called_from());
		this_value = toIrValue(object_pointer.value);
		object_type_index = member_owner_type_index;
	}

	ExprResult member_pointer_result = visitExpressionNode(*member_pointer_expr);
	// Runtime member-function-pointer values keep the callee's code address unless
	// a `this` adjustment or virtual dispatch is required. Such a value sets the
	// descriptor tag and names a read-only {target, adjustment, flags} record.
	// A named parameter or local reaches this point as the storage that holds the
	// value, so every read goes through that slot.
	std::variant<StringHandle, TempVar, LocalVarId> member_pointer_operand;
	if (const TempVar* temp = std::get_if<TempVar>(&member_pointer_result.value)) {
		member_pointer_operand = *temp;
	} else if (const LocalVarId* local = std::get_if<LocalVarId>(&member_pointer_result.value)) {
		member_pointer_operand = *local;
	} else if (const StringHandle* name = std::get_if<StringHandle>(&member_pointer_result.value)) {
		const bool is_codegen_local = symbol_table.lookup(*name).has_value();
		if (!is_codegen_local && global_symbol_table_ != nullptr && global_symbol_table_->lookup(*name).has_value()) {
			TempVar loaded = var_counter.next();
			GlobalLoadOp load_op;
			load_op.result = makeTypedValue(TypeCategory::MemberFunctionPointer, SizeInBits{64}, IrValue{loaded});
			load_op.global_name = *name;
			load_op.is_array = false;
			ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(load_op), callExprNode.called_from()));
			member_pointer_operand = loaded;
		} else {
			member_pointer_operand = *name;
		}
	} else {
		throw InternalError("Member-function-pointer call target did not produce a descriptor operand");
	}
	const IrValue member_pointer_value = std::visit(
		[](const auto& value) -> IrValue { return IrValue(value); },
		member_pointer_operand);
	const auto loadDescriptorWord = [&](const std::variant<StringHandle, TempVar, LocalVarId>& base, size_t offset,
		TypeCategory word_type) -> TempVar {
		TempVar word = var_counter.next();
		MemberLoadOp load;
		load.result = makeTypedValue(word_type, SizeInBits{64}, IrValue{word});
		load.object = base;
		load.member_name = StringTable::getOrInternStringHandle("__mfp_descriptor_word");
		load.offset = static_cast<int>(offset);
		load.struct_type_info = nullptr;
		load.is_pointer_to_member = true;
		ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(load), callExprNode.called_from()));
		return word;
	};

	const FunctionSignature& signature = member_pointer_type.function_signature();
	std::vector<TypedValue> explicit_arguments;
	appendIndirectCallArguments(explicit_arguments, callExprNode, &signature);
	TempVar ret_var = var_counter.next();
	const TypeSpecifierNode return_type = buildFunctionSignatureReturnType(signature);
	std::optional<LocalVarId> direct_destination;
	bool hidden_return_destination = false;
	auto buildCallArguments = [&](IrValue this_argument) {
		std::vector<TypedValue> call_arguments;
		call_arguments.reserve(1 + explicit_arguments.size());
		call_arguments.push_back(makeMemberThisCallArgument(member_owner_type_index, std::move(this_argument)));
		call_arguments.insert(call_arguments.end(), explicit_arguments.begin(), explicit_arguments.end());
		return call_arguments;
	};
	const auto configureCall = [&](IndirectCallOp& op, std::vector<TypedValue> call_arguments) {
		op.result = ret_var;
		op.arguments = std::move(call_arguments);
		populateIndirectCallReturnInfo(op, signature);
		if (op.use_return_slot && destination.has_value() && resultDestinationMatchesType(*destination, return_type)) {
			if (destination->isLocalObject()) {
				op.result_destination = destination->local_id;
				direct_destination = destination->local_id;
			} else {
				op.result_to_hidden_return_slot = true;
				hidden_return_destination = true;
			}
		}
	};

	// The backend falls through to `label_true` and jumps to `label_false`, so
	// each true block is emitted immediately after its conditional branch.
	const uint64_t label_id = nextMemberPointerLabelId();
	const auto makeLabel = [label_id](std::string_view prefix) {
		return StringTable::getOrInternStringHandle(StringBuilder().append(prefix).append(label_id).commit());
	};
	const StringHandle descriptor_label = makeLabel("member_pointer_descriptor_"sv);
	const StringHandle direct_label = makeLabel("member_pointer_direct_"sv);
	const StringHandle virtual_label = makeLabel("member_pointer_virtual_"sv);
	const StringHandle adjusted_label = makeLabel("member_pointer_adjusted_"sv);
	const StringHandle descriptor_end_label = makeLabel("member_pointer_descriptor_end_"sv);
	const StringHandle end_label = makeLabel("member_pointer_call_end_"sv);

	TempVar tagged_bits = var_counter.next();
	BinaryOp tag_test;
	tag_test.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, member_pointer_value);
	tag_test.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, kMemberFunctionPointerDescriptorTag);
	tag_test.result = tagged_bits;
	ir_.addInstruction(IrInstruction(IrOpcode::BitwiseAnd, std::move(tag_test), callExprNode.called_from()));
	TempVar is_descriptor = var_counter.next();
	BinaryOp tag_present;
	tag_present.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, IrValue{tagged_bits});
	tag_present.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, 0ULL);
	tag_present.result = is_descriptor;
	ir_.addInstruction(IrInstruction(IrOpcode::NotEqual, std::move(tag_present), callExprNode.called_from()));
	CondBranchOp descriptor_branch;
	descriptor_branch.label_true = descriptor_label;
	descriptor_branch.label_false = direct_label;
	descriptor_branch.condition = makeTypedValue(TypeCategory::Bool, SizeInBits{8}, IrValue{is_descriptor});
	ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, std::move(descriptor_branch), callExprNode.called_from()));

	// Descriptor block: clear the tag, load the record, and adjust `this` from the
	// member-pointer owner to the function's declaring class ([conv.mem]).
	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = descriptor_label}, callExprNode.called_from()));
	BinaryOp untag;
	untag.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, member_pointer_value);
	untag.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, ~kMemberFunctionPointerDescriptorTag);
	untag.result = var_counter.next();
	const TempVar descriptor_address = std::get<TempVar>(untag.result);
	ir_.addInstruction(IrInstruction(IrOpcode::BitwiseAnd, std::move(untag), callExprNode.called_from()));
	const TempVar target_word = loadDescriptorWord(descriptor_address, 0, TypeCategory::MemberFunctionPointer);
	const TempVar adjustment_word = loadDescriptorWord(descriptor_address, 8, TypeCategory::LongLong);
	const TempVar flags_word = loadDescriptorWord(descriptor_address, 16, TypeCategory::UnsignedLongLong);
	BinaryOp adjust_this;
	adjust_this.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, this_value);
	adjust_this.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, IrValue{adjustment_word});
	adjust_this.result = var_counter.next();
	const TempVar adjusted_this = std::get<TempVar>(adjust_this.result);
	ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(adjust_this), callExprNode.called_from()));

	TempVar is_virtual = var_counter.next();
	BinaryOp virtual_test;
	virtual_test.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, IrValue{flags_word});
	virtual_test.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, 0ULL);
	virtual_test.result = is_virtual;
	ir_.addInstruction(IrInstruction(IrOpcode::NotEqual, std::move(virtual_test), callExprNode.called_from()));
	CondBranchOp virtual_branch;
	virtual_branch.label_true = virtual_label;
	virtual_branch.label_false = adjusted_label;
	virtual_branch.condition = makeTypedValue(TypeCategory::Bool, SizeInBits{8}, IrValue{is_virtual});
	ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, std::move(virtual_branch), callExprNode.called_from()));

	// Virtual target: load the declaring-class subobject's vptr, then the slot's
	// function address. `target_word` is that slot's byte offset in the
	// declaring class's published vtable.
	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = virtual_label}, callExprNode.called_from()));
	TempVar vtable_pointer = var_counter.next();
	DereferenceOp load_vtable;
	load_vtable.result = vtable_pointer;
	load_vtable.pointer = makeTypedValue(
		nativeTypeIndex(TypeCategory::UnsignedLongLong), SizeInBits{64}, IrValue{adjusted_this}, PointerDepth{1});
	ir_.addInstruction(IrInstruction(IrOpcode::Dereference, std::move(load_vtable), callExprNode.called_from()));
	BinaryOp slot_address;
	slot_address.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, IrValue{vtable_pointer});
	slot_address.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, IrValue{target_word});
	slot_address.result = var_counter.next();
	const TempVar vtable_slot = std::get<TempVar>(slot_address.result);
	ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(slot_address), callExprNode.called_from()));
	TempVar virtual_target = var_counter.next();
	DereferenceOp load_virtual_target;
	load_virtual_target.result = virtual_target;
	load_virtual_target.pointer = makeTypedValue(
		nativeTypeIndex(TypeCategory::UnsignedLongLong), SizeInBits{64}, IrValue{vtable_slot}, PointerDepth{1});
	ir_.addInstruction(IrInstruction(IrOpcode::Dereference, std::move(load_virtual_target), callExprNode.called_from()));
	IndirectCallOp virtual_call;
	configureCall(virtual_call, buildCallArguments(IrValue{adjusted_this}));
	virtual_call.function_pointer = virtual_target;
	ir_.addInstruction(IrInstruction(IrOpcode::IndirectCall, std::move(virtual_call), callExprNode.called_from()));
	ir_.addInstruction(IrInstruction(IrOpcode::Branch, BranchOp{.target_label = descriptor_end_label}, callExprNode.called_from()));

	// Non-virtual descriptor: call the target word with the adjusted `this`.
	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = adjusted_label}, callExprNode.called_from()));
	IndirectCallOp adjusted_call;
	configureCall(adjusted_call, buildCallArguments(IrValue{adjusted_this}));
	adjusted_call.function_pointer = target_word;
	ir_.addInstruction(IrInstruction(IrOpcode::IndirectCall, std::move(adjusted_call), callExprNode.called_from()));
	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = descriptor_end_label}, callExprNode.called_from()));
	ir_.addInstruction(IrInstruction(IrOpcode::Branch, BranchOp{.target_label = end_label}, callExprNode.called_from()));

	// Plain member pointer: the value is the callee's code address and the
	// object already needed no base-offset adjustment at address-of time.
	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = direct_label}, callExprNode.called_from()));
	IndirectCallOp direct_call;
	configureCall(direct_call, buildCallArguments(this_value));
	direct_call.function_pointer = member_pointer_operand;
	ir_.addInstruction(IrInstruction(IrOpcode::IndirectCall, std::move(direct_call), callExprNode.called_from()));
	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = end_label}, callExprNode.called_from()));

	if (hidden_return_destination) {
		setTempVarMetadata(ret_var, TempVarMetadata::makeReturnSlotPRValue());
	}
	if (direct_destination.has_value()) {
		return makeExprResult(return_type.type_index(), SizeInBits{return_type.size_in_bits()},
			IrOperand{*direct_destination}, PointerDepth{}, ValueStorage::ContainsData);
	}
	return buildIndirectCallReturnResult(signature, ret_var);
}

ExprResult AstToIr::generateMemberFunctionCallIr(const CallExprNode& callExprNode, ExpressionContext context) {
	return generateMemberFunctionCallIr(callExprNode, context, nullptr);
}

ExprResult AstToIr::generateMemberFunctionCallIr(const CallExprNode& callExprNode, ExpressionContext context, const void* sema_call_key) {
	return generateMemberFunctionCallIr(callExprNode, context, sema_call_key, TypeIndex{});
}

ExprResult AstToIr::generateMemberFunctionCallIr(const CallExprNode& callExprNode, ExpressionContext context,
	const std::optional<ResultDestination>& destination) {
	return generateMemberFunctionCallIr(callExprNode, context, nullptr, TypeIndex{}, destination);
}

ExprResult AstToIr::generateMemberFunctionCallIr(const CallExprNode& callExprNode, ExpressionContext context, const void* sema_call_key,
	const std::optional<ResultDestination>& destination) {
	return generateMemberFunctionCallIr(callExprNode, context, sema_call_key, TypeIndex{}, destination);
}

ExprResult AstToIr::generateMemberFunctionCallIr(const CallExprNode& callExprNode, ExpressionContext context, const void* sema_call_key,
	TypeIndex receiver_owner_type_index) {
	return generateMemberFunctionCallIr(callExprNode, context, sema_call_key, receiver_owner_type_index, std::nullopt);
}

ExprResult AstToIr::generateMemberFunctionCallIr(const CallExprNode& callExprNode, ExpressionContext context, const void* sema_call_key,
	TypeIndex receiver_owner_type_index, const std::optional<ResultDestination>& destination) {
	// Explicit-owner calls carry metadata for one call only, so they bypass the chain worklist.
	if (!receiver_owner_type_index.is_valid()) {
		const ExpressionNode* innermost_receiver = callExpressionReceiver(callExprNode);
		if (innermost_receiver != nullptr) {
			std::vector<const CallExprNode*> receiver_chain;
			const CallExprNode* current = &callExprNode;
			while (const ExpressionNode* receiver = callExpressionReceiver(*current)) {
				receiver_chain.push_back(current);
				innermost_receiver = receiver;
				current = std::get_if<CallExprNode>(receiver);
			}
			// Lower the innermost receiver normally, then replay the chain without native recursion.
			ExprResult result = visitExpressionNode(*innermost_receiver);
			const std::optional<ResultDestination> empty_destination;
			bool outermost_call = true;
			for (auto it = receiver_chain.rbegin(); it != receiver_chain.rend(); ++it) {
				const void* call_key = outermost_call ? sema_call_key : static_cast<const void*>(*it);
				ExpressionContext call_context = outermost_call ? context : ExpressionContext::Load;
				const std::optional<ResultDestination>& call_destination =
					outermost_call ? destination : empty_destination;
				result = generateMemberFunctionCallIrBody(**it, call_context, call_key, TypeIndex{}, &result, call_destination);
				outermost_call = false;
			}
			return result;
		}
	}
	return generateMemberFunctionCallIrBody(
		callExprNode, context, sema_call_key, receiver_owner_type_index, nullptr, destination);
}

ExprResult AstToIr::generateMemberFunctionCallIrBody(const CallExprNode& callExprNode, ExpressionContext context, const void* sema_call_key,
	TypeIndex receiver_owner_type_index, const ExprResult* precomputed_receiver,
	const std::optional<ResultDestination>& destination) {
	std::optional<LocalVarId> direct_destination;
	bool hidden_return_destination = false;
	std::vector<IrOperand> irOperands;
	irOperands.reserve(5 + callExprNode.arguments().size() * 4); // ret + name + this + ~4 per arg

	auto sema_services = sema_.parserSemanticServices();
	if (callExprNode.has_receiver()) {
		if (const ExpressionNode* receiver = callExprNode.receiver().get_if<ExpressionNode>()) {
			if (const PointerToMemberAccessNode* access = std::get_if<PointerToMemberAccessNode>(receiver)) {
				if (std::optional<ExprResult> member_pointer_call =
						tryGenerateMemberPointerCallIr(callExprNode, *access, destination);
					member_pointer_call.has_value()) {
					return std::move(*member_pointer_call);
				}
			}
		}
	}
	const FunctionDeclarationNode* parser_member_func_decl =
		callExprNode.callee().function_declaration_or_null();
	ResolvedFunctionQueryResult sema_resolved_direct_query;
	if (sema_call_key != nullptr) {
		sema_resolved_direct_query =
			sema_services.getResolvedDirectCallQuery(sema_call_key);
	}
	const FunctionDeclarationNode* sema_resolved_member_func =
		sema_resolved_direct_query.state == ResolvedFunctionQueryResult::State::Available
			? sema_resolved_direct_query.function
			: nullptr;
	const bool has_sema_resolved_member_target = sema_resolved_member_func != nullptr || receiver_owner_type_index.is_valid();
	if (sema_call_key != nullptr &&
		sema_normalized_current_function_ &&
		parser_member_func_decl == nullptr &&
		sema_resolved_direct_query.state == ResolvedFunctionQueryResult::State::NotYetAnalyzed) {
		throw InternalError("Normalized member-call direct query remained NotYetAnalyzed");
	}
	if (parser_member_func_decl == nullptr && sema_resolved_member_func == nullptr) {
		throw InternalError("CallExprNode with receiver is missing FunctionDeclarationNode");
	}
	const FunctionDeclarationNode& member_func_decl =
		sema_resolved_member_func != nullptr
			? *sema_resolved_member_func
			: *parser_member_func_decl;

	FLASH_LOG(Codegen, Debug, "=== generateMemberFunctionCallIr START ===");

	// ODR-use: an in-class member definition is inline, so this call is what
	// requires its body. Virtual dispatch through a published vftable requests
	// its slot bodies separately.
	requestInlineFunctionEmission(member_func_decl);

	// Get the object expression
	ASTNode object_node = callExprNode.receiver();
	auto emitReceiver = [&](const ASTNode& receiver_node) -> ExprResult {
		if (precomputed_receiver != nullptr) {
			return *precomputed_receiver;
		}
		return visitExpressionNode(receiver_node.as<ExpressionNode>());
	};
	std::optional<StringHandle> immediate_lambda_object_name;
	std::optional<TypeSpecifierNode> immediate_lambda_object_type;

	// Special case: Immediate lambda invocation [](){}()
	// Check if the object is a LambdaExpressionNode (either directly or wrapped in ExpressionNode)
	const LambdaExpressionNode* lambda_ptr = nullptr;

	if (object_node.is<LambdaExpressionNode>()) {
		// Lambda stored directly
		lambda_ptr = &object_node.as<LambdaExpressionNode>();
	} else if (object_node.is<ExpressionNode>()) {
		const ExpressionNode& object_expr = object_node.as<ExpressionNode>();
		if (const auto* lambda_expression = std::get_if<LambdaExpressionNode>(&object_expr)) {
			// Lambda wrapped in ExpressionNode
			lambda_ptr = lambda_expression;
		}
	}

	if (lambda_ptr) {
		const LambdaExpressionNode& lambda = *lambda_ptr;

		// CRITICAL: First, collect the lambda for generation!
		// This ensures operator() and __invoke functions will be generated.
		// Without this, the lambda is never added to collected_lambdas_ and
		// its functions are never generated, causing linker errors.
		ExprResult lambda_result = generateLambdaExpressionIr(lambda, std::string_view{}, LocalVarId{});

		// Check if this is a generic lambda (has auto parameters or an explicit
		// C++20 lambda template parameter list).
		bool is_generic = false;
		for (const auto& param_node : lambda.parameters()) {
			if (param_node.is<DeclarationNode>()) {
				const auto& param_decl = param_node.as<DeclarationNode>();
				const auto& param_type = param_decl.type_specifier_node();
				if (isPlaceholderAutoType(param_type.type())) {
					is_generic = true;
				}
				if (lambda.has_template_params() &&
					std::find(lambda.template_params().begin(), lambda.template_params().end(),
							  param_type.token().value()) != lambda.template_params().end()) {
					is_generic = true;
				}
			}
		}

		// For non-capturing lambdas, we can optimize by calling __invoke directly
		// (a static function that doesn't need a 'this' pointer).
		// For capturing lambdas, we must call operator() with the closure object.
		if (lambda.captures().empty()) {
			// Non-capturing lambda: call __invoke directly
			StringHandle closure_type_name = lambda.generate_lambda_name();
			StringHandle invoke_name = StringTable::getOrInternStringHandle(StringBuilder().append(closure_type_name).append("_invoke"sv));

			// Generate a direct function call to __invoke
			TempVar ret_var = var_counter.next();

			// Build TypeSpecifierNode for return type (needed for mangling)
			// Per C++20 §7.5.5.1, a lambda with no return statements deduces void
			TypeSpecifierNode return_type_node(TypeIndex{}.withCategory(TypeCategory::Void), 0, callExprNode.called_from(), CVQualifier::None, ReferenceQualifier::None);
			if (lambda.return_type().has_value()) {
				const auto& ret_type = lambda.return_type()->as<TypeSpecifierNode>();
				return_type_node = ret_type;
			}
			CallOp call_op = createCallOp(ret_var, StringHandle{}, return_type_node, false, false);

			// Build TypeSpecifierNodes for parameters (needed for mangling)
			// For generic lambdas, we need to deduce auto parameters from arguments
			using DeducedParamType = std::pair<size_t, TypeSpecifierNode>;
			std::vector<TypeSpecifierNode> param_types;
			std::vector<DeducedParamType> deduced_param_types; // For generic lambdas

			if (is_generic) {
				// First, collect argument types
				std::vector<TypeSpecifierNode> arg_types;
				callExprNode.arguments().visit([&](ASTNode argument) {
					const ExpressionNode& arg_expr = argument.as<ExpressionNode>();
					if (std::holds_alternative<IdentifierNode>(arg_expr)) {
						const auto& identifier = std::get<IdentifierNode>(arg_expr);
						const std::optional<ASTNode> symbol = symbol_table.lookup(identifier.name());
						if (symbol.has_value()) {
							const DeclarationNode* decl = get_decl_from_symbol(*symbol);
							if (decl) {
								TypeSpecifierNode type_node = decl->type_specifier_node();
								// Resolve auto type from lambda initializer if available
								if (isPlaceholderAutoType(type_node.type())) {
									if (auto deduced = deduceLambdaClosureType(*symbol, decl->identifier_token())) {
										type_node = *deduced;
									}
								}
								arg_types.push_back(type_node);
							} else {
								// Default to int
								arg_types.push_back(TypeSpecifierNode(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None));
							}
						} else {
							arg_types.push_back(TypeSpecifierNode(TypeCategory::Int, TypeQualifier::None, 32, Token{}, CVQualifier::None));
						}
					} else if (std::holds_alternative<BoolLiteralNode>(arg_expr)) {
						arg_types.push_back(TypeSpecifierNode(TypeCategory::Bool, TypeQualifier::None, 8, Token{}, CVQualifier::None));
					} else if (const auto* literal = std::get_if<NumericLiteralNode>(&arg_expr)) {
						arg_types.push_back(TypeSpecifierNode(literal->type(), TypeQualifier::None,
															  static_cast<unsigned char>(literal->sizeInBits()), Token{}, CVQualifier::None));
					} else {
						// For complex expressions, evaluate and get type
						ExprResult operand_result = visitExpressionNode(arg_expr);
						arg_types.push_back(TypeSpecifierNode(
							operand_result.typeEnum(),
							TypeQualifier::None,
							static_cast<unsigned char>(operand_result.size_in_bits.value),
							Token{}, CVQualifier::None));
					}
				});

				// Now build param_types with deduced types for auto parameters
				size_t arg_idx = 0;
				for (const auto& param_node : lambda.parameters()) {
					if (param_node.is<DeclarationNode>()) {
						const auto& param_decl = param_node.as<DeclarationNode>();
						const auto& param_type = param_decl.type_specifier_node();

						const bool is_lambda_own_template_param =
							lambda.has_template_params() &&
							std::find(lambda.template_params().begin(), lambda.template_params().end(),
									  param_type.token().value()) != lambda.template_params().end();
						if ((isPlaceholderAutoType(param_type.type()) || is_lambda_own_template_param) &&
							arg_idx < arg_types.size()) {
							// Deduce type from argument, preserving reference flags from auto&& parameter
							TypeSpecifierNode deduced_type = arg_types[arg_idx];
							// Copy reference flags from auto parameter (e.g., auto&& -> T&&)
							deduced_type.set_reference_qualifier(param_type.reference_qualifier());
							deduced_param_types.push_back({arg_idx, deduced_type});
							param_types.push_back(deduced_type);
						} else {
							param_types.push_back(param_type);
						}
					}
					arg_idx++;
				}

				// Each distinct deduced parameter list is its own call operator
				// specialization. Never overwrite the shared lambda declaration with
				// the most recently seen call; otherwise operator()/__invoke for an
				// earlier specialization disappear and its static locals collide with
				// a later instantiation.
				LambdaInfo* base_lambda_info = nullptr;
				for (auto& lambda_info : collected_lambdas_) {
					if (lambda_info.lambda_id == lambda.lambda_id()) {
						base_lambda_info = &lambda_info;
						break;
					}
				}
				if (base_lambda_info != nullptr) {
					LambdaInfo& matched_lambda_info =
						materializeLambdaCallInstantiation(*base_lambda_info, deduced_param_types);
					sema_.normalizeInstantiatedLambdaBody(matched_lambda_info);
					if (!isPlaceholderAutoType(matched_lambda_info.returnType())) {
						return_type_node = TypeSpecifierNode(
							matched_lambda_info.return_type_index.withCategory(matched_lambda_info.returnType()),
							matched_lambda_info.return_size,
							matched_lambda_info.lambda_token,
							CVQualifier::None,
							matched_lambda_info.return_ref_qualifier);
						call_op.return_type_index = return_type_node.type_index().withCategory(return_type_node.type());
						call_op.return_size_in_bits = SizeInBits{static_cast<int>(return_type_node.size_in_bits())};
					}
				}
			} else {
				// Non-generic: use parameter types directly
				for (const auto& param_node : lambda.parameters()) {
					if (param_node.is<DeclarationNode>()) {
						const auto& param_decl = param_node.as<DeclarationNode>();
						const auto& param_type = param_decl.type_specifier_node();
						param_types.push_back(param_type);
					}
				}
			}

			// Generate mangled name for __invoke (matching how it's defined in generateLambdaInvokeFunction)
			std::string_view mangled = generateMangledNameForCall(
				StringTable::getStringView(invoke_name),
				return_type_node,
				param_types,
				false, // not variadic
				StringHandle{}, // not a member function
				{}, // namespace_path
				false // free function, never const
			);

			call_op.function_name = StringTable::getOrInternStringHandle(mangled);
			call_op.is_variadic = false; // Lambdas cannot be variadic in C++20

			// Add arguments
			callExprNode.arguments().visit([&](ASTNode argument) {
				const ExpressionNode& arg_expr = argument.as<ExpressionNode>();
				ExprResult argument_result = visitExpressionNode(arg_expr);
				if (std::holds_alternative<IdentifierNode>(arg_expr)) {
					const auto& identifier = std::get<IdentifierNode>(arg_expr);
					const std::optional<ASTNode> symbol = symbol_table.lookup(identifier.name());
					StringHandle identifier_name = identifier.nameHandle();
					const auto& decl_node = symbol->as<DeclarationNode>();
					const auto& type_node = decl_node.type_specifier_node();
					// Convert to TypedValue
					TypedValue arg;
					arg.setType(type_node.type());
					arg.ir_type = toIrType(type_node.type());
					arg.size_in_bits = SizeInBits{static_cast<int>(type_node.size_in_bits())};
					arg.value = identifier_name;
					call_op.args.push_back(arg);
				} else {
					// Convert argumentIrOperands to TypedValue
					TypedValue arg = toTypedValue(argument_result);
					call_op.args.push_back(arg);
				}
			});

			// Capture return type info before moving call_op (use-after-move is UB)
			TypeCategory lambda_return_type = call_op.returnType();
			int lambda_return_size = call_op.return_size_in_bits.value;

			// Add the function call instruction with typed payload
			ir_.addInstruction(IrInstruction(IrOpcode::FunctionCall, std::move(call_op), callExprNode.called_from()));

			// Return the result with actual return type from lambda
			return makeExprResult(nativeTypeIndex(lambda_return_type), SizeInBits{static_cast<int>(lambda_return_size)}, IrOperand{ret_var}, PointerDepth{}, ValueStorage::ContainsData);
		}

		if (!std::holds_alternative<StringHandle>(lambda_result.value) || !lambda_result.type_index.is_valid()) {
			throw InternalError("Immediate capturing lambda did not produce a named closure object");
		}

		immediate_lambda_object_name = std::get<StringHandle>(lambda_result.value);
		immediate_lambda_object_type = TypeSpecifierNode(
			lambda_result.type_index.withCategory(TypeCategory::Struct),
			static_cast<int>(lambda_result.size_in_bits.value),
			callExprNode.called_from(),
			CVQualifier::None,
			ReferenceQualifier::None);

		// For capturing lambdas, continue into the regular member function call path
		// using the generated closure variable as the object.
	}

	if (member_func_decl.decl_node().identifier_token().value() == "operator()"sv &&
		object_node.is<ExpressionNode>()) {
		std::optional<TypeSpecifierNode> callee_type;
		ResolvedFunctionQueryResult resolved_op_call_query =
			sema_call_key != nullptr
				? sema_services.getResolvedOpCallQuery(sema_call_key)
				: sema_services.getResolvedOpCallQuery(&callExprNode);
		if (resolved_op_call_query.state == ResolvedFunctionQueryResult::State::NotYetAnalyzed) {
			sema_services.ensureCallableOperatorResolved(callExprNode);
			resolved_op_call_query =
				sema_call_key != nullptr
					? sema_services.getResolvedOpCallQuery(sema_call_key)
					: sema_services.getResolvedOpCallQuery(&callExprNode);
		}
		const FunctionDeclarationNode* resolved_op_call =
			resolved_op_call_query.state == ResolvedFunctionQueryResult::State::Available
				? resolved_op_call_query.function
				: nullptr;
		auto isInconclusiveCallableType = [](const std::optional<TypeSpecifierNode>& candidate) {
			return !candidate.has_value() ||
				   (candidate->category() != TypeCategory::Struct &&
					!candidate->is_function_pointer() &&
					!candidate->has_function_signature());
		};
		TypeSpecifierQueryResult callee_type_query = sema_services.getExpressionTypeQuery(object_node);
		if (callee_type_query.state == TypeSpecifierQueryResult::State::Available) {
			callee_type = callee_type_query.type;
		}
		if (isInconclusiveCallableType(callee_type) &&
			std::holds_alternative<IdentifierNode>(object_node.as<ExpressionNode>()) &&
			current_struct_name_.isValid()) {
			const auto& identifier = std::get<IdentifierNode>(object_node.as<ExpressionNode>());
			if (auto static_member_function_type =
					tryBuildCurrentStructStaticMemberFunctionPointerType(
						identifier.nameHandle());
				static_member_function_type.has_value()) {
				callee_type = *static_member_function_type;
			}
		}
		const bool callee_type_unusable_for_callable =
			isInconclusiveCallableType(callee_type) ||
			(callee_type.has_value() &&
			 (callee_type->type() == TypeCategory::Invalid ||
			  isPlaceholderAutoType(callee_type->type())));
		const bool has_concrete_callable_member =
			resolved_op_call != nullptr || !member_func_decl.parent_struct_name().empty();
		// operator() callable type parser fallback. Probed 2026-05-20 across the full
		// test corpus — never hit for any body. Sema now always resolves the callable type.
		if (callee_type_unusable_for_callable && !has_concrete_callable_member) {
			const bool sema_query_not_yet_analyzed =
				resolved_op_call_query.state == ResolvedFunctionQueryResult::State::NotYetAnalyzed ||
				callee_type_query.state == TypeSpecifierQueryResult::State::NotYetAnalyzed;
			if (sema_query_not_yet_analyzed)
				throw InternalError("Callable operator() receiver query remained NotYetAnalyzed");
			throw InternalError("Callable operator() receiver type could not be resolved: sema should provide callable type");
		}
		if (callee_type.has_value() && (callee_type->is_function_pointer() || callee_type->has_function_signature())) {
			const FunctionSignature* indirect_signature =
				callee_type->has_function_signature() ? &callee_type->function_signature() : nullptr;
			const bool needs_placeholder_return_deduction =
				indirect_signature &&
				indirect_signature->return_type_index.is_valid() &&
				(indirect_signature->returnType() == TypeCategory::UserDefined ||
				 indirect_signature->returnType() == TypeCategory::TypeAlias ||
				 indirect_signature->returnType() == TypeCategory::Template ||
				 isPlaceholderAutoType(indirect_signature->returnType()));
			ExprResult function_ptr_result = emitReceiver(object_node);
			std::variant<StringHandle, TempVar, LocalVarId> function_pointer;
			if (std::holds_alternative<TempVar>(function_ptr_result.value)) {
				function_pointer = std::get<TempVar>(function_ptr_result.value);
			} else if (std::holds_alternative<StringHandle>(function_ptr_result.value)) {
				function_pointer = std::get<StringHandle>(function_ptr_result.value);
			} else if (std::holds_alternative<LocalVarId>(function_ptr_result.value)) {
				function_pointer = std::get<LocalVarId>(function_ptr_result.value);
			} else {
				throw InternalError("Function-pointer call target did not produce a valid indirect call operand");
			}

			TempVar ret_var = var_counter.next();
			setTempVarMetadata(ret_var, TempVarMetadata::makePRValue());

			std::vector<TypedValue> arguments;
			std::vector<ExprResult> argument_results;
			if (needs_placeholder_return_deduction) {
				argument_results.reserve(callExprNode.arguments().size());
			}
			size_t arg_index = 0;
			callExprNode.arguments().visit([&](ASTNode argument) {
				ExprResult argument_result = visitExpressionNode(
					argument.as<ExpressionNode>(),
					indirectCallArgumentContext(indirect_signature, arg_index));
				if (needs_placeholder_return_deduction) {
					argument_results.push_back(argument_result);
				}
				arguments.push_back(buildIndirectCallArgumentFromResult(argument_result, indirect_signature, arg_index, callExprNode.called_from()));
				++arg_index;
			});

			IndirectCallOp op{
				.result = ret_var,
				.function_pointer = std::move(function_pointer),
				.arguments = std::move(arguments), .result_destination = std::nullopt};
			if (callee_type->has_function_signature()) {
				populateIndirectCallReturnInfo(op, callee_type->function_signature());
			}
			ir_.addInstruction(IrInstruction(IrOpcode::IndirectCall, std::move(op), callExprNode.called_from()));

			if (callee_type->has_function_signature()) {
				const auto& sig = callee_type->function_signature();
				if (needs_placeholder_return_deduction) {
					for (size_t i = 0; i < sig.parameter_type_indices.size() && i < argument_results.size(); ++i) {
						if (sig.parameter_type_indices[i] == sig.return_type_index) {
							const ExprResult& deduced_result = argument_results[i];
							TypeIndex deduced_type_index = deduced_result.type_index.is_valid()
								? deduced_result.type_index.withCategory(deduced_result.typeEnum())
								: nativeTypeIndex(deduced_result.typeEnum());
							return makeExprResult(
								deduced_type_index,
								deduced_result.size_in_bits,
								IrOperand{ret_var},
								PointerDepth{},
								ValueStorage::ContainsData);
						}
					}
				}
				return buildIndirectCallReturnResult(sig, ret_var);
			}

			return makeExprResult(
				nativeTypeIndex(TypeCategory::Int),
				SizeInBits{32},
				IrOperand{ret_var},
				PointerDepth{},
				ValueStorage::ContainsData);
		}
	}

	// Regular member function call on an expression
	// Get the object's type
	std::string_view object_name;
	const DeclarationNode* object_decl = nullptr;
	TypeSpecifierNode object_type;
	const ExpressionNode* object_expr = nullptr;

	if (immediate_lambda_object_name.has_value() && immediate_lambda_object_type.has_value()) {
		object_name = StringTable::getStringView(*immediate_lambda_object_name);
		object_type = *immediate_lambda_object_type;
	} else {
		// The object must be an ExpressionNode for regular member function calls.
		// Immediate capturing lambdas synthesize a closure object above and do not
		// need the original AST node to be wrapped in an ExpressionNode.
		if (!object_node.is<ExpressionNode>()) {
			throw InternalError("Member function call object must be an ExpressionNode");
			return ExprResult{};
		}

		object_expr = &object_node.as<ExpressionNode>();
	}

	auto normalizeResolvedStructType = [&](TypeSpecifierNode candidate_type) -> std::optional<TypeSpecifierNode> {
		if (!candidate_type.type_index().is_valid()) {
			return std::nullopt;
		}
		const TypeInfo* type_info = tryGetTypeInfo(candidate_type.type_index());
		if (!type_info || !type_info->isStruct()) {
			return std::nullopt;
		}
		candidate_type.set_type_index(type_info->type_index_.withCategory(TypeCategory::Struct));
		candidate_type.set_size_in_bits(type_info->sizeInBits());
		return candidate_type;
	};

	auto resolveStructTypeFromReceiverNode = [&](const ASTNode& receiver_node) -> std::optional<TypeSpecifierNode> {
		if (receiver_node.is<ExpressionNode>()) {
			TypeSpecifierQueryResult receiver_type_query =
				sema_services.getExpressionTypeQuery(receiver_node);
			const bool sema_query_not_yet_analyzed =
				receiver_type_query.state == TypeSpecifierQueryResult::State::NotYetAnalyzed;
			if (sema_normalized_current_function_ && sema_query_not_yet_analyzed) {
				throw InternalError("Normalized member-call receiver type query remained NotYetAnalyzed");
			}

			if (receiver_type_query.state == TypeSpecifierQueryResult::State::Available) {
				if (receiver_type_query.type.has_value()) {
					if (auto resolved_sema_type = normalizeResolvedStructType(*receiver_type_query.type); resolved_sema_type.has_value()) {
						return resolved_sema_type;
					}
					if (sema_normalized_current_function_ &&
						(receiver_type_query.type->type() == TypeCategory::Invalid ||
						 isPlaceholderAutoType(receiver_type_query.type->type()))) {
						throw InternalError("Normalized member-call receiver type was unusable");
					}
				} else if (sema_normalized_current_function_) {
					throw InternalError("Normalized member-call receiver type query was Available without payload");
				}
			} else if (receiver_type_query.state == TypeSpecifierQueryResult::State::AnalyzedAbsent) {
				if (sema_normalized_current_function_) {
					throw InternalError("Normalized member-call receiver type query was AnalyzedAbsent");
				}
			}
		}

		// Sema is authoritative for receiver type queries. Return nullopt when no
		// struct type can be derived so callers can continue their existing
		// arity-based / IR-level resolution paths.
		return std::nullopt;
	};

	if (object_expr && std::holds_alternative<TernaryOperatorNode>(*object_expr)) {
		const TernaryOperatorNode& ternary = std::get<TernaryOperatorNode>(*object_expr);
		if (ternary.condition().is<ExpressionNode>() &&
			ternary.true_expr().is<ExpressionNode>() &&
			ternary.false_expr().is<ExpressionNode>()) {
			static size_t member_call_ternary_counter = 0;
			StringHandle true_label = StringTable::createStringHandle(StringBuilder().append("member_call_true_").append(member_call_ternary_counter));
			StringHandle false_label = StringTable::createStringHandle(StringBuilder().append("member_call_false_").append(member_call_ternary_counter));
			StringHandle end_label = StringTable::createStringHandle(StringBuilder().append("member_call_end_").append(member_call_ternary_counter));
			member_call_ternary_counter++;

			auto cloneCallArguments = [&]() {
				ChunkedVector<ASTNode> args_copy;
				callExprNode.arguments().visit([&](ASTNode argument) {
					args_copy.push_back(argument);
				});
				return args_copy;
			};

			auto makeBranchCall = [&](const ASTNode& receiver_node) {
				CallExprNode branch_call = makeResolvedMemberCallExpr(
					receiver_node,
					member_func_decl,
					cloneCallArguments(),
					callExprNode.called_from());
				copyCallMetadata(branch_call, callExprNode, CallMetadataCopyOptions{});
				return branch_call;
			};

			ExprResult condition_result = visitExpressionNode(ternary.condition().as<ExpressionNode>());
			condition_result = applyConditionBoolConversion(condition_result, ternary.condition(), ternary.get_token());

			CondBranchOp cond_branch;
			cond_branch.label_true = true_label;
			cond_branch.label_false = false_label;
			cond_branch.condition = toTypedValue(condition_result);
			ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, std::move(cond_branch), ternary.get_token()));

			std::optional<ExprResult> merged_result_shape;
			std::optional<TempVar> merged_result_var;
			bool destination_branch_used = false;
			bool destination_branch_mismatch = false;

			auto emitBranchCall = [&](StringHandle label, const ASTNode& receiver_node) {
				ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = label}, ternary.get_token()));

				CallExprNode branch_call = makeBranchCall(receiver_node);
				ExprResult branch_result = generateMemberFunctionCallIr(branch_call, context, sema_call_key, destination);

				if (!merged_result_shape.has_value()) {
					merged_result_shape = branch_result;
				}

				bool branch_used_destination = false;
				if (destination.has_value()) {
					if (destination->isLocalObject()) {
						const auto* direct_local = std::get_if<LocalVarId>(&branch_result.value);
						branch_used_destination = direct_local != nullptr && *direct_local == destination->local_id;
					} else if (const auto* result_temp = std::get_if<TempVar>(&branch_result.value)) {
						branch_used_destination = isTempVarConstructedInReturnSlot(*result_temp);
					}
					if (branch_used_destination) {
						destination_branch_used = true;
					} else {
						destination_branch_mismatch = true;
					}
				}

				if (branch_result.category() != TypeCategory::Void && !branch_used_destination) {
					if (!merged_result_var.has_value()) {
						merged_result_var = var_counter.next();
					}
					SizeInBits merged_size = branch_result.storage == ValueStorage::ContainsAddress
											 ? SizeInBits{POINTER_SIZE_BITS}
											 : branch_result.size_in_bits;

					AssignmentOp assign_op;
					assign_op.result = *merged_result_var;
					assign_op.lhs = makeTypedValue(branch_result.typeEnum(), merged_size, *merged_result_var);
					assign_op.rhs = makeTypedValue(branch_result.typeEnum(), merged_size, toIrValue(branch_result.value));
					assign_op.is_pointer_store = false;
					assign_op.dereference_rhs_references = false;
					ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), ternary.get_token()));
				}

				ir_.addInstruction(IrInstruction(IrOpcode::Branch, BranchOp{.target_label = end_label}, ternary.get_token()));
			};

			emitBranchCall(true_label, ternary.true_expr());
			emitBranchCall(false_label, ternary.false_expr());
			ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = end_label}, ternary.get_token()));

			if (!merged_result_shape.has_value() || merged_result_shape->category() == TypeCategory::Void) {
				return makeExprResult(nativeTypeIndex(TypeCategory::Void), SizeInBits{0}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
			}

			if (destination.has_value() && destination_branch_used && !destination_branch_mismatch) {
				if (destination->isLocalObject()) {
					return makeExprResult(
						merged_result_shape->type_index,
						merged_result_shape->size_in_bits,
						IrOperand{destination->local_id},
						merged_result_shape->pointer_depth,
						merged_result_shape->storage);
				}
				if (!merged_result_var.has_value()) {
					merged_result_var = var_counter.next();
				}
				setTempVarMetadata(*merged_result_var, TempVarMetadata::makeReturnSlotPRValue());
				return makeExprResult(
					merged_result_shape->type_index,
					merged_result_shape->size_in_bits,
					IrOperand{*merged_result_var},
					merged_result_shape->pointer_depth,
					merged_result_shape->storage);
			}

			return makeExprResult(
				merged_result_shape->type_index,
				merged_result_shape->size_in_bits,
				IrOperand{*merged_result_var},
				merged_result_shape->pointer_depth,
				merged_result_shape->storage);
		}
	}

	if (object_expr && std::holds_alternative<IdentifierNode>(*object_expr)) {
		const IdentifierNode& object_ident = std::get<IdentifierNode>(*object_expr);
		const StringHandle object_name_handle = object_ident.nameHandle().isValid()
			? object_ident.nameHandle()
			: StringTable::getOrInternStringHandle(object_ident.name());
		const bool is_explicit_lambda_capture =
			object_ident.binding() == IdentifierBinding::CapturedByValue ||
			object_ident.binding() == IdentifierBinding::CapturedByRef;
		const bool is_implicit_lambda_capture =
			!is_explicit_lambda_capture &&
			current_lambda_context_.isActive() &&
			current_lambda_context_.captures.find(object_name_handle) != current_lambda_context_.captures.end();
		const bool object_is_lambda_capture =
			is_explicit_lambda_capture ||
			is_implicit_lambda_capture;
		if (!object_is_lambda_capture) {
			object_name = object_ident.name();
		} else {
			auto capture_type_it = current_lambda_context_.capture_types.find(object_name_handle);
			if (capture_type_it != current_lambda_context_.capture_types.end()) {
				if (auto resolved_capture_type = normalizeResolvedStructType(capture_type_it->second); resolved_capture_type.has_value()) {
					object_type = *resolved_capture_type;
				} else {
					object_type = capture_type_it->second;
				}
			}
		}

		if (object_name == "this" &&
			current_lambda_context_.isActive() &&
			current_lambda_context_.enclosing_struct_type_index.is_valid() &&
			(current_lambda_context_.has_this_pointer || current_lambda_context_.has_copy_this)) {
			const TypeInfo* captured_this_type = tryGetTypeInfo(current_lambda_context_.enclosing_struct_type_index);
			if (!captured_this_type || !captured_this_type->isStruct()) {
				throw InternalError("Lambda captured-this receiver type was not registered");
			}
			object_type = TypeSpecifierNode(
				captured_this_type->type_index_.withCategory(TypeCategory::Struct),
				captured_this_type->sizeInBits(),
				Token{},
				CVQualifier::None,
				ReferenceQualifier::None);
		} else {
			// Look up the object in both local and global symbol tables
			std::optional<ASTNode> symbol = lookupSymbol(object_name);
			if (symbol.has_value()) {
				// Use helper to get DeclarationNode from either DeclarationNode or VariableDeclarationNode
				object_decl = get_decl_from_symbol(*symbol);
				if (object_decl) {
					object_type = object_decl->type_specifier_node();
					if (!object_type.type_index().is_valid()) {
						StringHandle object_type_name = object_type.token().handle();
						if (object_type_name.isValid()) {
							auto object_type_it = getTypesByNameMap().find(object_type_name);
							if (object_type_it != getTypesByNameMap().end() &&
								object_type_it->second != nullptr) {
								object_type.set_type_index(
									object_type_it->second->type_index_.withCategory(
										object_type_it->second->typeEnum()));
								object_type.set_size_in_bits(
									object_type_it->second->sizeInBits());
							}
						}
					}

					// If the type is 'auto', deduce the actual closure type from lambda initializer
					if (isPlaceholderAutoType(object_type.type())) {
						if (auto deduced = deduceLambdaClosureType(*symbol, object_decl->identifier_token())) {
							object_type = *deduced;
						}
					}
				}
			}
		}
	} else if (object_expr && std::holds_alternative<UnaryOperatorNode>(*object_expr)) {
		// Handle dereference operator (from ptr->member transformation)
		const UnaryOperatorNode& unary_op = std::get<UnaryOperatorNode>(*object_expr);
		if (unary_op.op() == "*") {
			// This is a dereference - get the pointer operand
			const ASTNode& operand_node = unary_op.get_operand();
			if (operand_node.is<ExpressionNode>()) {
				const ExpressionNode& operand_expr = operand_node.as<ExpressionNode>();
				auto resolveDereferenceReceiver = [&](const IdentifierNode& ptr_ident) {
					object_name = ptr_ident.name();
					const std::optional<ASTNode> symbol = lookupSymbol(object_name);
					if (!symbol.has_value()) {
						return;
					}
					const DeclarationNode* ptr_decl = get_decl_from_symbol(*symbol);
					if (!ptr_decl) {
						return;
					}
					object_decl = ptr_decl;
					TypeSpecifierNode ptr_type = ptr_decl->type_specifier_node();
					if (!projectCanonicalPointee(object_type, ptr_type)) {
						// Missing canonical shape: UnmigratedNominal or UnmigratedCallable pointer.
						// The flat peel remains until flat-projection-field-deletion.
						if (ptr_type.pointer_levels().size() > 0) {
							object_type = ptr_type;
							object_type.remove_pointer_level();
						}
					}
				};
				if (std::holds_alternative<IdentifierNode>(operand_expr)) {
					const IdentifierNode& ptr_ident = std::get<IdentifierNode>(operand_expr);
					resolveDereferenceReceiver(ptr_ident);
				}
			}
		}
	} else if (object_expr && CallInfo::tryFrom(*object_expr)) {
		// Handle any call returning a struct (free, member, or unified)
		auto call_info = CallInfo::tryFrom(*object_expr);
		const DeclarationNode& decl = *call_info->declaration;
		{
			TypeSpecifierNode ret_type = decl.type_specifier_node();
			TypeSpecifierQueryResult return_receiver_type_query = sema_services.getExpressionTypeQuery(object_node);
			if (return_receiver_type_query.state == TypeSpecifierQueryResult::State::Available &&
				return_receiver_type_query.type.has_value()) {
				ret_type = *return_receiver_type_query.type;
			}

			const bool sema_query_not_yet_analyzed =
				return_receiver_type_query.state == TypeSpecifierQueryResult::State::NotYetAnalyzed;
			if (sema_normalized_current_function_ && sema_query_not_yet_analyzed) {
				throw InternalError("Normalized call-return receiver type query remained NotYetAnalyzed");
			}

			const bool sema_return_type_unusable =
				return_receiver_type_query.state == TypeSpecifierQueryResult::State::Available &&
				(!return_receiver_type_query.type.has_value() ||
				 return_receiver_type_query.type->type() == TypeCategory::Invalid ||
				 isPlaceholderAutoType(return_receiver_type_query.type->type()));
			const bool sema_missing_normalized_call_return_receiver =
				return_receiver_type_query.state == TypeSpecifierQueryResult::State::AnalyzedAbsent ||
				sema_return_type_unusable;
			if (sema_normalized_current_function_ && sema_missing_normalized_call_return_receiver) {
				if (return_receiver_type_query.state == TypeSpecifierQueryResult::State::AnalyzedAbsent) {
					throw InternalError("Normalized member call-return receiver type query was AnalyzedAbsent");
				}
				throw InternalError("Normalized member call-return receiver type was unusable");
			}
			// No test ever fires the parser-recovery path (non-normalized body with missing/
			// not-yet-analyzed sema type); fall through to type normalization below.
			if (auto resolved_ret_type = normalizeResolvedStructType(ret_type); resolved_ret_type.has_value()) {
				object_type = *resolved_ret_type;
				// object_name remains empty; expression will be evaluated when needed
			} else if (!isPlaceholderAutoType(ret_type.type()) &&
				(isIrStructType(toIrType(ret_type.type())) ||
				ret_type.is_function_pointer() ||
				ret_type.has_function_signature())) {
				object_type = ret_type;
				// object_name remains empty; expression will be evaluated when needed
			}
		}
	} else if (object_expr && std::holds_alternative<ConstructorCallNode>(*object_expr)) {
		// Handle temporary constructed via brace/paren-init (e.g., Counter<int,int,int>{}.size())
		// Set object_type from the constructor's TypeSpecifierNode so the struct-type check below
		// passes and the object_name.empty() path below correctly evaluates the ConstructorCallNode
		// to get an addressable TempVar for the 'this' pointer.
		const ConstructorCallNode& ctor_call = std::get<ConstructorCallNode>(*object_expr);
		const TypeSpecifierNode& ctor_type = ctor_call.type_node();
		if (isIrStructType(toIrType(ctor_type.type()))) {
			object_type = ctor_type;
			// object_name remains empty; expression will be evaluated when needed
		}
	} else if (object_expr && std::holds_alternative<MemberAccessNode>(*object_expr)) {
		// Handle member access for function pointer calls
		// This handles both simple cases like "this->callback" and nested cases like "o.inner.callback"
		// When we see o.inner.callback():
		// - object_expr is o.inner (a MemberAccessNode)
		// - func_name (from function_declaration) is "callback"
		// We need to resolve the type of o.inner to get Inner, then check if callback is a function pointer member

		const MemberAccessNode& member_access = std::get<MemberAccessNode>(*object_expr);
		const FunctionDeclarationNode& check_func_decl = member_func_decl;
		StringHandle func_name_handle = check_func_decl.decl_node().identifier_token().handle();
		bool resolved_member_object_type = false;

		// Try to resolve the type of the object (e.g., o.inner resolves to type Inner)
		const StructTypeInfo* resolved_struct_info = nullptr;
		const StructMember* resolved_member = nullptr;
		if (resolveMemberAccessType(member_access, resolved_struct_info, resolved_member)) {
			if (resolved_member && resolved_member->memberType() == TypeCategory::FunctionPointer) {
				ExprResult func_ptr_result = emitReceiver(object_node);
				std::variant<StringHandle, TempVar, LocalVarId> function_pointer;
				if (std::holds_alternative<TempVar>(func_ptr_result.value)) {
					function_pointer = std::get<TempVar>(func_ptr_result.value);
				} else if (std::holds_alternative<StringHandle>(func_ptr_result.value)) {
					function_pointer = std::get<StringHandle>(func_ptr_result.value);
				} else if (std::holds_alternative<LocalVarId>(func_ptr_result.value)) {
					function_pointer = std::get<LocalVarId>(func_ptr_result.value);
				} else {
					throw InternalError("Function pointer member access did not produce a valid call target");
				}

				TempVar ret_var = var_counter.next();
				std::vector<TypedValue> arguments;
				appendIndirectCallArguments(
					arguments,
					callExprNode,
					resolved_member->function_signature ? &*resolved_member->function_signature : nullptr);

				IndirectCallOp op{
					.result = ret_var,
					.function_pointer = std::move(function_pointer),
					.arguments = std::move(arguments), .result_destination = std::nullopt};
				if (!resolved_member->function_signature) {
					throw InternalError("Function pointer member missing function_signature for indirect call return type");
				}
				populateIndirectCallReturnInfo(op, *resolved_member->function_signature);
				ir_.addInstruction(IrInstruction(IrOpcode::IndirectCall, std::move(op), callExprNode.called_from()));
				return buildIndirectCallReturnResult(*resolved_member->function_signature, ret_var);
			}

			// We resolved the member access - now check if it's a struct type
			if (resolved_member && isIrStructType(toIrType(resolved_member->memberType()))) {
				// Get the struct info for the member's type
				if (const TypeInfo* member_type_info = tryGetTypeInfo(resolved_member->type_index)) {
					const StructTypeInfo* member_struct_info = member_type_info->getStructInfo();
					if (member_struct_info) {
						// Look for the called function name in this struct's members
						for (const auto& member : member_struct_info->members) {
							if (member.getName() == func_name_handle && member.type_index.category() == TypeCategory::FunctionPointer) {
								// Found a function pointer member! Generate indirect call
								TempVar ret_var = var_counter.next();

								// Generate member access chain for o.inner.callback
								// First get o.inner
								ExprResult base_result = emitReceiver(object_node);
								if (!std::holds_alternative<TempVar>(base_result.value)) {
									throw InternalError("Function pointer member base expression did not produce a TempVar");
								}
								TempVar base_temp = std::get<TempVar>(base_result.value);

								// Now access the callback member from that
								TempVar func_ptr_temp = var_counter.next();
								MemberLoadOp member_load;
								member_load.result.value = func_ptr_temp;
								member_load.result.setType(TypeCategory::FunctionPointer);
								member_load.result.ir_type = IrType::FunctionPointer;
								member_load.result.size_in_bits = SizeInBits{static_cast<int>(member.size * 8)};
								member_load.object = base_temp;
								member_load.member_name = func_name_handle;
								member_load.offset = static_cast<int>(member.offset);
								member_load.ref_qualifier = ((member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
								member_load.struct_type_info = member_type_info; // MemberLoadOp expects TypeInfo*
								member_load.is_pointer_to_member = member_access.is_arrow();

								ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(member_load), Token()));

								// Build arguments for the indirect call
								std::vector<TypedValue> arguments;
								appendIndirectCallArguments(
									arguments,
									callExprNode,
									member.function_signature ? &*member.function_signature : nullptr);

								IndirectCallOp op{
									.result = ret_var,
									.function_pointer = func_ptr_temp,
									.arguments = std::move(arguments), .result_destination = std::nullopt};
								if (!member.function_signature) {
									throw InternalError("Function pointer member missing function_signature for indirect call return type");
								}
								populateIndirectCallReturnInfo(op, *member.function_signature);
								ir_.addInstruction(IrInstruction(IrOpcode::IndirectCall, std::move(op), callExprNode.called_from()));
								return buildIndirectCallReturnResult(*member.function_signature, ret_var);
							}
						}

						// Not a function pointer member - set object_type for regular member function lookup
						object_type = TypeSpecifierNode(resolved_member->type_index.withCategory(TypeCategory::Struct),
														resolved_member->size * 8, Token(), CVQualifier::None, ReferenceQualifier::None); // size in bits
						resolved_member_object_type = true;
					}
				}
			}
		}

		(void)resolved_member_object_type;
	} else if (object_expr && std::holds_alternative<TernaryOperatorNode>(*object_expr)) {
		const TernaryOperatorNode& ternary = std::get<TernaryOperatorNode>(*object_expr);
		if (auto true_type = resolveStructTypeFromReceiverNode(ternary.true_expr()); true_type.has_value()) {
			object_type = *true_type;
		} else if (auto false_type = resolveStructTypeFromReceiverNode(ternary.false_expr()); false_type.has_value()) {
			object_type = *false_type;
		}
	}

	if (object_expr && !object_type.type_index().is_valid()) {
		if (auto deduced_object_type = resolveStructTypeFromReceiverNode(object_node); deduced_object_type.has_value()) {
			object_type = *deduced_object_type;
		}
	}

	// For immediate lambda invocation, object_decl can be nullptr
	// In that case, we still need object_type to be set correctly

	std::string_view current_struct_name_sv;
	std::string_view base_template_name;
	if (current_struct_name_.isValid()) {
		current_struct_name_sv = StringTable::getStringView(current_struct_name_);
		base_template_name = extractBaseTemplateName(current_struct_name_sv);
	}

	auto isSameClassAsCurrentInstantiation = [&](std::string_view candidate_name) {
		if (candidate_name.empty() || current_struct_name_sv.empty()) {
			return false;
		}

		if (candidate_name == current_struct_name_sv) {
			return true;
		}

		if (base_template_name.empty()) {
			return false;
		}

		if (candidate_name == base_template_name) {
			return true;
		}

		size_t sep_pos = base_template_name.rfind("::");
		return sep_pos != std::string_view::npos &&
			   candidate_name == base_template_name.substr(sep_pos + 2);
	};

	// Injected-class-name inside an instantiated member body can leave the object
	// expression typed as the template pattern (e.g. `Box`) instead of the current
	// instantiation (e.g. `Box$hash`). Remap same-class member-call receivers to
	// the active instantiated owner so later overload/mangling picks the concrete
	// member definition instead of emitting stale `Box::member` references.
	if (object_type.type_index().is_valid() &&
		member_func_decl.is_member_function() &&
		isSameClassAsCurrentInstantiation(member_func_decl.parent_struct_name())) {
		if (const TypeInfo* object_type_info = tryGetTypeInfo(object_type.type_index())) {
			if (object_type_info->isStruct() &&
				isSameClassAsCurrentInstantiation(StringTable::getStringView(object_type_info->name()))) {
				auto current_struct_it = getTypesByNameMap().find(current_struct_name_);
				if (current_struct_it != getTypesByNameMap().end() &&
					current_struct_it->second->isStruct()) {
					const TypeInfo* current_struct_type_info = current_struct_it->second;
					object_type.set_type_index(current_struct_type_info->type_index_.withCategory(TypeCategory::Struct));
					object_type.set_size_in_bits(current_struct_type_info->sizeInBits());
				}
			}
		}
	}

	// Special case: handle namespace-qualified function calls that were incorrectly
	// parsed as member function calls.  Namespace-qualified callable objects such as
	// `std::ranges::swap(...)` are valid struct receivers and must keep the member
	// call path so the implicit object argument is emitted.
	if (object_expr &&
		std::holds_alternative<QualifiedIdentifierNode>(*object_expr) &&
		!isIrStructType(toIrType(object_type.type()))) {
		// This is a namespace-qualified function call, not a member function call
		// Treat it as a regular function call instead
		return convertMemberCallToFunctionCall(callExprNode, context, sema_call_key);
	}

	// Verify this is a struct type BEFORE checking other cases
	// If object_type is not a struct, this might be a misparsed namespace-qualified function call
	// Note: Template instantiations may be registered as Type::UserDefined but carry full struct info
	if (!isIrStructType(toIrType(object_type.type()))) {
		// The object is not a struct - this might be a namespace identifier or other non-struct type
		// Treat this as a regular function call instead of a member function call
		return convertMemberCallToFunctionCall(callExprNode, context, sema_call_key);
	}

	// Get the function declaration directly from the node (no need to look it up)
	const FunctionDeclarationNode& func_decl = member_func_decl;
	const DeclarationNode& func_decl_node = func_decl.decl_node();

	// consteval enforcement: every call to a consteval function is an immediate invocation
	// and must be a constant expression (C++20 [dcl.consteval]).  Try compile-time evaluation
	// first; only throw if the call genuinely cannot be constant-evaluated.
	//
	// Strategy: first try the member-call path, which correctly resolves 'this'
	// member bindings when the object is constexpr.  If that fails (e.g., non-constexpr
	// object), fall back to a synthetic receiverless call expression, which works
	// for consteval members that don't access 'this' state.
	if (func_decl.is_consteval()) {
		std::string_view func_name_sv = func_decl_node.identifier_token().value();
		extern SymbolTable gSymbolTable;
		ConstExpr::EvaluationContext ctx = makeEvalContext(symbol_table);
		ctx.global_symbols = global_symbol_table_ ? global_symbol_table_ : &gSymbolTable;
		// Step 1: Try evaluation via the member-function path (handles constexpr objects
		// with 'this' access correctly).
		auto member_eval_node = ASTNode::emplace_node<ExpressionNode>(callExprNode);
		auto eval_result = ConstExpr::Evaluator::evaluate(member_eval_node, ctx);
		if (!eval_result.success()) {
			// Step 2: Fall back to a synthetic receiverless call expression (no object-constexpr
			// requirement).  Works for consteval members that don't read 'this' state
			// (e.g., `Calc c; c.triple(14)` where triple doesn't use any member).
			// Preserve the first error so that if the fallback also fails we report
			// the more specific member-path diagnostic (not a "can't see member
			// variables" error from the fallback).
			auto first_error = eval_result;
			ChunkedVector<ASTNode> args_copy;
			callExprNode.arguments().visit([&](ASTNode arg) {
				args_copy.push_back(arg);
			});
			CallExprNode synth_call = makeDirectCallExpr(func_decl_node, std::move(args_copy), callExprNode.called_from());
			auto eval_call_node = ASTNode::emplace_node<ExpressionNode>(std::move(synth_call));
			eval_result = ConstExpr::Evaluator::evaluate(eval_call_node, ctx);
			if (!eval_result.success()) {
				eval_result = first_error;
			}
		}
		if (!eval_result.success()) {
			const std::string message =
				"call to consteval function '" + std::string(func_name_sv) +
				"' cannot be used in a non-constant context: " + eval_result.error_message;
			throw makeStructuredCompileError(
				context_->diagnostics(),
				DiagnosticId::ImmediateInvocationNotConstant,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(callExprNode.called_from()),
				message,
				{});
		}
		// Materialize the constant result — reuse the same scalar/struct helpers as the direct path.
		const TypeSpecifierNode& ret_spec =
			func_decl_node.type_specifier_node();
		const TypeCategory ret_type = ret_spec.type();
		const int ret_bits_raw = static_cast<int>(ret_spec.size_in_bits());
		const SizeInBits ret_size{
			ret_bits_raw != 0
				? ret_bits_raw
				: (ret_type == TypeCategory::Void
					   ? 0
					   : requireConcreteAliasResolvedTypeSizeBits(ret_spec, "consteval member call return size"))};

		if (ret_type == TypeCategory::Float) {
			float fval = static_cast<float>(eval_result.as_double());
			uint32_t fbits;
			std::memcpy(&fbits, &fval, sizeof(float));
			return makeExprResult(nativeTypeIndex(ret_type), SizeInBits{32}, IrOperand{static_cast<unsigned long long>(fbits)}, PointerDepth{}, ValueStorage::ContainsData);
		}
		if (ret_type == TypeCategory::Double || ret_type == TypeCategory::LongDouble) {
			double dval = eval_result.as_double();
			unsigned long long dbits;
			std::memcpy(&dbits, &dval, sizeof(double));
			return makeExprResult(nativeTypeIndex(ret_type), SizeInBits{64}, IrOperand{dbits}, PointerDepth{}, ValueStorage::ContainsData);
		}
		if (!eval_result.object_member_bindings.empty()) {
			auto agg = materializeConstevalAggregateResult(
				eval_result, ret_spec, ret_type, ret_size,
				callExprNode.called_from());
			if (agg.category() != TypeCategory::Void)
				return agg;
		}
		return makeExprResult(nativeTypeIndex(ret_type), ret_size, IrOperand{evalResultScalarToRaw(eval_result)}, PointerDepth{}, ValueStorage::ContainsData);
	}

	auto getParamDecl = [](const ASTNode& param_node) -> const DeclarationNode* {
		if (param_node.is<DeclarationNode>()) {
			return &param_node.as<DeclarationNode>();
		}
		if (param_node.is<VariableDeclarationNode>()) {
			return &param_node.as<VariableDeclarationNode>().declaration();
		}
		return nullptr;
	};
	auto sameTypeSpec = [&](const TypeSpecifierNode& lhs, const TypeSpecifierNode& rhs) {
		if (lhs.runtime_pointer_depth() != rhs.runtime_pointer_depth() ||
			lhs.reference_qualifier() != rhs.reference_qualifier() ||
			lhs.cv_qualifier() != rhs.cv_qualifier()) {
			return false;
		}
		if (lhs.type() == rhs.type() && lhs.type_index() == rhs.type_index()) {
			return true;
		}
		return sema_.isLogicallySameStructType(lhs.type_index(), rhs.type_index());
	};
	auto matchesSelectedMemberDecl = [&](const FunctionDeclarationNode& candidate) {
		if (&candidate == &func_decl || &candidate.decl_node() == &func_decl_node) {
			return true;
		}
		if (candidate.decl_node().identifier_token().value() != func_decl_node.identifier_token().value()) {
			return false;
		}
		// Receiver cv is part of the member function type; matching parameters alone
		// would let a const-method body call rematch onto a non-const overload.
		if (candidate.is_const_member_function() != func_decl.is_const_member_function() ||
			candidate.is_volatile_member_function() != func_decl.is_volatile_member_function() ||
			candidate.function_reference_qualifier() != func_decl.function_reference_qualifier()) {
			return false;
		}
		if (candidate.has_mangled_name() && func_decl.has_mangled_name()) {
			return candidate.mangled_name() == func_decl.mangled_name();
		}
		const auto& lhs_params = candidate.parameter_nodes();
		const auto& rhs_params = func_decl.parameter_nodes();
		if (lhs_params.size() != rhs_params.size()) {
			return false;
		}
		for (size_t i = 0; i < lhs_params.size(); ++i) {
			const DeclarationNode* lhs_decl = getParamDecl(lhs_params[i]);
			const DeclarationNode* rhs_decl = getParamDecl(rhs_params[i]);
			if (!lhs_decl || !rhs_decl) {
				return false;
			}
			if (lhs_decl->is_parameter_pack() != rhs_decl->is_parameter_pack()) {
				return false;
			}
			if (!sameTypeSpec(lhs_decl->type_specifier_node(), rhs_decl->type_specifier_node())) {
				return false;
			}
		}
		return true;
	};
	const size_t explicit_arg_count = callExprNode.arguments().size();
	auto isViableMemberOverload = [&](const FunctionDeclarationNode& candidate) {
		if (candidate.is_const_member_function() != func_decl.is_const_member_function() ||
			candidate.is_volatile_member_function() != func_decl.is_volatile_member_function() ||
			candidate.function_reference_qualifier() != func_decl.function_reference_qualifier()) {
			return false;
		}
		const auto& params = candidate.parameter_nodes();
		if (explicit_arg_count > params.size()) {
			if (params.empty()) {
				return false;
			}
			const DeclarationNode* last_param = getParamDecl(params.back());
			return last_param && last_param->is_parameter_pack();
		}
		for (size_t i = explicit_arg_count; i < params.size(); ++i) {
			const DeclarationNode* param_decl = getParamDecl(params[i]);
			if (!param_decl) {
				return false;
			}
			if (param_decl->is_parameter_pack()) {
				return true;
			}
			if (!param_decl->has_default_value()) {
				return false;
			}
		}
		return true;
	};

	// Check if this is a virtual function call
	// Look up the struct type to check if the function is virtual
	bool is_virtual_call = false;
	int vtable_index = -1;

	const StructMemberFunction* called_member_func = nullptr;
	const StructTypeInfo* struct_info = nullptr;

	if (const TypeInfo* type_info = tryGetTypeInfo(object_type.type_index())) {
		struct_info = type_info->getStructInfo();
	}
	if (struct_info == nullptr && !member_func_decl.parent_struct_name().empty()) {
		StringHandle owner_handle =
			StringTable::getOrInternStringHandle(member_func_decl.parent_struct_name());
		auto owner_it = getTypesByNameMap().find(owner_handle);
		if (owner_it != getTypesByNameMap().end() && owner_it->second != nullptr) {
			struct_info = owner_it->second->getStructInfo();
		}
	}
	if (struct_info == nullptr && callExprNode.has_qualified_name()) {
		std::string_view qualified_name = callExprNode.qualified_name();
		if (size_t scope_pos = qualified_name.rfind("::");
			scope_pos != std::string_view::npos) {
			StringHandle owner_handle = StringTable::getOrInternStringHandle(
				qualified_name.substr(0, scope_pos));
			auto owner_it = getTypesByNameMap().find(owner_handle);
			if (owner_it != getTypesByNameMap().end() && owner_it->second != nullptr) {
				struct_info = owner_it->second->getStructInfo();
			}
		}
	}

	if (struct_info != nullptr) {
		if (struct_info) {
			// Find the member function in the struct
			StringHandle func_name_handle = func_decl_node.identifier_token().handle();
			for (const auto& member_func : struct_info->member_functions) {
				if (member_func.getName() == func_name_handle &&
					member_func.function_decl.is<FunctionDeclarationNode>() &&
					matchesSelectedMemberDecl(member_func.function_decl.as<FunctionDeclarationNode>())) {
					called_member_func = &member_func;
					if (member_func.is_virtual) {
						is_virtual_call = true;
						vtable_index = member_func.vtable_index;
					}
					break;
				}
			}
			if (!called_member_func &&
				!has_sema_resolved_member_target) {
				for (const auto& member_func : struct_info->member_functions) {
					if (member_func.getName() == func_name_handle &&
						member_func.function_decl.is<FunctionDeclarationNode>() &&
						isViableMemberOverload(member_func.function_decl.as<FunctionDeclarationNode>())) {
						called_member_func = &member_func;
						if (member_func.is_virtual) {
							is_virtual_call = true;
							vtable_index = member_func.vtable_index;
						}
						break;
					}
				}
			}

			// If not found in the current class, search base classes
			const StructTypeInfo* declaring_struct = struct_info;
			if (!called_member_func && !struct_info->base_classes.empty()) {
				auto searchBaseClasses = [&](auto&& self, const StructTypeInfo* current_struct) -> void {
					for (const auto& base_spec : current_struct->base_classes) {
						if (const TypeInfo* base_type_info = tryGetTypeInfo(base_spec.type_index)) {
							if (base_type_info->isStruct()) {
								const StructTypeInfo* base_struct_info = base_type_info->getStructInfo();
								if (base_struct_info) {
									// Check member functions in base class
									for (const auto& member_func : base_struct_info->member_functions) {
										if (member_func.getName() == func_name_handle &&
											member_func.function_decl.is<FunctionDeclarationNode>() &&
											matchesSelectedMemberDecl(member_func.function_decl.as<FunctionDeclarationNode>())) {
											called_member_func = &member_func;
											declaring_struct = base_struct_info; // Update to use base class name
											if (member_func.is_virtual) {
												is_virtual_call = true;
												vtable_index = member_func.vtable_index;
											}
											return; // Stop searching once found
										}
									}
									if (!has_sema_resolved_member_target) {
										for (const auto& member_func : base_struct_info->member_functions) {
											if (member_func.getName() == func_name_handle &&
												member_func.function_decl.is<FunctionDeclarationNode>() &&
												isViableMemberOverload(member_func.function_decl.as<FunctionDeclarationNode>())) {
												called_member_func = &member_func;
												declaring_struct = base_struct_info;
												if (member_func.is_virtual) {
													is_virtual_call = true;
													vtable_index = member_func.vtable_index;
												}
												return;
											}
										}
									}
									// Recursively search base classes of this base class
									if (!called_member_func) {
										self(self, base_struct_info);
									}
								}
							}
						}
					}
				};
				searchBaseClasses(searchBaseClasses, struct_info);
			}

			// Phase 5 Slice K invariant: sema's end-of-normalization drain has
			// already materialized every reachable instantiation's members by
			// the time we reach codegen.

			const FunctionDeclarationNode* resolved_member_func = &func_decl;
			if (called_member_func &&
				called_member_func->function_decl.is<FunctionDeclarationNode>()) {
				resolved_member_func = &called_member_func->function_decl.as<FunctionDeclarationNode>();
			}
			if (resolved_member_func && resolved_member_func->is_static()) {
				if (object_expr) {
					const bool trivial_receiver =
						std::holds_alternative<IdentifierNode>(*object_expr) ||
						std::holds_alternative<QualifiedIdentifierNode>(*object_expr);
					if (!trivial_receiver) {
						emitReceiver(object_node);
					}
				}
				CallExprNode direct_static_call = makeResolvedCallExpr(
					*resolved_member_func,
					copyCallArguments(callExprNode.arguments()),
					callExprNode.called_from());
				CallMetadataCopyOptions copy_options;
				copy_options.copy_mangled_name = false;
				copyCallMetadata(direct_static_call, callExprNode, copy_options);
				return generateFunctionCallIr(direct_static_call, context, sema_call_key);
			}

			// Use declaring_struct instead of struct_info for mangled name generation
			// This ensures we use the correct class name where the function is declared
			struct_info = declaring_struct;

			// If not found as member function, check if it's a function pointer data member
			// Use findMemberRecursive to also search base classes for inherited function pointer members
			if (!called_member_func) {
				auto fp_member = struct_info->findMemberRecursive(func_name_handle);
				if (fp_member.has_value() && fp_member->memberType() == TypeCategory::FunctionPointer) {
					const auto& member = *fp_member;
					// This is a call through a function pointer member!
					// Generate an indirect call instead of a member function call

					TempVar ret_var = var_counter.next();
					// Get the function pointer member
					// We need to generate member access to get the pointer value
					TempVar func_ptr_temp = var_counter.next();

					// Generate member access IR to load the function pointer
					MemberLoadOp member_load;
					member_load.result.value = func_ptr_temp;
					member_load.result.setType(member.type_index.category());
					member_load.result.size_in_bits = SizeInBits{static_cast<int>(member.size * 8)}; // Convert bytes to bits

					// Add object operand
					if (object_name.empty()) {
						// Object is not a named variable - evaluate the expression to get a TempVar
						ExprResult obj_result = emitReceiver(object_node);
						if (!std::holds_alternative<TempVar>(obj_result.value)) {
							throw InternalError("Function pointer member call: expression did not produce a TempVar");
						}
						member_load.object = std::get<TempVar>(obj_result.value);
					} else {
						member_load.object = toVariableBase(resolvedVariableKey(object_name));
					}

					member_load.member_name = func_name_handle; // Member name
					member_load.offset = static_cast<int>(member.offset); // Member offset
					member_load.ref_qualifier = ((member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
					member_load.struct_type_info = nullptr; // Not used downstream; consistent with all other MemberLoadOp sites
					member_load.is_pointer_to_member = object_decl &&
													   (object_decl->type_specifier_node().runtime_pointer_depth() > 0 ||
														object_decl->type_specifier_node().is_reference() ||
														object_decl->type_specifier_node().is_rvalue_reference());

					ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(member_load), Token()));

					// Now add the indirect call with the function pointer temp var
					irOperands.emplace_back(func_ptr_temp);

					// Add arguments
					std::vector<TypedValue> arguments;
					appendIndirectCallArguments(
						arguments,
						callExprNode,
						member.function_signature ? &*member.function_signature : nullptr);

					IndirectCallOp op{
						.result = ret_var,
						.function_pointer = func_ptr_temp,
						.arguments = std::move(arguments), .result_destination = std::nullopt};
					if (!member.function_signature) {
						throw InternalError("Function pointer member missing function_signature for indirect call return type");
					}
					populateIndirectCallReturnInfo(op, *member.function_signature);
					const TypeSpecifierNode return_type = buildFunctionSignatureReturnType(*member.function_signature);
					bool uses_local_destination = false;
					if (op.use_return_slot && destination.has_value() && resultDestinationMatchesType(*destination, return_type)) {
						if (destination->isLocalObject()) {
							op.result_destination = destination->local_id;
							direct_destination = destination->local_id;
							uses_local_destination = true;
						} else {
							op.result_to_hidden_return_slot = true;
							hidden_return_destination = true;
						}
					}
					ir_.addInstruction(IrInstruction(IrOpcode::IndirectCall, std::move(op), callExprNode.called_from()));
					if (uses_local_destination) {
						return makeExprResult(return_type.type_index(), SizeInBits{return_type.size_in_bits()},
							IrOperand{destination->local_id}, PointerDepth{}, ValueStorage::ContainsData);
					}
					ExprResult result = buildIndirectCallReturnResult(*member.function_signature, ret_var);
					if (hidden_return_destination) {
						setTempVarMetadata(ret_var, TempVarMetadata::makeReturnSlotPRValue());
					}
					return result;
				}
			}
		}
	}

	TempVar ret_var = var_counter.next();
	// Member-call lowering needs the instantiated generic-lambda return type both
	// while building the CallOp payload and later when shaping the final ExprResult.
	std::optional<TypeSpecifierNode> resolved_generic_return_type;

	// Compute effective return type early to ensure VirtualCallOp/CallOp creation and ABI metadata
	// use the same resolved type that buildCallReturnResult will eventually use.
	std::optional<TypeSpecifierNode> expression_return_type = getCallExpressionReturnType(ASTNode(&callExprNode));
	auto resolve_member_call_return_type = [&](TypeSpecifierNode return_type) {
		if (struct_info != nullptr && struct_info->own_type_index_.has_value()) {
			resolveSelfReferentialType(return_type, *struct_info->own_type_index_);
		}
		return return_type;
	};

	if (is_virtual_call && vtable_index >= 0) {
		// Generate virtual function call using VirtualCallOp
		VirtualCallOp vcall_op;
		// Get return type from the actual member function (if found) instead of the placeholder declaration
		// The placeholder may not have correct pointer depth information for the return type
		const TypeSpecifierNode& declared_return_type = (called_member_func && called_member_func->function_decl.is<FunctionDeclarationNode>())
									  ? called_member_func->function_decl.as<FunctionDeclarationNode>().decl_node().type_specifier_node()
									  : func_decl_node.type_specifier_node();
		const TypeSpecifierNode& selected_return_type =
			expression_return_type.has_value() && shouldPreferExpressionReturnType(*expression_return_type, declared_return_type)
				? *expression_return_type
				: declared_return_type;
		const TypeSpecifierNode return_type =
			resolve_member_call_return_type(selected_return_type);
		if (needsHiddenReturnParam(return_type, context_->isLLP64())) {
				// The aggregate is returned through a hidden slot pointer in argument
				// position zero on both ABIs; 'this' shifts to position one.
			vcall_op.return_slot = ret_var;
			if (destination.has_value() && resultDestinationMatchesType(*destination, return_type)) {
				if (destination->isLocalObject()) {
					vcall_op.result_destination = destination->local_id;
					direct_destination = destination->local_id;
				} else {
					vcall_op.result_to_hidden_return_slot = true;
					hidden_return_destination = true;
				}
			}
		}
		vcall_op.result.setType(return_type.category());
		vcall_op.result.ir_type = toIrType(return_type.type());
		// For pointer return types, use 64 bits (pointer size), otherwise use the type's size
		// Also handle reference return types as pointers (64 bits)
		FLASH_LOG(Codegen, Debug, "VirtualCall return_type: ptr_depth=", return_type.runtime_pointer_depth(),
				  " is_ptr=", return_type.is_pointer(),
				  " is_ref=", return_type.is_reference(),
				  " is_rref=", return_type.is_rvalue_reference(),
				  " size_bits=", return_type.size_in_bits());
		if (return_type.runtime_pointer_depth() > 0 || return_type.is_reference() || return_type.is_rvalue_reference()) {
			vcall_op.result.size_in_bits = SizeInBits{64};
		} else {
			vcall_op.result.size_in_bits = SizeInBits{return_type.size_in_bits()};
		}
		populateReferenceReturnInfo(vcall_op, return_type);
		FLASH_LOG(Codegen, Debug, "VirtualCall result.size_in_bits=", vcall_op.result.size_in_bits);
		vcall_op.result.value = ret_var;
		vcall_op.object_type_index = object_type.type_index();
		vcall_op.object_size = static_cast<int>(object_type.size_in_bits());
		bool qualified_object_receiver = false;
		if (object_name.empty()) {
			// Object is an expression result. A temporary resolves to a TempVar;
			// a namespace-scope or static object resolves to its global name.
			ExprResult obj_result = emitReceiver(object_node);
			if (const auto* temp_var = std::get_if<TempVar>(&obj_result.value)) {
				vcall_op.object = *temp_var;
			} else if (const auto* global_name = std::get_if<StringHandle>(&obj_result.value)) {
				vcall_op.object = *global_name;
				qualified_object_receiver = true;
			} else if (const auto* local_id = std::get_if<LocalVarId>(&obj_result.value)) {
				vcall_op.object = *local_id;
			} else {
				throw InternalError("Virtual call on expression: did not produce a variable or TempVar");
			}
		} else {
			vcall_op.object = toVariableBase(resolvedVariableKey(object_name));
		}
		vcall_op.vtable_index = vtable_index;
		// Set is_pointer_access based on whether the object is accessed through a pointer (ptr->method)
		// or through a reference (ref.method()). References are implemented as pointers internally,
		// so they need the same treatment as pointer access for virtual dispatch.
		// A namespace-scope object named directly is an object lvalue even though the
		// semantic receiver query reports a reference type; use its address.
		vcall_op.is_pointer_access = qualified_object_receiver
			? object_type.runtime_pointer_depth() > 0
			: ((object_type.runtime_pointer_depth() > 0) || object_type.is_reference() || object_type.is_rvalue_reference());

		// Generate IR for function arguments through the same semantic conversion
		// path as direct and non-virtual calls. Virtual dispatch changes only the
		// call target; it does not change C++ argument conversion rules.
		const FunctionDeclarationNode* actual_func_decl = &func_decl;
		if (called_member_func &&
			called_member_func->function_decl.is<FunctionDeclarationNode>()) {
			actual_func_decl = &called_member_func->function_decl.as<FunctionDeclarationNode>();
		}
		vcall_op.control_flow_flags = functionCallFlowFlags(*actual_func_decl);
		size_t arg_index = 0;
		callExprNode.arguments().visit([&](ASTNode argument) {
			const CallParamView param_view = resolveCallParamView(
				actual_func_decl->parameter_nodes(),
				arg_index,
				nullptr,
				nullptr);
			const TypeSpecifierNode* param_type = param_view.type();
			const CallArgReferenceBindingInfo* sema_ref_binding = param_type
				? sema_.getCallRefBinding(sema_call_key, arg_index)
				: nullptr;
			const CVReferenceQualifier param_ref_qualifier = param_view.ref_qualifier;
			const bool array_reference_from_pointer = param_type && callArgumentBindsArrayReferenceFromPointer(argument, *param_type, sema_ref_binding);
			const ExpressionContext arg_context = !array_reference_from_pointer && param_ref_qualifier != CVReferenceQualifier::None &&
				(!sema_ref_binding || !sema_ref_binding->is_valid() || sema_ref_binding->binds_directly()) ? ExpressionContext::LValueAddress : ExpressionContext::Load;
			ExprResult argument_result = visitExpressionNode(argument.as<ExpressionNode>(), arg_context);

			if (array_reference_from_pointer) {
				vcall_op.arguments.push_back(buildArrayReferencePointerCallArgument(argument_result, *param_type, callExprNode.called_from()));
				arg_index++;
				return;
			}

			if (param_type) {
				if (auto sema_bound_arg = tryBuildSemaBoundCallArgument(argument_result, argument, *param_type, sema_ref_binding, callExprNode.called_from())) {
					vcall_op.arguments.push_back(std::move(*sema_bound_arg));
					arg_index++;
					return;
				}
				if (param_ref_qualifier != CVReferenceQualifier::None) {
					TypedValue reference_arg = buildReferenceCallArgumentFromResult(
						argument_result,
						callExprNode.called_from(),
						true);
					applyCallParameterBindingMetadata(reference_arg, *param_type);
					vcall_op.arguments.push_back(std::move(reference_arg));
				} else {
					vcall_op.arguments.push_back(buildOrdinaryCallArgument(
						argument,
						param_type,
						argument_result,
						callExprNode.called_from()));
				}
			} else {
				vcall_op.arguments.push_back(toTypedValue(argument_result));
			}
			arg_index++;
		});

		// Add the virtual call instruction
		ir_.addInstruction(IrInstruction(IrOpcode::VirtualCall, std::move(vcall_op), callExprNode.called_from()));
	} else {
		// Generate regular (non-virtual) member function call using CallOp typed payload

		// Vector to hold deduced parameter types (populated for generic lambdas)
		std::vector<TypeSpecifierNode> param_types;

		std::string_view func_name = func_decl_node.identifier_token().value();
		const FunctionDeclarationNode* selected_function = &func_decl;
		if (called_member_func && called_member_func->function_decl.is<FunctionDeclarationNode>()) {
			selected_function = &called_member_func->function_decl.as<FunctionDeclarationNode>();
		}
		// Canonical template names already include the selected primary and concrete owner.
		StringHandle function_name = selected_function->has_canonical_template_instantiation_name() ?
			StringTable::getOrInternStringHandle(selected_function->mangled_name()) : StringHandle{};

		// Check if this is a member function - use struct_info to determine
		if (struct_info && !function_name.isValid()) {
			StringHandle struct_name = struct_info->getName();
			// Per C++20 [basic.link]: a member function's mangled symbol uses the *declaring*
			// class, not the *receiver* class.  member_func_decl.parent_struct_name() is set
			// by the instantiator to the correct declaring owner (e.g. "Base" for inherited
			// templates, "Box$hash" for instantiated templates).  Prefer it over the receiver
			// type extracted from callExprNode.qualified_name(), but only when it is not a
			// template pattern placeholder (which contains "$pattern") - those are not real
			// symbols and must not be used for mangling.
			auto is_pattern_name = [](std::string_view name) {
				return name.find("$pattern"sv) != std::string_view::npos;
			};
			if (!member_func_decl.parent_struct_name().empty() &&
				!is_pattern_name(member_func_decl.parent_struct_name())) {
				struct_name = StringTable::getOrInternStringHandle(
					member_func_decl.parent_struct_name());
				// Sync struct_info to the declaring class so resolveOwnerManglingInfoForMangling
				// picks it up correctly (it prefers struct_info over the fallback name).
				auto decl_type_it = getTypesByNameMap().find(struct_name);
				if (decl_type_it != getTypesByNameMap().end() && decl_type_it->second != nullptr) {
					if (const StructTypeInfo* decl_struct = decl_type_it->second->getStructInfo()) {
						struct_info = decl_struct;
					}
				}
			} else if (callExprNode.has_qualified_name()) {
				std::string_view qualified_name = callExprNode.qualified_name();
				if (size_t scope_pos = qualified_name.rfind("::");
					scope_pos != std::string_view::npos) {
					struct_name = StringTable::getOrInternStringHandle(
						qualified_name.substr(0, scope_pos));
				}
			}

			// For nested classes, we need the fully qualified name from TypeInfo
			auto type_it = getTypesByNameMap().find(struct_name);
			if (type_it != getTypesByNameMap().end()) {
				struct_name = type_it->second->name();
			}

			// [temp.inst] When called from within a template instantiation body, a
			// member call on an object of the same template class must resolve to the
			// current instantiation rather than the pattern.  E.g. inside Box<int>,
			// `other.method()` should call Box$hash::method, not Box::method.
			if (!current_struct_name_sv.empty() &&
				!base_template_name.empty() &&
				StringTable::getStringView(struct_name) == base_template_name) {
				struct_name = current_struct_name_;
				auto inst_it = getTypesByNameMap().find(current_struct_name_);
				if (inst_it != getTypesByNameMap().end() && inst_it->second != nullptr) {
					if (const StructTypeInfo* inst_struct = inst_it->second->getStructInfo()) {
						struct_info = inst_struct;
					}
				}
			}
			{
				// Mangle the concrete declaration selected before lowering. Prefer the
				// declaration from struct_info when it has substituted template types.
				const FunctionDeclarationNode* func_for_mangling = selected_function;

				// Get return type and parameter types from the function declaration.
				// Generic lambda calls can refine this below once sema has normalized
				// the instantiated lambda body with concrete argument types.
				const TypeSpecifierNode* mangling_return_type = &func_for_mangling->decl_node().type_specifier_node();
				LambdaInfo* matched_lambda_info = nullptr;
				for (auto& lambda_info : collected_lambdas_) {
					if (lambda_info.closure_type_name == struct_name) {
						matched_lambda_info = &lambda_info;
						break;
					}
				}

				// Check if this is a generic lambda call (lambda with auto parameters).
				// Do not infer from the lambda name alone: non-generic closures also use
				// the __lambda_N spelling and must keep their declared parameter types.
				bool has_auto_parameter = false;
				bool has_own_template_parameter = matched_lambda_info && !matched_lambda_info->own_template_param_names.empty();
				for (const auto& param_node : func_for_mangling->parameter_nodes()) {
					if (!param_node.is<DeclarationNode>()) {
						continue;
					}
					if (isPlaceholderAutoType(param_node.as<DeclarationNode>().type_specifier_node().type())) {
						has_auto_parameter = true;
						break;
					}
				}
				bool is_generic_lambda =
					StringTable::getStringView(struct_name).substr(0, 9) == "__lambda_"sv &&
					(has_auto_parameter || has_own_template_parameter);
				if (is_generic_lambda) {
					// For generic lambdas, we need to deduce auto parameter types from arguments
					// Collect argument types first
					std::vector<TypeSpecifierNode> arg_types;
					auto currentClosureType = [&](const Token& token) -> std::optional<TypeSpecifierNode> {
						if (!current_lambda_context_.isActive()) {
							return std::nullopt;
						}
						auto closure_type_it = getTypesByNameMap().find(current_lambda_context_.closure_type);
						if (closure_type_it == getTypesByNameMap().end()) {
							return std::nullopt;
						}
						const TypeInfo* closure_type = closure_type_it->second;
						const int closure_size = closure_type->getStructInfo()
												 ? closure_type->getStructInfo()->sizeInBits().value
												 : 64;
						TypeSpecifierNode type_node(
							closure_type->type_index_.withCategory(TypeCategory::Struct),
							closure_size,
							token,
							CVQualifier::None,
							ReferenceQualifier::None);
						type_node.set_reference_qualifier(ReferenceQualifier::RValueReference);
						return type_node;
					};
					auto resolveGenericLambdaArgumentType = [&](ASTNode argument) -> std::optional<TypeSpecifierNode> {
						if (!argument.is<ExpressionNode>()) {
							return std::nullopt;
						}
						// Generic-lambda forwarding deduction consumes the source value
						// category as a reference qualifier. Use sema's published category
						// rather than decoding a parser-facing marker from the query type.
						if (std::optional<TypeSpecifierNode> sema_arg_type =
								sema_.parserSemanticServices().getForwardingDeductionType(argument);
							sema_arg_type.has_value() && !isPlaceholderAutoType(sema_arg_type->type())) {
							return sema_arg_type;
						}
						if (sema_normalized_current_function_ &&
							sema_.parserSemanticServices().getExpressionTypeQuery(argument).state ==
								TypeSpecifierQueryResult::State::NotYetAnalyzed) {
							throw InternalError("Normalized generic lambda argument type query remained NotYetAnalyzed");
						}

						const ExpressionNode& arg_expr = argument.as<ExpressionNode>();
						if (std::holds_alternative<IdentifierNode>(arg_expr)) {
							const auto& identifier = std::get<IdentifierNode>(arg_expr);
							const std::optional<ASTNode> symbol = symbol_table.lookup(identifier.name());
							if (!symbol.has_value()) {
								return std::nullopt;
							}
							const DeclarationNode* decl = get_decl_from_symbol(*symbol);
							if (!decl) {
								return std::nullopt;
							}
							TypeSpecifierNode type_node = decl->type_specifier_node();
							if (isPlaceholderAutoType(type_node.type())) {
								if (auto deduced = deduceLambdaClosureType(*symbol, decl->identifier_token())) {
									type_node = *deduced;
								} else if (type_node.is_rvalue_reference() && identifier.name() == object_name) {
									// Narrow recursive-lambda self support: only the argument
									// that re-passes `object_name`, the callable receiver currently
									// being invoked, may use the current closure. Other unresolved
									// generic callable parameters must be normalized by sema instead
									// of guessed as int/current self.
									if (auto self_type = currentClosureType(decl->identifier_token())) {
										type_node = *self_type;
									}
								}
							}
							if (isPlaceholderAutoType(type_node.type())) {
								return std::nullopt;
							}
							return type_node;
						}
						if (std::holds_alternative<BoolLiteralNode>(arg_expr)) {
							return TypeSpecifierNode(TypeCategory::Bool, TypeQualifier::None, 8, Token{}, CVQualifier::None);
						}
						if (const auto* literal = std::get_if<NumericLiteralNode>(&arg_expr)) {
							return TypeSpecifierNode(
								literal->type(),
								TypeQualifier::None,
								static_cast<unsigned char>(literal->sizeInBits()),
								Token{},
								CVQualifier::None);
						}
						return std::nullopt;
					};
					size_t generic_lambda_arg_index = 0;
					callExprNode.arguments().visit([&](ASTNode argument) {
						if (auto arg_type = resolveGenericLambdaArgumentType(argument)) {
							arg_types.push_back(*arg_type);
							++generic_lambda_arg_index;
							return;
						}
						throw InternalError(
							std::string("Unable to deduce generic lambda argument type at index ") +
							std::to_string(generic_lambda_arg_index) +
							" during member-call lowering");
					});
					auto applyGenericLambdaPlaceholderDeduction =
						[](const TypeSpecifierNode& placeholder_type, TypeSpecifierNode argument_type) {
							if (!isPlaceholderAutoType(placeholder_type.type())) {
								return argument_type;
							}
							if (placeholder_type.reference_qualifier() == ReferenceQualifier::None) {
								return finalizePlaceholderTypeDeduction(placeholder_type.type(), argument_type);
							}
							if (placeholder_type.reference_qualifier() == ReferenceQualifier::LValueReference) {
								argument_type.set_reference_qualifier(ReferenceQualifier::LValueReference);
								return argument_type;
							}
							if (argument_type.reference_qualifier() == ReferenceQualifier::LValueReference) {
								return argument_type;
							}
							argument_type.set_reference_qualifier(ReferenceQualifier::RValueReference);
							return argument_type;
						};

					// Now build param_types with deduced types for auto parameters
					size_t arg_idx = 0;
					std::vector<std::pair<size_t, TypeSpecifierNode>> deduced_param_types;
					for (const auto& param_node : func_for_mangling->parameter_nodes()) {
						if (param_node.is<DeclarationNode>()) {
							const auto& param_decl = param_node.as<DeclarationNode>();
							const auto& param_type = param_decl.type_specifier_node();
							const bool is_lambda_own_template_param =
								matched_lambda_info &&
								std::any_of(
									matched_lambda_info->own_template_param_names.begin(),
									matched_lambda_info->own_template_param_names.end(),
									[&](StringHandle template_param_name) {
										return StringTable::getStringView(template_param_name) == param_type.token().value();
									});

							if ((isPlaceholderAutoType(param_type.type()) || is_lambda_own_template_param) &&
								arg_idx < arg_types.size()) {
								// Deduce the instantiated parameter type from the argument.
								// Forwarding references keep lvalue arguments as lvalue
								// references; plain auto strips top-level cv/ref.
								TypeSpecifierNode deduced_type = isPlaceholderAutoType(param_type.type())
									? applyGenericLambdaPlaceholderDeduction(param_type, arg_types[arg_idx])
									: arg_types[arg_idx];
								if (is_lambda_own_template_param) {
									deduced_type.set_reference_qualifier(param_type.reference_qualifier());
								}
								param_types.push_back(deduced_type);
								deduced_param_types.push_back({arg_idx, deduced_type});
							} else {
								param_types.push_back(param_type);
							}
						}
						arg_idx++;
					}

					if (matched_lambda_info) {
						// Materialize (or reuse) the call operator specialization for
						// this argument list instead of rewriting the shared lambda
						// declaration with the most recent call's deduced types.
						LambdaInfo* specialization_base = matched_lambda_info;
						for (auto& lambda_info : collected_lambdas_) {
							if (lambda_info.closure_type_name == struct_name && lambda_info.deduced_auto_types.empty()) {
								specialization_base = &lambda_info;
								break;
							}
						}
						LambdaInfo& specialized_lambda_info =
							materializeLambdaCallInstantiation(*specialization_base, deduced_param_types);
						sema_.normalizeInstantiatedLambdaBody(specialized_lambda_info);
						if (!isPlaceholderAutoType(specialized_lambda_info.return_type_index.category())) {
							resolved_generic_return_type.emplace(
								specialized_lambda_info.return_type_index.withCategory(specialized_lambda_info.returnType()),
								specialized_lambda_info.return_size,
								specialized_lambda_info.lambda_token,
								CVQualifier::None,
								specialized_lambda_info.return_ref_qualifier);
							mangling_return_type = &*resolved_generic_return_type;
						}
					}
				} else {
					// Non-lambda: use parameter types directly from declaration
					for (const auto& param_node : func_for_mangling->parameter_nodes()) {
						if (param_node.is<DeclarationNode>()) {
							const auto& param_decl = param_node.as<DeclarationNode>();
							const auto& param_type = param_decl.type_specifier_node();
							param_types.push_back(param_type);
						}
					}
				}

				// Resolve the owner from the declaring struct when available. Member-function
				// declaration nodes can lose their original namespace_handle during cloning or
				// materialization, but the resolved owner type remains authoritative.
				auto struct_name_view = StringTable::getStringView(struct_name);
				const OwnerManglingInfo owner_info =
					resolveOwnerManglingInfoForMangling(
						struct_info,
						struct_name_view,
						func_for_mangling->namespace_handle());
				TypeSpecifierNode resolved_mangling_return_type =
					*mangling_return_type;
				if (struct_info->own_type_index_.has_value()) {
					resolveSelfReferentialType(
						resolved_mangling_return_type,
						*struct_info->own_type_index_);
					for (TypeSpecifierNode& param_type : param_types) {
						resolveSelfReferentialType(
							param_type,
							*struct_info->own_type_index_);
					}
				}

				if (const auto assignment = NameMangling::tryGenerateMsvcAssignmentName(*func_for_mangling); !assignment.empty()) {
					function_name = assignment;
				} else {
					function_name = NameMangling::generateMangledName(func_name, resolved_mangling_return_type, param_types,
						func_for_mangling->is_variadic(), owner_info.owner_name_for_mangling, owner_info.owner_namespace_handle,
						func_for_mangling->linkage(), func_for_mangling->is_const_member_function(), func_for_mangling->is_static(),
						func_for_mangling->function_reference_qualifier());
				}
			}
		} else if (!function_name.isValid()) {
			// No struct context: treat as an unqualified call (e.g. free function
			// forwarded through this code path, or unresolved member without owner info).
			function_name = StringTable::getOrInternStringHandle(func_name);
		}

		// Create CallOp structure
		// Get return type information from the actual member function declaration
		// Use called_member_func if available (has the substituted template types)
		// Otherwise fall back to func_decl or func_decl_node
		const TypeSpecifierNode* declared_return_type_ptr = nullptr;
		if (resolved_generic_return_type.has_value()) {
			declared_return_type_ptr = &*resolved_generic_return_type;
		} else if (called_member_func && called_member_func->function_decl.is<FunctionDeclarationNode>()) {
			declared_return_type_ptr = &called_member_func->function_decl.as<FunctionDeclarationNode>().decl_node().type_specifier_node();
		} else {
			declared_return_type_ptr = &func_decl_node.type_specifier_node();
		}
		const TypeSpecifierNode& declared_return_type = *declared_return_type_ptr;
		const TypeSpecifierNode& selected_return_type =
			expression_return_type.has_value() && shouldPreferExpressionReturnType(*expression_return_type, declared_return_type)
				? *expression_return_type
				: declared_return_type;
		TypeSpecifierNode return_type =
			resolve_member_call_return_type(selected_return_type);
		CallOp call_op = createCallOp(ret_var, function_name, return_type, true, false);

		// Get the actual function declaration to check if it's variadic
		const FunctionDeclarationNode* actual_func_decl_for_variadic = &func_decl;
		if (called_member_func &&
			called_member_func->function_decl.is<FunctionDeclarationNode>()) {
			actual_func_decl_for_variadic = &called_member_func->function_decl.as<FunctionDeclarationNode>();
		}
		call_op.applyFunctionControlFlow(*actual_func_decl_for_variadic);
		call_op.is_variadic = actual_func_decl_for_variadic->is_variadic();

		// Detect if calling a member function that returns struct by value (needs hidden return parameter for RVO)
		bool returns_struct_by_value = returnsStructByValue(return_type);
		bool needs_hidden_return_param = needsHiddenReturnParam(return_type, context_->isLLP64());

		FLASH_LOG_FORMAT(Codegen, Debug,
						 "Member function call check: returns_struct={}, size={}, threshold={}, needs_hidden={}",
						 returns_struct_by_value, return_type.size_in_bits(), getStructReturnThreshold(context_->isLLP64()), needs_hidden_return_param);

		if (needs_hidden_return_param) {
			call_op.return_slot = ret_var; // The result temp var serves as the return slot
			if (destination.has_value() && resultDestinationMatchesType(*destination, return_type)) {
				if (destination->isLocalObject()) {
					call_op.result_destination = destination->local_id;
					direct_destination = destination->local_id;
				} else {
					call_op.result_to_hidden_return_slot = true;
					hidden_return_destination = true;
				}
			}

			FLASH_LOG_FORMAT(Codegen, Debug,
							 "Member function call {} returns struct by value (size={} bits) - using return slot (temp_{})",
							 StringTable::getStringView(function_name), return_type.size_in_bits(), ret_var.var_number);
		} else if (returns_struct_by_value) {
			// Small struct return - no return slot needed
			FLASH_LOG_FORMAT(Codegen, Debug,
							 "Member function call {} returns small struct by value (size={} bits) - will return in RAX",
							 StringTable::getStringView(function_name), return_type.size_in_bits());
		}

		// Add the object as the first argument (this pointer)
		// The 'this' pointer is always 64 bits (pointer size on x64), regardless of struct size
		// This is critical for empty structs (size 0) which still need a valid address
		IrValue this_arg_value;
		bool this_arg_is_pointer_value = false;
		ValueStorage this_arg_storage = ValueStorage::ContainsData;
		bool object_is_pointer_like = object_type.runtime_pointer_depth() > 0 || object_type.is_reference() || object_type.is_rvalue_reference();
		const UnaryOperatorNode* dereferenced_receiver = object_expr ? std::get_if<UnaryOperatorNode>(object_expr) : nullptr;
		bool object_is_lambda_captured_this = false;
		bool object_is_lambda_capture = false;
		bool object_is_lambda_capture_by_reference = false;
		if (object_expr && std::holds_alternative<IdentifierNode>(*object_expr)) {
			const IdentifierNode& object_ident = std::get<IdentifierNode>(*object_expr);
			const StringHandle object_name_handle = object_ident.nameHandle().isValid()
				? object_ident.nameHandle()
				: StringTable::getOrInternStringHandle(object_ident.name());
			object_is_lambda_captured_this =
				object_ident.name() == "this" &&
				current_lambda_context_.isActive() &&
				current_lambda_context_.enclosing_struct_type_index.is_valid() &&
				(current_lambda_context_.has_this_pointer || current_lambda_context_.has_copy_this);
			const bool is_explicit_lambda_capture =
				object_ident.binding() == IdentifierBinding::CapturedByValue ||
				object_ident.binding() == IdentifierBinding::CapturedByRef;
			const bool is_implicit_lambda_capture =
				!is_explicit_lambda_capture &&
				current_lambda_context_.isActive() &&
				current_lambda_context_.captures.find(object_name_handle) != current_lambda_context_.captures.end();
			object_is_lambda_capture =
				!object_is_lambda_captured_this &&
				(is_explicit_lambda_capture || is_implicit_lambda_capture);
			if (object_is_lambda_capture) {
				object_is_lambda_capture_by_reference =
					object_ident.binding() == IdentifierBinding::CapturedByRef;
				if (!object_is_lambda_capture_by_reference && is_implicit_lambda_capture) {
					auto capture_kind_it = current_lambda_context_.capture_kinds.find(object_name_handle);
					object_is_lambda_capture_by_reference =
						capture_kind_it != current_lambda_context_.capture_kinds.end() &&
						capture_kind_it->second == LambdaCaptureNode::CaptureKind::ByReference;
				}
			}
		}
		if (object_is_lambda_captured_this) {
			if (current_lambda_context_.has_copy_this) {
				const StructTypeInfo* closure_struct = getCurrentClosureStruct();
				const StructMember* copy_this_member = closure_struct ? closure_struct->findMember("__copy_this") : nullptr;
				if (!copy_this_member) {
					throw InternalError("Lambda [*this] member-call receiver missing __copy_this member");
				}
				TempVar this_addr = var_counter.next();
				AddressOfMemberOp addr_op;
				addr_op.result = this_addr;
				addr_op.base_object = StringTable::getOrInternStringHandle("this"sv);
				addr_op.member_offset = static_cast<int>(copy_this_member->offset);
				addr_op.member_type_index = current_lambda_context_.enclosing_struct_type_index.withCategory(TypeCategory::Struct);
				addr_op.member_size_in_bits = static_cast<int>(copy_this_member->size * 8);
				ir_.addInstruction(IrInstruction(IrOpcode::AddressOfMember, std::move(addr_op), callExprNode.called_from()));
				this_arg_value = IrValue(this_addr);
				this_arg_is_pointer_value = true;
				this_arg_storage = ValueStorage::ContainsAddress;
			} else {
				std::optional<TempVar> this_ptr = emitLoadThisPointer(callExprNode.called_from());
				if (!this_ptr.has_value()) {
					throw InternalError("Lambda [this] member-call receiver could not load captured object pointer");
				}
				this_arg_value = IrValue(*this_ptr);
				this_arg_is_pointer_value = true;
				this_arg_storage = ValueStorage::ContainsAddress;
			}
		} else if (object_is_lambda_capture && object_expr &&
				   std::holds_alternative<IdentifierNode>(*object_expr)) {
			const IdentifierNode& object_ident = std::get<IdentifierNode>(*object_expr);
			const StringHandle object_name_handle = object_ident.nameHandle().isValid()
				? object_ident.nameHandle()
				: StringTable::getOrInternStringHandle(object_ident.name());
			auto closure_type_it = getTypesByNameMap().find(current_lambda_context_.closure_type);
			if (closure_type_it == getTypesByNameMap().end() || !closure_type_it->second->isStruct()) {
				throw InternalError("Lambda capture receiver missing closure type info");
			}
			const auto capture_result = FlashCpp::gLazyMemberResolver.resolve(
				closure_type_it->second->type_index_,
				object_name_handle);
			if (!capture_result || capture_result.member == nullptr) {
				throw InternalError("Lambda capture receiver missing closure member");
			}

			if (object_is_lambda_capture_by_reference) {
				TempVar capture_ptr_temp = var_counter.next();
				MemberLoadOp member_load;
				member_load.result.value = capture_ptr_temp;
				member_load.result.setType(capture_result.member->type_index.category());
				member_load.result.size_in_bits = SizeInBits{64};
				member_load.object = StringTable::getOrInternStringHandle("this"sv);
				member_load.member_name = capture_result.member->getName();
				member_load.offset = static_cast<int>(capture_result.adjusted_offset);
				member_load.ref_qualifier = capture_result.member->is_rvalue_reference()
					? CVReferenceQualifier::RValueReference
					: capture_result.member->is_reference()
						? CVReferenceQualifier::LValueReference
						: CVReferenceQualifier::None;
				member_load.struct_type_info = nullptr;
				ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(member_load), callExprNode.called_from()));
				this_arg_value = IrValue(capture_ptr_temp);
				this_arg_is_pointer_value = true;
				this_arg_storage = ValueStorage::ContainsAddress;
			} else {
				TempVar capture_addr_temp = var_counter.next();
				AddressOfMemberOp addr_op;
				addr_op.result = capture_addr_temp;
				addr_op.base_object = StringTable::getOrInternStringHandle("this"sv);
				addr_op.member_offset = static_cast<int>(capture_result.adjusted_offset);
				addr_op.member_type_index = object_type.type_index();
				addr_op.member_size_in_bits = static_cast<int>(object_type.size_in_bits());
				ir_.addInstruction(IrInstruction(IrOpcode::AddressOfMember, std::move(addr_op), callExprNode.called_from()));
				this_arg_value = IrValue(capture_addr_temp);
				this_arg_is_pointer_value = true;
				this_arg_storage = ValueStorage::ContainsAddress;
			}
		} else if (dereferenced_receiver && dereferenced_receiver->op() == "*" && !sema_.getResolvedUnaryDereferenceOperator(dereferenced_receiver)) {
			// A dereference names the pointee, not the frame slot holding its pointer.
			const ExprResult receiver = visitExpressionNode(*object_expr, ExpressionContext::LValueAddress);
			if (receiver.storage != ValueStorage::ContainsAddress) {
				throw InternalError("Dereferenced member-call receiver did not produce an object address");
			}
			this_arg_value = toIrValue(receiver.value);
			this_arg_is_pointer_value = true;
			this_arg_storage = ValueStorage::ContainsAddress;
		} else if (object_name.empty()) {
			// Object is an expression result. A temporary resolves to a TempVar;
			// a namespace-scope or static object resolves to its global name.
			ExprResult obj_result = emitReceiver(object_node);
			if (const auto* global_name = std::get_if<StringHandle>(&obj_result.value)) {
				// The backend takes the global's address for the implicit object.
				this_arg_value = IrValue(*global_name);
				this_arg_is_pointer_value = true;
				this_arg_storage = ValueStorage::ContainsAddress;
			} else if (const auto* local_id = std::get_if<LocalVarId>(&obj_result.value)) {
				this_arg_value = IrValue(*local_id);
				this_arg_is_pointer_value = true;
				this_arg_storage = ValueStorage::ContainsAddress;
			} else if (const auto* temp_ptr = std::get_if<TempVar>(&obj_result.value)) {
				TempVar obj_temp = *temp_ptr;

				if (object_is_pointer_like) {
					// Temporary is already a pointer/reference - pass through directly
					this_arg_value = IrValue(obj_temp);
					this_arg_is_pointer_value = obj_result.pointer_depth.is_pointer() &&
						obj_result.storage == ValueStorage::ContainsData;
					if (this_arg_is_pointer_value) {
						this_arg_storage = ValueStorage::ContainsAddress;
					}
				} else {
					// Temporary is a value - take its address
					TempVar this_addr = var_counter.next();
					AddressOfOp addr_op;
					addr_op.result = this_addr;
					addr_op.operand.setType(object_type.category());
					addr_op.operand.ir_type = toIrType(object_type.type());
					addr_op.operand.size_in_bits = SizeInBits{object_type.size_in_bits()};
					addr_op.operand.pointer_depth = PointerDepth{static_cast<int>(object_type.runtime_pointer_depth())};
					addr_op.operand.value = obj_temp;
					ir_.addInstruction(IrInstruction(IrOpcode::AddressOf, std::move(addr_op), callExprNode.called_from()));
					this_arg_value = IrValue(this_addr);
					this_arg_is_pointer_value = true;
					this_arg_storage = ValueStorage::ContainsAddress;
				}
			} else {
				throw InternalError("Member function call on expression: did not produce a variable or TempVar");
			}
		} else if (object_is_pointer_like) {
			bool requires_loaded_pointer_value = false;
			if (object_expr) {
				if (const auto* object_ident = std::get_if<IdentifierNode>(object_expr)) {
					requires_loaded_pointer_value =
						object_ident->binding() == IdentifierBinding::Global ||
						object_ident->binding() == IdentifierBinding::StaticLocal ||
						object_ident->binding() == IdentifierBinding::StaticMember;
				} else if (std::holds_alternative<QualifiedIdentifierNode>(*object_expr)) {
					requires_loaded_pointer_value = true;
				}
			}

			if (requires_loaded_pointer_value) {
				// Global/static pointer receivers need an explicit load of the pointer value so
				// the call receives the pointee address as `this` instead of the storage slot
				// holding the pointer.
				ExprResult obj_result = emitReceiver(object_node);
				this_arg_value = toIrValue(obj_result.value);
				this_arg_is_pointer_value =
					obj_result.pointer_depth.is_pointer() &&
					obj_result.storage == ValueStorage::ContainsData;
				if (this_arg_is_pointer_value) {
					this_arg_storage = ValueStorage::ContainsAddress;
				}
			} else {
				// Local pointer/reference objects already lower correctly when passed
				// through directly. The receiver is named by its declaration's frame,
				// so a shadowing local does not call through the outer object.
				this_arg_value = toIrValue(resolvedVariableKey(object_name));
				this_arg_is_pointer_value = true;
			}
		} else {
			// For object values, take the address so member functions receive a pointer to the object
			TempVar this_addr = var_counter.next();
			AddressOfOp addr_op;
			addr_op.result = this_addr;
			addr_op.operand.setType(object_type.category());
			addr_op.operand.ir_type = toIrType(object_type.type());
			addr_op.operand.size_in_bits = SizeInBits{object_type.size_in_bits()};
			addr_op.operand.pointer_depth = PointerDepth{static_cast<int>(object_type.runtime_pointer_depth())};
			addr_op.operand.value = toIrValue(resolvedVariableKey(object_name));
			ir_.addInstruction(IrInstruction(IrOpcode::AddressOf, std::move(addr_op), callExprNode.called_from()));
			this_arg_value = IrValue(this_addr);
			this_arg_is_pointer_value = true;
			this_arg_storage = ValueStorage::ContainsAddress;
		}
		// 'this' is always passed as a pointer in the ABI, never as a by-value aggregate.
		if (!object_type.type_index().is_valid()) {
			throw InternalError("Member function 'this' argument requires canonical class type identity");
		}
		TypeIndex call_owner_type_index = receiver_owner_type_index;
		if (!call_owner_type_index.is_valid() && struct_info != nullptr) {
			call_owner_type_index = struct_info->own_type_index_.value_or(TypeIndex{});
		}
		const bool needs_owner_adjustment = call_owner_type_index.is_valid() && call_owner_type_index != object_type.type_index();
		DerivedBaseConversionInfo owner_conversion;
		bool owner_is_adjustable = false;
		if (needs_owner_adjustment) {
			owner_conversion = classifyDerivedBaseConversion(object_type.type_index(), call_owner_type_index);
			owner_is_adjustable = owner_conversion.kind == DerivedBaseConversionKind::UniquePublicNonVirtual ||
				owner_conversion.kind == DerivedBaseConversionKind::PublicVirtual;
		}
		if (owner_is_adjustable) {
			if ((object_type.is_reference() || object_type.is_rvalue_reference()) &&
				(std::holds_alternative<LocalVarId>(this_arg_value) || std::holds_alternative<StringHandle>(this_arg_value))) {
				this_arg_value = emitAddressOf(TypeCategory::Struct, object_type.size_in_bits(), this_arg_value, callExprNode.called_from());
			}
			const std::optional<int64_t> published_owner_offset = tryFindPublishedDerivedBaseOffset(requireFrontendContext().canonicalTypes(),
				object_type.type_index(), call_owner_type_index);
			if (!published_owner_offset.has_value()) {
				throw InternalError("Finalized derived-to-base member call is missing its published offset");
			}
			const IrOperand pointer_value = std::visit([](const auto& value) -> IrOperand { return value; }, this_arg_value);
			ExprResult pointer = makeExprResult(object_type.type_index().withCategory(TypeCategory::Struct), SizeInBits{POINTER_SIZE_BITS},
				pointer_value, PointerDepth{1}, ValueStorage::ContainsData);
			if (object_is_pointer_like) {
				pointer = adjustDerivedToBasePointer(pointer, object_type.type_index().withCategory(TypeCategory::Struct),
					call_owner_type_index.withCategory(TypeCategory::Struct), PointerDepth{1}, callExprNode.called_from());
			} else if (*published_owner_offset != 0) {
				// A complete object value uses its own finalized static base
				// offset; some implicit template specializations do not publish a
				// hidden virtual-base table for the runtime path.
				BinaryOp add_offset;
				add_offset.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{POINTER_SIZE_BITS}, toIrValue(pointer.value));
				add_offset.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{POINTER_SIZE_BITS},
					static_cast<unsigned long long>(*published_owner_offset));
				add_offset.result = var_counter.next();
				const TempVar adjusted_pointer = std::get<TempVar>(add_offset.result);
				ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(add_offset), callExprNode.called_from()));
				pointer = makeExprResult(object_type.type_index().withCategory(TypeCategory::Struct), SizeInBits{POINTER_SIZE_BITS},
					IrOperand{adjusted_pointer}, PointerDepth{1}, ValueStorage::ContainsData);
			}
			this_arg_value = toIrValue(pointer.value);
			this_arg_is_pointer_value = true;
			this_arg_storage = ValueStorage::ContainsAddress;
		}
		TypedValue this_arg = makeMemberThisCallArgument(
			object_type.type_index().withCategory(object_type.type()),
			this_arg_value);
		// Preserve producer intent: AddressOf / loaded pointer temps are
		// ContainsAddress; local pointer/ref names may still need frame LEA/MOV
		// via the StringHandle address path when storage stays ContainsData.
		if (this_arg_is_pointer_value && this_arg_storage == ValueStorage::ContainsAddress) {
			this_arg.storage = ValueStorage::ContainsAddress;
		} else if (!this_arg_is_pointer_value) {
			this_arg.storage = ValueStorage::ContainsData;
		}
		call_op.args.push_back(std::move(this_arg));

		// Generate IR for function arguments and add to CallOp
		size_t arg_index = 0;

		// Prefer the function declaration embedded in the call expression.
		// For member function templates, this is the instantiated declaration and
		// carries any substituted default arguments from the outer class template
		// bindings. struct_info may still point at the original uninstantiated
		// template declaration.
		const FunctionDeclarationNode* actual_func_decl = &func_decl;
		if (called_member_func &&
			called_member_func->function_decl.is<FunctionDeclarationNode>()) {
			actual_func_decl = &called_member_func->function_decl.as<FunctionDeclarationNode>();
		}
		// A function-pointer or member-pointer target defined in class is inline;
		// this indirect call is its ODR-use.
		requestInlineFunctionEmission(*actual_func_decl);

		callExprNode.arguments().visit([&](ASTNode argument) {
			CallParamView param_view = resolveCallParamView(
				actual_func_decl->parameter_nodes(),
				arg_index,
				&param_types,
				nullptr);
			const TypeSpecifierNode* param_type = param_view.type();
			const CallArgReferenceBindingInfo* sema_ref_binding = nullptr;
			if (param_type) {
				sema_ref_binding = sema_.getCallRefBinding(
					sema_call_key,
					arg_index);
			}
			const CVReferenceQualifier param_ref_qualifier = param_view.ref_qualifier;
			const bool array_reference_from_pointer = param_type && callArgumentBindsArrayReferenceFromPointer(argument, *param_type, sema_ref_binding);

			// Evaluate the argument expression once when sema ref-binding is active so that
			// the result can be reused in the fallback path without double evaluation.
			std::optional<ExprResult> sema_evaluated_arg;
			if (param_type && array_reference_from_pointer) {
				ExprResult pointer_value = visitExpressionNode(argument.as<ExpressionNode>(), ExpressionContext::Load);
				call_op.args.push_back(buildArrayReferencePointerCallArgument(pointer_value, *param_type, callExprNode.called_from()));
				arg_index++;
				return;
			}
			if (param_type && sema_ref_binding && sema_ref_binding->is_valid()) {
				ExpressionContext arg_context = sema_ref_binding->binds_directly() ? ExpressionContext::LValueAddress : ExpressionContext::Load;
				sema_evaluated_arg = visitExpressionNode(argument.as<ExpressionNode>(), arg_context);
				if (auto sema_bound_arg = tryBuildSemaBoundCallArgument(*sema_evaluated_arg, argument, *param_type, sema_ref_binding, callExprNode.called_from())) {
					call_op.args.push_back(std::move(*sema_bound_arg));
					arg_index++;
					return;
				}
			}

			// For variables (identifiers), handle specially to avoid unnecessary dereferences
			// when passing reference arguments to reference parameters
			if (std::holds_alternative<IdentifierNode>(argument.as<ExpressionNode>())) {
				const auto& identifier = std::get<IdentifierNode>(argument.as<ExpressionNode>());
				StringHandle identifier_name = identifier.nameHandle();
				const std::optional<ASTNode> symbol = lookupSymbol(identifier_name);

				// Check if this is a function being passed as a function pointer argument
				if (symbol.has_value() && symbol->is<FunctionDeclarationNode>()) {
					// Function being passed as function pointer — emit a FunctionAddress
					// instruction to load the global function's address into a TempVar,
					// then pass the TempVar.  Passing the raw StringHandle directly would
					// make the codegen look the name up in the local variables map (where
					// it is not present), causing a code-generation error.
					const auto& fp_func_decl = symbol->as<FunctionDeclarationNode>();
					requestInlineFunctionEmission(fp_func_decl);
					std::string_view fp_mangled = generateMangledNameForCall(fp_func_decl, StringHandle{}, {});
					TempVar func_addr_var = var_counter.next();
					FunctionAddressOp fa_op;
					fa_op.result.setType(TypeCategory::FunctionPointer);
					fa_op.result.ir_type = IrType::FunctionPointer;
					fa_op.result.size_in_bits = SizeInBits{64};
					fa_op.result.value = func_addr_var;
					fa_op.function_name = identifier_name;
					fa_op.mangled_name = StringTable::getOrInternStringHandle(fp_mangled);
					ir_.addInstruction(IrInstruction(IrOpcode::FunctionAddress, std::move(fa_op), callExprNode.called_from()));
					call_op.args.push_back(makeTypedValue(TypeCategory::FunctionPointer, SizeInBits{64}, IrValue(func_addr_var)));
				} else if (symbol.has_value()) {
					const DeclarationNode* decl_node = get_decl_from_symbol(*symbol);
					if (canUseDirectIdentifierCallArgument(decl_node, param_ref_qualifier, sema_ref_binding)) {
						call_op.args.push_back(buildDirectIdentifierCallArgument(
							*decl_node,
							variableKeyForSymbol(*symbol, identifier_name),
							param_ref_qualifier,
							argument,
							callExprNode.called_from()));
					} else {
						call_op.args.push_back(buildOrdinaryCallArgument(argument, param_type, sema_evaluated_arg, callExprNode.called_from()));
					}
				} else {
					call_op.args.push_back(buildOrdinaryCallArgument(argument, param_type, sema_evaluated_arg, callExprNode.called_from()));
				}
			} else {
				// Not an identifier - reuse the already-evaluated result when sema
				// ref-binding ran but returned nullopt to avoid double expression evaluation.
				ExprResult argument_result = sema_evaluated_arg
												 ? *sema_evaluated_arg
												 : visitExpressionNode(
													   argument.as<ExpressionNode>(),
													   param_ref_qualifier != CVReferenceQualifier::None
														   ? ExpressionContext::LValueAddress
														   : ExpressionContext::Load);

				// Check if parameter expects a reference and argument is a literal
				if (param_ref_qualifier != CVReferenceQualifier::None) {
					// Parameter expects a reference, but argument is not an identifier
					// We need to materialize the value into a temporary and pass its address
					call_op.args.push_back(buildReferenceCallArgumentFromResult(
						argument_result,
						callExprNode.called_from(),
						true));
				} else {
					// Parameter doesn't expect a reference - pass through as-is
					call_op.args.push_back(buildOrdinaryCallArgument(argument, param_type, argument_result, callExprNode.called_from()));
				}
			}

			arg_index++;
		});

		// Fill in default arguments for parameters that weren't explicitly provided
		if (actual_func_decl) {
			fillInDefaultArguments(call_op, actual_func_decl->parameter_nodes(), arg_index);
		}

		// Add the function call instruction with typed payload
		ir_.addInstruction(IrInstruction(IrOpcode::FunctionCall, std::move(call_op), callExprNode.called_from()));
	}

	// Build the final ExprResult from the best available return type metadata.
	// The effective return type was already computed earlier and used consistently
	// for both VirtualCallOp/CallOp creation and ABI metadata.
	const TypeSpecifierNode& declared_return_type =
		resolved_generic_return_type.has_value()
			? *resolved_generic_return_type
			: (called_member_func && called_member_func->function_decl.is<FunctionDeclarationNode>())
					  ? called_member_func->function_decl.as<FunctionDeclarationNode>().decl_node().type_specifier_node()
					  : func_decl_node.type_specifier_node();
	const TypeSpecifierNode& selected_return_type =
		expression_return_type.has_value() && shouldPreferExpressionReturnType(*expression_return_type, declared_return_type)
			? *expression_return_type
			: declared_return_type;
	const TypeSpecifierNode return_type =
		resolve_member_call_return_type(selected_return_type);
	if (direct_destination.has_value()) {
		return makeExprResult(return_type.type_index(), SizeInBits{return_type.size_in_bits()},
			IrOperand{*direct_destination}, PointerDepth{}, ValueStorage::ContainsData);
	}
	if (hidden_return_destination) {
		setTempVarMetadata(ret_var, TempVarMetadata::makeReturnSlotPRValue());
	}
	return buildCallReturnResult(return_type, ret_var, context, callExprNode.called_from());
}

// Helper function to route a misparsed member-call syntax through ordinary free-call lowering.
ExprResult AstToIr::convertMemberCallToFunctionCall(const CallExprNode& callExprNode,
													 ExpressionContext context,
													 const void* sema_call_key) {
	return generateFunctionCallIr(callExprNode, context, sema_call_key);
}
