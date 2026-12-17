#include "Parser.h"
#include "IrGenerator.h"
#include "CallNodeHelpers.h"
#include "SemanticAnalysis.h"
#include "AstTraversal.h"
#include "TypeSizeQuery.h"
#include "OverloadResolution.h"

namespace {
// Returns true when `call` is eligible for a constexpr folding attempt:
//   - the callee is a resolved constexpr or consteval function, OR
//   - the call is indirect (through a function pointer / constexpr lambda variable).
// This mirrors the predicate used by isSideEffectFreeConstexprCandidateNode below.
bool isConstexprFoldableCall(const CallExprNode& call) {
	const FunctionDeclarationNode* func_decl = getParserStoredDirectCallTarget(call);
	if (func_decl && (func_decl->is_constexpr() || func_decl->is_consteval()))
		return true;
	return call.call_kind() == CalleeKind::IndirectCall;
}

// Returns true if the expression tree rooted at `node` contains no side-effecting
// constructs that would prevent constant folding.  Uses AstTraversal::visitASTUntil
// to walk every sub-node; the predicate fires (returns true) when a disqualifying
// node is found, so the overall result is inverted.
//
// Disqualifying patterns:
//   - BinaryOperatorNode with comma or any assignment-like operator
//   - UnaryOperatorNode with ++ or --
//   - CallExprNode whose callee is neither constexpr/consteval nor an indirect call
bool isSideEffectFreeConstexprCandidateNode(const ASTNode& node) {
	return !AstTraversal::visitASTUntil(node, [](const ASTNode& current) -> bool {
		if (current.is<BinaryOperatorNode>()) {
			const std::string_view op = current.as<BinaryOperatorNode>().op();
			return op == "," || tok::isAssignmentOp(op);
		}
		if (current.is<UnaryOperatorNode>()) {
			const std::string_view op = current.as<UnaryOperatorNode>().op();
			return op == "++" || op == "--";
		}
		if (current.is<CallExprNode>())
			return !isConstexprFoldableCall(current.as<CallExprNode>());
		if (current.is<NewExpressionNode>() ||
			current.is<DeleteExpressionNode>() ||
			current.is<ThrowExpressionNode>() ||
			current.is<PseudoDestructorCallNode>()) {
			return true;
		}
		return false;
	});
}

bool isSideEffectFreeConstexprCandidate(const ExpressionNode& expr) {
	return isSideEffectFreeConstexprCandidateNode(ASTNode(&expr));
}

}

// C++20 [dcl.ptr], [expr.ref]: a pointer member's value is the pointer object.
// The MemberLoad must be that pointer-sized integer. Leaving the pointee class
// on the instruction makes conversion keep the member slot's address.
MemberValueLoad classifyMemberValueLoad(const StructMember& member) {
	MemberValueLoad shape;
	const bool pointer_object = member.pointer_depth > 0 && !member.is_reference() && !member.is_array;
	if (pointer_object) {
		shape.loads_pointer_value = true;
		shape.size_bits = POINTER_SIZE_BITS;
		shape.pointer_depth = PointerDepth{member.pointer_depth};
		shape.semantic_type = member.type_index;
		return shape;
	}
	shape.size_bits = static_cast<int>(member.size * 8);
	shape.semantic_type = is_struct_type(member.type_index.category()) ? member.type_index : TypeIndex{};
	return shape;
}

void applyMemberValueLoad(MemberLoadOp& load, const StructMember& member, const MemberValueLoad& shape) {
	if (shape.loads_pointer_value) {
		load.result.type_index = TypeIndex{};
		load.result.setType(TypeCategory::UnsignedLongLong);
		load.result.ir_type = IrType::Integer;
		load.result.size_in_bits = SizeInBits{shape.size_bits};
		return;
	}
	load.result.setType(member.type_index.category());
	load.result.size_in_bits = SizeInBits{shape.size_bits};
}

ExprResult AstToIr::visitExpressionNode(const ExpressionNode& exprNode,
										ExpressionContext context) {
	if (context == ExpressionContext::ReferenceBinding && !std::holds_alternative<IdentifierNode>(exprNode)) {
		context = ExpressionContext::LValueAddress;
	}
	return std::visit([this, context, &exprNode](const auto& expr) -> ExprResult {
		using T = std::decay_t<decltype(expr)>;
		if constexpr (std::is_same_v<T, IdentifierNode>) {
			if (const std::optional<ASTNode> symbol =
					lookupSymbol(expr.nameHandle().isValid()
						? expr.nameHandle()
						: StringTable::getOrInternStringHandle(expr.name()));
				symbol.has_value()) {
				if (const DeclarationNode* declaration =
						get_decl_from_symbol(*symbol)) {
					const TypeSpecifierNode& declared_type =
						declaration->type_specifier_node();
					if (declared_type.has_ordered_declarator() &&
						declared_type.runtime_pointer_depth() == 0 &&
						!declared_type.is_reference() &&
						!declared_type.is_member_function_pointer() &&
						!declared_type.is_member_object_pointer_type() &&
						!orderedDeclaratorIsArrayObject(declared_type)) {
						// Ordered pointer objects now lower as pointer-sized
						// values; ordered member pointers lower as fixed-size
						// scalars. Ordered array/callable objects stay
						// fail-closed in expression lowering. Ordered
						// references keep address-sized storage.
						declared_type.require_legacy_declarator_projection(
							"identifier IR lowering");
					}
				}
			}
			// Attempt constexpr constant folding only for confirmed constexpr local/global
			// variables. Skip StaticMember and NonStaticMember identifiers to avoid folding
			// runtime-mutable static members. Skip enum-typed identifiers since generateIdentifierIr
			// has specialised handling that returns the underlying type.
			if (context != ExpressionContext::LValueAddress &&
				expr.binding() != IdentifierBinding::StaticMember &&
				expr.binding() != IdentifierBinding::NonStaticMember) {
				auto sym = lookupSymbol(expr.nameHandle().isValid() ? expr.nameHandle() : StringTable::getOrInternStringHandle(expr.name()));
				bool is_constexpr_var = false;
				bool is_enum_typed = false;
				if (sym.has_value() && sym->template is<VariableDeclarationNode>()) {
					const auto& var_decl = sym->template as<VariableDeclarationNode>();
					is_constexpr_var = var_decl.is_constexpr();
					is_enum_typed = var_decl.declaration().type_specifier_node().category() == TypeCategory::Enum;
				}
				if (is_constexpr_var && !is_enum_typed) {
					auto const_result = tryEvaluateAsConstExpr(expr);
					if (const_result.effectiveIrType() != IrType::Void)
						return const_result;
				}
			}
			return generateIdentifierIr(exprNode, expr, context);
		} else if constexpr (std::is_same_v<T, QualifiedIdentifierNode>) {
			return generateQualifiedIdentifierIr(expr, context);
		} else if constexpr (std::is_same_v<T, BoolLiteralNode>) {
			return makeExprResult(nativeTypeIndex(TypeCategory::Bool), SizeInBits{8}, IrOperand{expr.value() ? 1ULL : 0ULL}, PointerDepth{}, ValueStorage::ContainsData);
		} else if constexpr (std::is_same_v<T, NumericLiteralNode>) {
			return generateNumericLiteralIr(expr);
		} else if constexpr (std::is_same_v<T, StringLiteralNode>) {
			return generateStringLiteralIr(expr);
		} else if constexpr (std::is_same_v<T, BinaryOperatorNode>) {
			if (context != ExpressionContext::LValueAddress) {
				// Full check: every sub-node must be constexpr-eligible.
				bool should_try_fold = isSideEffectFreeConstexprCandidate(expr);
				// Short-circuit path for && and ||: if the LHS is side-effect free,
				// the evaluator may resolve the result from the LHS alone, never
				// inspecting the RHS (e.g. false && sideEffect() → 0).
				if (!should_try_fold && (expr.op() == "&&" || expr.op() == "||") &&
					isSideEffectFreeConstexprCandidateNode(expr.get_lhs())) {
					should_try_fold = true;
				}
				if (should_try_fold) {
					auto const_result = tryEvaluateAsConstExpr(expr);
					if (const_result.effectiveIrType() != IrType::Void) {
						return const_result;
					}
				}
			}
			ExprResult result = generateBinaryOperatorIr(expr, exprNode);
			if (context == ExpressionContext::LValueAddress) {
				return materializeAddressResult(expr, std::move(result), expr.get_token());
			}
			return result;
		} else if constexpr (std::is_same_v<T, UnaryOperatorNode>) {
			return generateUnaryOperatorIr(expr, context);
		} else if constexpr (std::is_same_v<T, TernaryOperatorNode>) {
			if (context != ExpressionContext::LValueAddress) {
				// Full check: every sub-node must be constexpr-eligible.
				bool should_try_fold = isSideEffectFreeConstexprCandidate(expr);
				// Short-circuit path: if the condition is side-effect free, the
				// evaluator will resolve which branch is taken and only evaluate
				// that branch — the other branch may have side effects freely
				// (e.g. true ? 42 : sideEffect() → 42).
				if (!should_try_fold && isSideEffectFreeConstexprCandidateNode(expr.condition())) {
					should_try_fold = true;
				}
				if (should_try_fold) {
					auto const_result = tryEvaluateAsConstExpr(expr);
					if (const_result.effectiveIrType() != IrType::Void) {
						// The constexpr evaluator only sees the taken branch, so its
						// exact_type may reflect the branch type rather than the
						// common type of both branches (e.g. int instead of wchar_t).
						// Override with sema's result type so downstream consumers see
						// the correct type per usual arithmetic conversions.
						if (auto sema_type = sema_.getTernaryResultType(expr)) {
							const TypeCategory sema_cat = sema_type->category();
							if (const_result.typeEnum() != sema_cat) {
								const_result = generateTypeConversion(
									const_result, const_result.category(), sema_cat, expr.get_token());
							}
						}
						return const_result;
					}
				}
			}
			return generateTernaryOperatorIr(expr, context);
		} else if constexpr (std::is_same_v<T, ArraySubscriptNode>) {
			return generateArraySubscriptIr(expr, context);
		} else if constexpr (std::is_same_v<T, MemberAccessNode>) {
			// Attempt constexpr constant folding when we are not taking the address.
			if (context != ExpressionContext::LValueAddress) {
				auto const_result = tryEvaluateAsConstExpr(expr);
				if (const_result.effectiveIrType() != IrType::Void)
					return const_result;
			}
			return generateMemberAccessIr(expr, context);
		} else if constexpr (std::is_same_v<T, SizeofExprNode>) {
			auto const_result = tryEvaluateAsConstExpr(expr);
			return const_result.effectiveIrType() == IrType::Void ? generateSizeofIr(expr) : const_result;
		} else if constexpr (std::is_same_v<T, SizeofPackNode>) {
			FLASH_LOG(Codegen, Error, "sizeof... operator found during code generation - should have been substituted during template instantiation");
			return ExprResult{};
		} else if constexpr (std::is_same_v<T, AlignofExprNode>) {
			auto const_result = tryEvaluateAsConstExpr(expr);
			return const_result.effectiveIrType() == IrType::Void ? generateAlignofIr(expr) : const_result;
		} else if constexpr (std::is_same_v<T, NoexceptExprNode>) {
			return generateNoexceptExprIr(expr);
		} else if constexpr (std::is_same_v<T, OffsetofExprNode>) {
			return generateOffsetofIr(expr);
		} else if constexpr (std::is_same_v<T, TypeTraitExprNode>) {
			return generateTypeTraitIr(expr);
		} else if constexpr (std::is_same_v<T, NewExpressionNode>) {
			return generateNewExpressionIr(exprNode, expr);
		} else if constexpr (std::is_same_v<T, DeleteExpressionNode>) {
			return generateDeleteExpressionIr(expr);
		} else if constexpr (std::is_same_v<T, StaticCastNode>) {
			return generateStaticCastIr(expr);
		} else if constexpr (std::is_same_v<T, DynamicCastNode>) {
			return generateDynamicCastIr(expr);
		} else if constexpr (std::is_same_v<T, ConstCastNode>) {
			return generateConstCastIr(expr);
		} else if constexpr (std::is_same_v<T, ReinterpretCastNode>) {
			return generateReinterpretCastIr(expr);
		} else if constexpr (std::is_same_v<T, TypeidNode>) {
			return generateTypeidIr(expr);
		} else if constexpr (std::is_same_v<T, LambdaExpressionNode>) {
			return generateLambdaExpressionIr(expr, std::string_view{}, LocalVarId{});
		} else if constexpr (std::is_same_v<T, ConstructorCallNode>) {
			return generateConstructorCallIr(expr, std::nullopt);
		} else if constexpr (std::is_same_v<T, TemplateParameterReferenceNode>) {
			return generateTemplateParameterReferenceIr(expr);
		} else if constexpr (std::is_same_v<T, FoldExpressionNode>) {
				// Phase 4: unreachable after pre-sema boundary enforcement.
			throw InternalError("FoldExpressionNode survived into codegen after pre-sema boundary enforcement");
		} else if constexpr (std::is_same_v<T, PseudoDestructorCallNode>) {
			return generatePseudoDestructorCallIr(expr);
		} else if constexpr (std::is_same_v<T, PointerToMemberAccessNode>) {
			return generatePointerToMemberAccessIr(expr, context);
		} else if constexpr (std::is_same_v<T, PackExpansionExprNode>) {
				// Phase 4: unreachable after pre-sema boundary enforcement.
			throw InternalError("PackExpansionExprNode survived into codegen after pre-sema boundary enforcement");
		} else if constexpr (std::is_same_v<T, InitializerListConstructionNode>) {
			return generateInitializerListConstructionIr(expr);
		} else if constexpr (std::is_same_v<T, ThrowExpressionNode>) {
			FLASH_LOG(Codegen, Debug, "ThrowExpressionNode encountered in expression context - skipping codegen");
			return ExprResult{};
		} else if constexpr (std::is_same_v<T, CallExprNode>) {
			// Attempt constexpr folding when the callee is a constexpr/consteval function or
			// an indirect call through a constexpr variable (e.g. a global constexpr lambda).
			if (context != ExpressionContext::LValueAddress && isSideEffectFreeConstexprCandidate(expr)) {
				auto const_result = tryEvaluateAsConstExpr(expr);
				if (const_result.effectiveIrType() != IrType::Void) {
					return const_result;
				}
			}
			return generateCallExprIr(expr, context);
		} else {
			static_assert(!std::is_same_v<T, T>, "Unhandled ExpressionNode variant");
		}
	},
					  exprNode);
}

CanonicalTypeId AstToIr::canonicalResultTypeId(const TypeSpecifierNode& type) {
	// Copy elision depends on the class being initialized, not on top-level cv.
	// `const Big x = make();` still initializes a Big object in place even when
	// Big's copy constructor is deleted.
	TypeSpecifierNode unqualified_type = type;
	unqualified_type.set_cv_qualifier(CVQualifier::None);
	return sema_.canonicalizeTypeForImplicitConversion(unqualified_type);
}

bool AstToIr::resultDestinationMatchesType(const ResultDestination& destination, const TypeSpecifierNode& type) {
	return destination.canonical_type_id && destination.canonical_type_id == canonicalResultTypeId(type);
}

ExprResult AstToIr::visitExpressionNodeWithDestination(const ExpressionNode& exprNode, ExpressionContext context,
	const std::optional<ResultDestination>& destination) {
	if (destination.has_value()) {
		if (const auto* constructor_call = std::get_if<ConstructorCallNode>(&exprNode)) {
			return generateConstructorCallIr(*constructor_call, destination);
		}
		if (const auto* call = std::get_if<CallExprNode>(&exprNode)) {
			return generateCallExprIr(*call, context, destination);
		}
	}
	return visitExpressionNode(exprNode, context);
}

ExprResult AstToIr::generateNoexceptExprIr(const NoexceptExprNode& noexcept_node) {
	bool is_noexcept = true;
	if (noexcept_node.expr().is<ExpressionNode>()) {
		// Delegate to the one noexcept authority rather than duplicating the
		// [expr.unary.noexcept] rules here. The terminal fix is to fold this in
		// expression sema and read the value.
		ConstExpr::EvaluationContext context = makeEvalContext(symbol_table);
		if (global_symbol_table_ != nullptr) {
			context.global_symbols = global_symbol_table_;
		}
		is_noexcept = ConstExpr::Evaluator::is_expression_noexcept(
			noexcept_node.expr().as<ExpressionNode>(), context);
	}
	return makeExprResult(nativeTypeIndex(TypeCategory::Bool), SizeInBits{8}, IrOperand{is_noexcept ? 1ULL : 0ULL}, PointerDepth{}, ValueStorage::ContainsData);
}

ExprResult AstToIr::generatePseudoDestructorCallIr(const PseudoDestructorCallNode& dtor) {
	std::string_view type_name = dtor.has_qualified_name()
									 ? dtor.qualified_type_name().view()
									 : dtor.type_name();
	FLASH_LOG(Codegen, Debug, "Generating explicit destructor call for type: ", type_name);

	ASTNode object_node = dtor.object();
	std::string_view object_name;
	const DeclarationNode* object_decl = nullptr;
	TypeSpecifierNode object_type(TypeCategory::Void, TypeQualifier::None, 0, Token{}, CVQualifier::None);

	if (object_node.is<ExpressionNode>()) {
		const ExpressionNode& object_expr = object_node.as<ExpressionNode>();
		if (std::holds_alternative<IdentifierNode>(object_expr)) {
			const IdentifierNode& object_ident = std::get<IdentifierNode>(object_expr);
			object_name = object_ident.name();
			const std::optional<ASTNode> symbol = symbol_table.lookup(object_name);
			if (symbol.has_value()) {
				object_decl = get_decl_from_symbol(*symbol);
				if (object_decl) {
					object_type = object_decl->type_specifier_node();
					bool used_canonical_pointee = false;
					if (dtor.is_arrow_access()) {
						used_canonical_pointee = projectCanonicalPointee(object_type, object_type);
					}
					if (!used_canonical_pointee) {
						// Missing canonical shape: UnmigratedNominal or UnmigratedCallable pointer.
						// The flat peel remains until flat-projection-field-deletion.
						if (dtor.is_arrow_access() && object_type.pointer_levels().size() > 0) {
							object_type.remove_pointer_level();
						}
					}
				}
			}
		}
	}

	if (is_struct_type(object_type.category())) {
		if (const TypeInfo* type_info = tryGetTypeInfo(object_type.type_index())) {
			const StructTypeInfo* struct_info = type_info->getStructInfo();
			if (struct_info && struct_info->hasDestructor()) {
				FLASH_LOG(Codegen, Debug, "Generating IR for destructor call on struct: ",
						  StringTable::getStringView(struct_info->getName()));
				DestructorCallOp dtor_op;
				dtor_op.struct_name = struct_info->getName();
				dtor_op.object = toVariableBase(resolvedVariableKey(object_name));
				ir_.addInstruction(IrInstruction(IrOpcode::DestructorCall, std::move(dtor_op), dtor.type_name_token()));
			} else {
				FLASH_LOG(Codegen, Debug, "Struct ", type_name, " has no destructor, skipping call");
			}
		}
	} else {
		FLASH_LOG(Codegen, Debug, "Non-class type ", type_name, " - destructor call is no-op");
	}
	return ExprResult{};
}

ExprResult AstToIr::generatePointerToMemberAccessIr(const PointerToMemberAccessNode& ptmNode, ExpressionContext context) {
	const Token& token = ptmNode.operator_token();
	const SizeInBits pointer_size{POINTER_SIZE_BITS};
	const DataMemberPointerAccessPlan* plan = sema_.getDataMemberPointerAccessPlan(ptmNode);
	const bool receiver_needs_address = !ptmNode.is_arrow() || (plan != nullptr && plan->decay_array_receiver);
	ExprResult receiver = visitExpressionNode(ptmNode.object().as<ExpressionNode>(), receiver_needs_address ? ExpressionContext::LValueAddress
		: ExpressionContext::Load);
	if (receiver.effectiveIrType() == IrType::Void && !receiver.size_in_bits.is_set()) {
		FLASH_LOG(Codegen, Error, "Pointer-to-member access receiver returned an empty value");
		return {};
	}

	// Capture the receiver's address before evaluating the right operand.
	if (!receiver_needs_address) {
		receiver = materializeAddressResultForValueContext(receiver, nativeTypeIndex(TypeCategory::UnsignedLongLong), TypeCategory::UnsignedLongLong,
			pointer_size, PointerDepth{1}, ReferenceQualifier::None, token);
	}
	TempVar receiver_address = [&] {
		if (receiver_needs_address && receiver.storage != ValueStorage::ContainsAddress) {
			// A named global or static object is an lvalue designator; its address
			// is its storage, not a copy in a temporary. A parameter/local name
			// still lives in a frame slot.
			if (const auto* global_name = std::get_if<StringHandle>(&receiver.value)) {
				if (symbol_table.lookup(*global_name).has_value()) {
					return emitAddressOf(receiver.category(), receiver.size_in_bits.value, toIrValue(receiver.value), token);
				}
				return emitGlobalObjectAddress(*global_name, token);
			}
			// A Load-context global receiver is a copy in a temporary. Applying the
			// member offset to that copy would read or write the copy, and the copy
			// is at most one eightbyte even for a larger object. Global lvalue
			// metadata names the real storage, so take its address.
			if (const auto* receiver_temp = std::get_if<TempVar>(&receiver.value)) {
				if (const auto lvalue_info = getTempVarLValueInfo(*receiver_temp);
					lvalue_info.has_value() && lvalue_info->kind == LValueInfo::Kind::Global) {
					const auto* global_name = std::get_if<StringHandle>(&lvalue_info->base);
					if (global_name == nullptr) {
						throw InternalError("global lvalue metadata has no global name");
					}
					return emitGlobalObjectAddress(*global_name, token);
				}
			}
			return emitAddressOf(receiver.category(), receiver.size_in_bits.value, toIrValue(receiver.value), token);
		}
		if (const auto* temp = std::get_if<TempVar>(&receiver.value)) {
			return *temp;
		}
		const TempVar result = var_counter.next();
		AssignmentOp capture;
		capture.result = result;
		capture.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, pointer_size, result);
		capture.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, pointer_size, toIrValue(receiver.value));
		capture.dereference_rhs_references = false;
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(capture), token));
		return result;
	}();

	const ExprResult member_pointer = visitExpressionNode(ptmNode.member_pointer().as<ExpressionNode>());
	if (member_pointer.effectiveIrType() == IrType::Void && !member_pointer.size_in_bits.is_set()) {
		FLASH_LOG(Codegen, Error, "Pointer-to-member access right operand returned an empty value");
		return {};
	}

	if (plan != nullptr) {
		if (plan->virtual_base) {
			VirtualBaseAdjustOp adjust;
			adjust.result = var_counter.next();
			adjust.source = receiver_address;
			// The source temporary already contains the object address.
			adjust.source_is_address = false;
			adjust.source_type_index = plan->virtual_base->receiver_layout_type;
			adjust.target_type_index = plan->virtual_base->anchor_layout_type;
			adjust.virtual_base_index = plan->virtual_base->table_index;
			adjust.base_resolution = VirtualBaseAdjustOp::BaseResolution::MemberReceiver;
			receiver_address = adjust.result;
			ir_.addInstruction(IrInstruction(IrOpcode::VirtualBaseAdjust, std::move(adjust), token));
		}
		if (plan->fixed_offset_bytes != 0) {
			BinaryOp add_base;
			add_base.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, pointer_size, receiver_address);
			add_base.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, pointer_size, static_cast<unsigned long long>(plan->fixed_offset_bytes));
			receiver_address = var_counter.next();
			add_base.result = receiver_address;
			ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(add_base), token));
		}
	}

	const TempVar member_address = var_counter.next();
	BinaryOp add_member;
	add_member.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, pointer_size, receiver_address);
	add_member.rhs = toTypedValue(member_pointer);
	add_member.result = member_address;
	ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(add_member), token));

	// The result expression can carry an enclosing conversion's target type.
	// Use the selected member's own shape to describe the load or store.
	const auto member_pointee = plan != nullptr ? sema_.projectDataMemberPointerPointee(plan->member_pointee)
		: sema_.getMemberPointerPointeeType(ptmNode.member_pointer());
	if (!member_pointee) {
		throw InternalError("Pointer-to-member access is missing the published member pointee type");
	}
	const TypeCategory member_type = member_pointee->category();
	const TypeIndex member_type_index = member_pointee->type_index().withCategory(member_type);
	const PointerDepth member_pointer_depth{static_cast<int>(member_pointee->runtime_pointer_depth())};
	const SizeInBits member_size{member_pointer_depth.value > 0 ? POINTER_SIZE_BITS : static_cast<int>(member_pointee->size_in_bits())};

	CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
	TypeId member_pointee_shape = plan != nullptr ? plan->member_pointee : TypeId{};
	if (!member_pointee_shape) {
		const TypeId member_pointer_shape = sema_.getExpressionStructuralTypeId(ptmNode.member_pointer());
		if (member_pointer_shape) {
			const TypeId member_pointer_type = canonical_types.withoutTopLevelQualifiers(canonicalTypeWithoutReference(canonical_types, member_pointer_shape));
			if (canonical_types.node(member_pointer_type).kind == CanonicalTypeKind::MemberObjectPointer) {
				member_pointee_shape = canonical_types.memberPointerPointee(member_pointer_type);
			}
		}
	}
	if (member_pointee_shape && canonicalArrayExtentCount(canonical_types, member_pointee_shape) > 0) {
		// An array pointee has no scalar value to load. The computed member
		// address is the array object's address, which both reference binding and
		// subscripting consume directly, matching direct array-member access.
		LValueInfo member_lvalue(LValueInfo::Kind::Indirect, member_address, 0);
		setTempVarMetadata(member_address, TempVarMetadata::makeLValue(member_lvalue, member_type, member_size.value));
		return makeExprResult(member_type_index, member_size, IrOperand{member_address}, PointerDepth{}, ValueStorage::ContainsAddress);
	}

	if (context == ExpressionContext::LValueAddress) {
		LValueInfo member_lvalue(LValueInfo::Kind::Indirect, member_address, 0);
		setTempVarMetadata(member_address, TempVarMetadata::makeLValue(member_lvalue, TypeCategory::Invalid, 0));
		return makeExprResult(member_type_index, member_size, IrOperand{member_address}, member_pointer_depth, ValueStorage::ContainsAddress);
	}

	const TempVar value = emitDereference(member_type, member_size.value, member_pointer_depth.value + 1, member_address, token);
	return makeExprResult(member_type_index, member_size, IrOperand{value}, member_pointer_depth, ValueStorage::ContainsData);
}

static TypeCategory resolveCodegenTypeCategory(const TypeSpecifierNode& type_node, std::string_view context) {
	return requireConcreteAliasResolvedCodegenTypeCategory(type_node, context);
}

int AstToIr::calculateIdentifierSizeBits(const TypeSpecifierNode& type_node, bool is_array, std::string_view identifier_name) {
	const bool is_array_type = is_array || sema_.typeDenotesArrayObject(type_node);
	int size_bits;

	if (is_array_type || type_node.runtime_pointer_depth() > 0) {
			// For arrays and pointers, the identifier itself is a pointer (64 bits on x64)
			// The element/pointee size is stored separately and used for pointer arithmetic
		size_bits = 64;	// Pointer size on x64 architecture
	} else {
			// For regular variables, return the variable size
		size_bits = static_cast<int>(type_node.size_in_bits());
			// Fallback: if size_bits is 0, calculate from type. Placeholder types must
			// be resolved before codegen reaches identifier lowering.
		if (size_bits == 0) {
			const int fallback_size = requireConcreteAliasResolvedCodegenSizeBits(type_node, "identifier size calculation");
			FLASH_LOG(Codegen, Warning, "Parser returned size_bits=0 for identifier '", identifier_name,
					  "' (type=", static_cast<int>(type_node.type()), ") - using fallback calculation (fallback_size=",
					  fallback_size, ")");
			size_bits = fallback_size;
		}
	}

	return size_bits;
}

TempVar AstToIr::emitGlobalStoredAddressLoad(StringHandle global_name, const Token& token) {
	TempVar address_temp = var_counter.next();
	GlobalLoadOp op;
	op.result.setType(TypeCategory::UnsignedLongLong);
	op.result.ir_type = IrType::Integer;
	op.result.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
	op.result.value = address_temp;
	op.global_name = global_name;
	ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(op), token));
	setTempVarMetadata(address_temp, TempVarMetadata::makeAddressOnly(nativeTypeIndex(TypeCategory::UnsignedLongLong), SizeInBits{POINTER_SIZE_BITS},
		ValueCategory::LValue));
	return address_temp;
}

TempVar AstToIr::emitGlobalObjectAddress(StringHandle global_name, const Token& token) {
	TempVar address_temp = var_counter.next();
	GlobalLoadOp op;
	op.result.setType(TypeCategory::UnsignedLongLong);
	op.result.ir_type = IrType::Integer;
	op.result.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
	op.result.value = address_temp;
	op.global_name = global_name;
	// handleGlobalLoad emits a RIP-relative LEA for an address-only load.
	op.is_array = true;
	ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(op), token));
	setTempVarMetadata(address_temp, TempVarMetadata::makeAddressOnly(nativeTypeIndex(TypeCategory::UnsignedLongLong), SizeInBits{POINTER_SIZE_BITS},
		ValueCategory::LValue));
	return address_temp;
}

ExprResult AstToIr::emitNamedStorageLValue(StringHandle storage_name, const TypeSpecifierNode& type_node, bool is_array_object, const Token& token) {
	if (!storage_name.isValid()) {
		throw InternalError("Published named storage has no lowering designator");
	}
	return emitReferenceAccessFromAddress(emitGlobalObjectAddress(storage_name, token), type_node, is_array_object, ExpressionContext::LValueAddress, token);
}

ExprResult AstToIr::emitReferenceAccessFromAddress(std::variant<StringHandle, TempVar, LocalVarId> stored_address, const TypeSpecifierNode& type_node,
	bool referent_is_array_object, ExpressionContext context, const Token& token) {
	// A reference to an array carries the array's address as its value; there is
	// no scalar pointee to load.
	if (referent_is_array_object) {
		return makeExprResult(nativeTypeIndex(type_node.type()), SizeInBits{POINTER_SIZE_BITS},
			std::visit([](auto value) -> IrOperand { return IrOperand{value}; }, stored_address), PointerDepth{}, ValueStorage::ContainsData);
	}
	const IrValue address_value = std::visit([](auto value) -> IrValue { return value; }, stored_address);
	if (context == ExpressionContext::LValueAddress) {
		// Expose the stored address as an indirect lvalue so assignments and
		// compound assignments write through it instead of replacing the address.
		const TypeSpecifierNode resolved_type_node = makeConcreteAliasResolvedCodegenSizeQueryType(type_node, "reference access lvalue lowering");
		const TypeCategory pointee_type = resolved_type_node.type();
		const int pointee_size = queryConcreteAliasResolvedTypeSizeBits(resolved_type_node).size_bits;
		if (pointee_size <= 0) {
			throw InternalError("reference access has no concrete pointee size");
		}
		TempVar lvalue_temp = var_counter.next();
		AssignmentOp assign_op;
		assign_op.result = lvalue_temp;
		assign_op.lhs = withStorage(makeTypedValue(pointee_type, SizeInBits{64}, lvalue_temp), ValueStorage::ContainsAddress);
		assign_op.rhs = withStorage(makeTypedValue(pointee_type, SizeInBits{64}, address_value), ValueStorage::ContainsAddress);
		assign_op.is_pointer_store = false;
		assign_op.dereference_rhs_references = false;
		assign_op.propagate_rhs_address_metadata = true;
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), token));
		const LValueInfo lvalue_info(LValueInfo::Kind::Indirect, lvalue_temp, 0);
		// Record the referent's runtime category and width so an indirect store
		// uses the object size rather than the promoted scalar width (an enum
		// reference must not write four bytes through a one-byte object).
		const TypeCategory runtime_pointee_type = getRuntimeValueType(type_node.type_index().withCategory(pointee_type), PointerDepth{});
		setTempVarMetadata(lvalue_temp, TempVarMetadata::makeLValue(lvalue_info, runtime_pointee_type, pointee_size));
		const TypeIndex type_index = carriesSemanticTypeIndex(pointee_type) ? type_node.type_index() : TypeIndex{};
		return makeExprResult(type_index.withCategory(pointee_type), SizeInBits{pointee_size}, IrOperand{lvalue_temp},
			PointerDepth{static_cast<int>(type_node.runtime_pointer_depth())}, ValueStorage::ContainsAddress);
	}
	int pointee_size = requireConcreteAliasResolvedCodegenSizeBits(type_node, "reference access load lowering");
	const TypeCategory semantic_pointee_type = type_node.type();
	TypeCategory pointee_type = getRuntimeValueType(type_node.type_index().withCategory(semantic_pointee_type), PointerDepth{});
	pointee_size = getRuntimeValueSizeBits(type_node.type_index(), pointee_size, PointerDepth{});
	assert(type_node.runtime_pointer_depth() <= static_cast<size_t>(std::numeric_limits<int>::max()) &&
		"Pointer depth exceeds maximum int value for PointerDepth construction");
	const int referenced_pointer_depth = static_cast<int>(type_node.runtime_pointer_depth());
	TempVar result_temp = emitDereference(pointee_type, pointee_size, referenced_pointer_depth + 1, address_value);
	const LValueInfo lvalue_info(LValueInfo::Kind::Indirect, stored_address, 0);
	setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(lvalue_info, TypeCategory::Invalid, 0));
	const TypeIndex type_index = carriesSemanticTypeIndex(type_node.type()) ? type_node.type_index() : TypeIndex{};
	const PointerDepth result_pointer_depth{isIrStructType(toIrType(type_node.type())) ? 0 : referenced_pointer_depth};
	return makeExprResult(type_index.withCategory(pointee_type), SizeInBits{pointee_size}, IrOperand{result_temp},
		result_pointer_depth, ValueStorage::ContainsData);
}

ExprResult AstToIr::generateIdentifierIr(const ExpressionNode& exprNode, const IdentifierNode& identifierNode, ExpressionContext context) {
	const bool reference_binding = context == ExpressionContext::ReferenceBinding;
	if (reference_binding) {
		context = ExpressionContext::LValueAddress;
	}
	const auto addressability = sema_.expressionAddressability(ASTNode(&exprNode));
	const bool has_published_named_storage = addressability.has_value() &&
		(addressability->kind == SemanticAddressability::Kind::NamespaceGlobal ||
		addressability->kind == SemanticAddressability::Kind::FunctionLocalStatic) &&
		(identifierNode.binding() == IdentifierBinding::Global ||
		identifierNode.binding() == IdentifierBinding::StaticLocal);
	// Aggregate and array objects keep their established designator lowering:
	// their assignment and virtual-dispatch paths are outside this slice.
	auto canUseExplicitAddress = [&](const TypeSpecifierNode& type_node, bool is_array_object) {
		return has_published_named_storage && !is_array_object && !is_struct_type(type_node.category());
	};
	auto emitPublishedStorageLValue = [&](const TypeSpecifierNode& type_node, bool is_array_object) -> ExprResult {
		if (!canUseExplicitAddress(type_node, is_array_object)) {
			throw InternalError("Unqualified named-storage lowering has no published addressability");
		}
		const StringHandle storage_name = resolveGlobalOrStaticBinding(identifierNode).store_name;
		return emitNamedStorageLValue(storage_name, type_node, is_array_object, Token());
	};
	auto makeIdentifierResult = [](
									TypeCategory type,
									int size_bits,
									IrOperand value,
									TypeIndex type_index = TypeIndex{},
									PointerDepth pointer_depth = PointerDepth{}) -> ExprResult {
		return makeExprResult(type_index.withCategory(type), SizeInBits{static_cast<int>(size_bits)}, std::move(value), pointer_depth, ValueStorage::ContainsData);
	};
	auto makeIdentifierResultFromTypeNode = [&](const TypeSpecifierNode& type_node, int size_bits, IrOperand value,
												bool preserve_pointer_depth = false) -> ExprResult {
		// Preserve the original direct-identifier encoding rule from these sites:
		// semantic identity types carry type_index in ExprResult, while legacy slot-4 metadata
		// keeps enum values identifiable after integral lowering and keeps enum pointers usable
		// for still-unmigrated pointer-depth consumers.
		TypeCategory result_type = type_node.type();
		if (isPlaceholderAutoType(result_type)) {
			result_type = resolveCodegenTypeCategory(type_node, "identifier lowering");
		}
		const bool is_enum_pointer = type_node.category() == TypeCategory::Enum && type_node.runtime_pointer_depth() > 0;
		if (!is_enum_pointer && type_node.category() == TypeCategory::Enum) {
			if (const TypeInfo* type_info = tryGetTypeInfo(type_node.type_index());
				type_info && type_info->getEnumInfo()) {
				const EnumTypeInfo* enum_info = type_info->getEnumInfo();
				result_type = enum_info->underlying_type;
			}
		}
		TypeCategory semantic_type = resolve_type_alias(type_node.type_index());
		const bool carries_type_index = carriesSemanticTypeIndex(semantic_type);
		const PointerDepth pointer_depth{preserve_pointer_depth ? static_cast<int>(type_node.runtime_pointer_depth()) : 0};
		ExprResult result = makeIdentifierResult(
			result_type,
			size_bits,
			std::move(value),
			carries_type_index ? type_node.type_index() : TypeIndex{},
			pointer_depth);
		if (type_node.is_member_object_pointer_type()) {
			result.ir_type = IrType::MemberObjectPointer;
		}
		return result;
	};
	// Check if this is a captured variable in a lambda.
	// Explicit captures ([x], [&x]) have binding set at parse time.
	// Capture-all ([=], [&]) variables are expanded at parse time into current_lambda_context_
	// but keep Local binding, so we fall back to the runtime captures map for those.
	StringHandle var_name_str = StringTable::getOrInternStringHandle(identifierNode.name());
	auto preserveSemanticTypeIndex = [](TypeCategory type, TypeIndex type_index) {
		return carriesSemanticTypeIndex(type) ? type_index : TypeIndex{};
	};
	auto emitArrayMemberDecay = [&](const StructMember* member,
								 StringHandle base_object,
								 int member_offset) -> ExprResult {
		TempVar addr_temp = var_counter.next();
		AddressOfMemberOp addr_member_op;
		addr_member_op.result = addr_temp;
		addr_member_op.base_object = base_object;
		addr_member_op.member_offset = member_offset;
		addr_member_op.member_type_index = member->type_index.withCategory(member->memberType());
		addr_member_op.member_size_in_bits = static_cast<int>(member->size * 8);
		ir_.addInstruction(IrInstruction(IrOpcode::AddressOfMember, std::move(addr_member_op), Token()));

		PointerDepth pointer_depth{member->pointer_depth + 1};
		TypeIndex type_index = preserveSemanticTypeIndex(member->memberType(), member->type_index);
		return makeExprResult(
			type_index.withCategory(member->memberType()),
			SizeInBits{POINTER_SIZE_BITS},
			IrOperand{addr_temp},
			pointer_depth,
			ValueStorage::ContainsData);
	};
	bool is_explicit_capture = (identifierNode.binding() == IdentifierBinding::CapturedByValue ||
								identifierNode.binding() == IdentifierBinding::CapturedByRef);
	bool is_implicit_capture = !is_explicit_capture && current_lambda_context_.isActive() &&
							   current_lambda_context_.captures.find(var_name_str) != current_lambda_context_.captures.end();
	if (is_explicit_capture || is_implicit_capture) {
		// This is a captured variable - generate member access (this->x)
		// Look up the closure struct type
		auto type_it = getTypesByNameMap().find(current_lambda_context_.closure_type);
		if (type_it != getTypesByNameMap().end() && type_it->second->isStruct()) {
			TypeIndex closure_type_index = type_it->second->type_index_;
				// Find the member
			auto result = FlashCpp::gLazyMemberResolver.resolve(closure_type_index, var_name_str);
			if (result) {
				const StructMember* member = result.member;
					// Explicit captures: use binding. Implicit (capture-all): check the runtime map.
				bool is_reference = (identifierNode.binding() == IdentifierBinding::CapturedByRef);
				if (!is_reference && is_implicit_capture) {
					auto kind_it = current_lambda_context_.capture_kinds.find(var_name_str);
					is_reference = (kind_it != current_lambda_context_.capture_kinds.end() &&
									kind_it->second == LambdaCaptureNode::CaptureKind::ByReference);
				}

				if (is_reference) {
					// By-reference capture: member is a pointer, need to dereference
					// First, load the pointer from the closure
					TempVar ptr_temp = var_counter.next();
					MemberLoadOp member_load;
					member_load.result.value = ptr_temp;
					member_load.result.setType(member->type_index.category());  // Base type (e.g., Int)
					member_load.result.size_in_bits = SizeInBits{64};  // pointer size in bits
					member_load.object = StringTable::getOrInternStringHandle("this");
					member_load.member_name = member->getName();
					member_load.offset = static_cast<int>(result.adjusted_offset);
					member_load.ref_qualifier = ((member->is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member->is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
					member_load.struct_type_info = nullptr;

					ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(member_load), Token()));

					// The ptr_temp now contains the address of the captured variable
					// We need to dereference it using PointerDereference
					auto capture_type_it = current_lambda_context_.capture_types.find(var_name_str);
					if (capture_type_it == current_lambda_context_.capture_types.end()) {
						throw InternalError("Lambda by-reference capture missing captured object type");
					}
					const TypeSpecifierNode& orig_type = capture_type_it->second;
					TypeIndex captured_type_index = (orig_type.category() == TypeCategory::Struct)
						? orig_type.type_index()
						: nativeTypeIndex(orig_type.type());
					if (context == ExpressionContext::LValueAddress) {
						LValueInfo lvalue_info(LValueInfo::Kind::Indirect, ptr_temp, 0);
						setTempVarMetadata(ptr_temp, TempVarMetadata::makeLValue(lvalue_info, TypeCategory::Invalid, 0));
						return makeExprResult(
							captured_type_index.withCategory(orig_type.type()),
							SizeInBits{orig_type.size_in_bits()},
							IrOperand{ptr_temp},
							PointerDepth{},
							ValueStorage::ContainsAddress);
					}

					// Generate Dereference to load the referenced object, using the
					// captured variable's object size rather than the pointer slot size.
					TempVar result_temp = emitDereference(orig_type.category(), orig_type.size_in_bits(), 0, ptr_temp);

					// Mark as lvalue with Indirect metadata for unified assignment handler
					// This represents dereferencing a pointer: *ptr
					LValueInfo lvalue_info(
						LValueInfo::Kind::Indirect,
						ptr_temp,  // The pointer temp var
						0  // offset is 0 for dereference
					);
					setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(lvalue_info, TypeCategory::Invalid, 0));

					return makeIdentifierResult(orig_type.type(), static_cast<int>(orig_type.size_in_bits()), result_temp, captured_type_index);
				} else {
						// By-value capture: direct member access
					TempVar result_temp = var_counter.next();
					MemberLoadOp member_load;
					member_load.result.value = result_temp;
					member_load.result.setType(member->type_index.category());
					member_load.result.size_in_bits = SizeInBits{static_cast<int>(member->size * 8)};
					member_load.object = StringTable::getOrInternStringHandle("this");  // implicit this pointer
					member_load.member_name = member->getName();
					member_load.offset = static_cast<int>(result.adjusted_offset);
					member_load.ref_qualifier = ((member->is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member->is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
					member_load.struct_type_info = nullptr;

					ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(member_load), Token()));

						// For mutable lambdas, set LValue metadata so assignments write back to the member
					if (current_lambda_context_.is_mutable) {
							// Use 'this' as the base object (StringHandle version)
							// The assignment handler will emit MemberStore using this info
						LValueInfo lvalue_info(
							LValueInfo::Kind::Member,
							StringTable::getOrInternStringHandle("this"),  // object name (this pointer)
							static_cast<int>(result.adjusted_offset));
						lvalue_info.member_name = member->getName();
						lvalue_info.is_pointer_to_member = true;	 // 'this' is a pointer, need to dereference
						setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(lvalue_info, TypeCategory::Invalid, 0));
					}

					TypeIndex type_index = (is_struct_type(member->type_index.category())) ? member->type_index : TypeIndex{};
					return makeIdentifierResult(member->memberType(), static_cast<int>(member->size * 8), result_temp, type_index);
				}
			}
		}
	}

	// If we're inside a [*this] lambda, prefer resolving to members of the copied object
	if (isInCopyThisLambda() && current_lambda_context_.enclosing_struct_type_index.is_valid()) {
		auto result = FlashCpp::gLazyMemberResolver.resolve(current_lambda_context_.enclosing_struct_type_index, var_name_str);
		if (result) {
			const StructMember* member = result.member;
			if (auto copy_this_temp = emitLoadCopyThis(Token())) {
				TempVar result_temp = var_counter.next();
				MemberLoadOp member_load;
				member_load.result.value = result_temp;
				member_load.result.setType(member->type_index.category());
				member_load.result.size_in_bits = SizeInBits{static_cast<int>(member->size * 8)};
				member_load.object = *copy_this_temp;
				member_load.member_name = member->getName();
				member_load.offset = static_cast<int>(result.adjusted_offset);
				member_load.ref_qualifier = ((member->is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member->is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
				member_load.struct_type_info = nullptr;
				ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(member_load), Token()));

				LValueInfo lvalue_info(
					LValueInfo::Kind::Member,
					*copy_this_temp,
					static_cast<int>(result.adjusted_offset));
				lvalue_info.member_name = member->getName();
				setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(lvalue_info, TypeCategory::Invalid, 0));

				TypeIndex type_index = (is_struct_type(member->type_index.category())) ? member->type_index : TypeIndex{};
				return makeIdentifierResult(member->memberType(), static_cast<int>(member->size * 8), result_temp, type_index);
			}
		}
	}

	// Check if this is a static local variable FIRST (before any other lookups)
	// Phase 4: Using StringHandle for lookup
	StringHandle identifier_handle = StringTable::getOrInternStringHandle(identifierNode.name());
	auto static_local_it = static_local_names_.find(identifier_handle);
	if (static_local_it != static_local_names_.end()) {
			// This is a static local - generate GlobalLoad with mangled name
		const StaticLocalInfo& info = static_local_it->second;

		const TypeSpecifierNode storage_type(info.type_index, info.size_in_bits, Token(), CVQualifier::None, ReferenceQualifier::None);
		// LValueAddress returns an explicit address temp from the published
		// named-storage fact; no raw designator reaches the backend.
		if (context == ExpressionContext::LValueAddress && canUseExplicitAddress(storage_type, false)) {
			return emitPublishedStorageLValue(storage_type, false);
		}

			// For Load context (normal read), generate GlobalLoad with mangled name
		TempVar result_temp = var_counter.next();
		GlobalLoadOp op;
		op.result.setType(info.type_index.category());
		op.result.ir_type = toIrType(info.type());
		op.result.size_in_bits = info.size_in_bits;
		op.result.value = result_temp;
		op.global_name = info.mangled_name;	// Use mangled name
		ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(op), Token()));
		setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(
											LValueInfo(LValueInfo::Kind::Global, info.mangled_name, 0),
											info.type_index.category(),
											info.size_in_bits.value));

			// Return the temp variable that will hold the loaded value
		return makeExprResult(info.type_index, info.size_in_bits, IrOperand{result_temp}, PointerDepth{}, ValueStorage::ContainsData);
	}

		// Fast-path: if binding is resolved as Global, try a direct lookup to skip the
		// multi-table cascade. Handles the common case (simple global variables).
		// Falls through when using-declarations override the name (e.g., using ::globalValue
		// inside a namespace with its own globalValue), or when the direct lookup fails.
	if (identifierNode.binding() == IdentifierBinding::Global && global_symbol_table_) {
			// If any local using-declaration overrides this identifier's resolution,
			// the cascade (not this fast-path) is needed to get the correct qualified name.
		bool has_using_override = false;
		for (const auto& [local_name, target_info] : symbol_table.get_current_using_declaration_handles()) {
			if (local_name == identifierNode.name()) {
				has_using_override = true;
				break;
			}
		}

		if (!has_using_override) {
			const std::optional<ASTNode> fast_sym = global_symbol_table_->lookup(identifierNode.name());
			if (fast_sym.has_value()) {
				StringHandle effective_name;
				auto mangle_it = global_variable_names_.find(identifier_handle);
				effective_name = (mangle_it != global_variable_names_.end()) ? mangle_it->second : identifier_handle;

				if (fast_sym->is<VariableDeclarationNode>()) {
					const auto& vd = fast_sym->as<VariableDeclarationNode>();
					const auto& decl_n = vd.declaration();
					const auto& type_n = decl_n.type_specifier_node();
					if (type_n.is_reference()) {
						return emitReferenceAccessFromAddress(emitGlobalStoredAddressLoad(effective_name, Token()), type_n, sema_.declarationDenotesArrayObject(decl_n),
							context, Token());
					}
					// [expr.mptr.oper]/2 and [expr.unary.op] name the object
					// itself; an lvalue context must not perform an
					// lvalue-to-rvalue conversion through a scalar GlobalLoad.
					// A published named-storage fact replaces the raw designator:
					// lowering emits an explicit address temp for every lvalue consumer.
					if (context == ExpressionContext::LValueAddress && canUseExplicitAddress(type_n, sema_.declarationDenotesArrayObject(decl_n))) {
						return emitPublishedStorageLValue(type_n, sema_.declarationDenotesArrayObject(decl_n));
					}
					const size_t runtime_pointer_depth = type_n.runtime_pointer_depth();
					const bool is_array_type = sema_.declarationDenotesArrayObject(decl_n);
					bool is_ptr_or_ref = runtime_pointer_depth > 0 || type_n.is_reference() || type_n.is_function_pointer();
					const bool wants_address = reference_binding && !is_array_type;
					int size_bits = (is_array_type || is_ptr_or_ref) ? 64 : static_cast<int>(type_n.size_in_bits());
					TempVar result_temp = var_counter.next();
					GlobalLoadOp op;
					op.result.setType(type_n.category());
					op.result.ir_type = toIrType(type_n.type());
					op.result.size_in_bits = SizeInBits{static_cast<int>(size_bits)};
					op.result.value = result_temp;
					op.global_name = effective_name;
					op.is_array = is_array_type || wants_address;
					StringHandle saved_name = op.global_name;
					ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(op), Token()));
					if (is_array_type || wants_address) {
							// handleGlobalLoad emits LEA for an array, so this temp already
							// holds the array's address. Mark it as an address so a reference
							// binding copies the value instead of materialising the temp's
							// own frame slot.
						setTempVarMetadata(result_temp, TempVarMetadata::makeAddressOnly(
							nativeTypeIndex(type_n.type()), SizeInBits{size_bits}, ValueCategory::LValue));
					} else {
						setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(
															LValueInfo(LValueInfo::Kind::Global, saved_name, 0),
															type_n.category(), size_bits));
					}
					ExprResult global_result = makeIdentifierResultFromTypeNode(type_n, size_bits, result_temp, true);
					if (is_array_type || wants_address) {
						global_result.storage = ValueStorage::ContainsAddress;
					}
					return global_result;
				}

				if (fast_sym->is<DeclarationNode>()) {
					const auto& decl_n = fast_sym->as<DeclarationNode>();
					const auto& type_n = decl_n.type_specifier_node();
					if (std::optional<ExprResult> enumerator_constant = tryMakeEnumeratorConstantExpr(type_n, identifier_handle)) {
						return *enumerator_constant;
					}
					if (type_n.is_reference()) {
						return emitReferenceAccessFromAddress(emitGlobalStoredAddressLoad(effective_name, Token()), type_n, sema_.declarationDenotesArrayObject(decl_n),
							context, Token());
					}
					// [expr.mptr.oper]/2 and [expr.unary.op] name the object
					// itself; an lvalue context must not perform an
					// lvalue-to-rvalue conversion through a scalar GlobalLoad.
					// A published named-storage fact replaces the raw designator:
					// lowering emits an explicit address temp for every lvalue consumer.
					if (context == ExpressionContext::LValueAddress && canUseExplicitAddress(type_n, sema_.declarationDenotesArrayObject(decl_n))) {
						return emitPublishedStorageLValue(type_n, sema_.declarationDenotesArrayObject(decl_n));
					}
					const bool is_array_type = sema_.declarationDenotesArrayObject(decl_n);
					const bool wants_address = reference_binding && !is_array_type;
					int size_bits = (type_n.runtime_pointer_depth() > 0 || is_array_type) ? 64 : static_cast<int>(type_n.size_in_bits());
					TempVar result_temp = var_counter.next();
					GlobalLoadOp op;
					op.result.setType(type_n.category());
					op.result.ir_type = toIrType(type_n.type());
					op.result.size_in_bits = SizeInBits{static_cast<int>(size_bits)};
					op.result.value = result_temp;
					op.global_name = effective_name;
					op.is_array = is_array_type || wants_address;
					StringHandle saved_global_name = op.global_name;
					ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(op), Token()));
					if (is_array_type || wants_address) {
							// handleGlobalLoad emits LEA for an array, so this temp already
							// holds the array's address. Mark it as an address so a reference
							// binding copies the value instead of materialising the temp's
							// own frame slot.
						setTempVarMetadata(result_temp, TempVarMetadata::makeAddressOnly(
							nativeTypeIndex(type_n.type()), SizeInBits{size_bits}, ValueCategory::LValue));
					} else {
						setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(
															LValueInfo(LValueInfo::Kind::Global, saved_global_name, 0),
															type_n.category(), size_bits));
					}
					ExprResult global_result = makeIdentifierResultFromTypeNode(type_n, size_bits, result_temp, true);
					if (is_array_type || wants_address) {
						global_result.storage = ValueStorage::ContainsAddress;
					}
					return global_result;
				}
				// Other symbol types (FunctionDeclarationNode, etc.): fall through to cascade
			}
			// Not found by direct lookup: fall through to cascade (handles namespace-scoped globals)
		}
		// Has using override: fall through to cascade for correct qualified name resolution
	}

	auto resolveImplicitMember = [&](TypeIndex owner_type_index, StringHandle member_name)
		-> std::optional<SemanticAnalysis::ResolvedIdentifierMemberInfo> {
		if (auto resolved = sema_.getResolvedIdentifierMember(&identifierNode); resolved.has_value()) {
			return resolved;
		}
		if (auto resolved = FlashCpp::gLazyMemberResolver.resolve(owner_type_index, member_name)) {
			return SemanticAnalysis::ResolvedIdentifierMemberInfo{
				resolved.member,
				resolved.owner_struct,
				resolved.adjusted_offset};
		}
		return std::nullopt;
	};

		// If binding is NonStaticMember, handle member access directly
	if (identifierNode.binding() == IdentifierBinding::NonStaticMember) {
		if (current_lambda_context_.isActive() && current_lambda_context_.has_this_pointer &&
			current_lambda_context_.enclosing_struct_type_index.is_valid()) {
			if (auto result = resolveImplicitMember(current_lambda_context_.enclosing_struct_type_index, var_name_str)) {
				const StructMember* member = result->member;
				if (auto this_ptr = emitLoadThisPointer(Token())) {
					TempVar result_temp = var_counter.next();
					MemberLoadOp member_load;
					member_load.result.value = result_temp;
					const MemberValueLoad loaded = classifyMemberValueLoad(*member);
					applyMemberValueLoad(member_load, *member, loaded);
					member_load.object = *this_ptr;
					member_load.member_name = member->getName();
					member_load.offset = static_cast<int>(result->adjusted_offset);
					member_load.ref_qualifier = ((member->is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member->is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
					member_load.struct_type_info = nullptr;
					member_load.is_pointer_to_member = true;
					ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(member_load), Token()));
					LValueInfo lvalue_info(
						LValueInfo::Kind::Member,
						*this_ptr,
						static_cast<int>(result->adjusted_offset));
					lvalue_info.member_name = member->getName();
					lvalue_info.is_pointer_to_member = true;
					setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(lvalue_info, TypeCategory::Invalid, 0));
					if (context == ExpressionContext::LValueAddress && member->is_reference()) {
						LValueInfo reference_lvalue_info(LValueInfo::Kind::Indirect, result_temp, 0);
						setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(reference_lvalue_info, TypeCategory::Invalid, 0));
					}
					return makeIdentifierResult(member->memberType(), loaded.size_bits, result_temp, loaded.semantic_type, loaded.pointer_depth);
				}
			}
		}

		if (current_struct_name_.isValid()) {
			auto type_it = getTypesByNameMap().find(current_struct_name_);
			if (type_it != getTypesByNameMap().end() && type_it->second->isStruct()) {
				TypeIndex struct_type_index = type_it->second->type_index_;
				if (auto result = resolveImplicitMember(struct_type_index, var_name_str)) {
					const StructMember* member = result->member;
					if (member->is_array) {
						return emitArrayMemberDecay(
							member,
							StringTable::getOrInternStringHandle("this"),
							static_cast<int>(result->adjusted_offset));
					}
					TempVar result_temp = var_counter.next();
					MemberLoadOp member_load;
					member_load.result.value = result_temp;
					const MemberValueLoad loaded = classifyMemberValueLoad(*member);
					applyMemberValueLoad(member_load, *member, loaded);
					member_load.object = StringTable::getOrInternStringHandle("this");
					member_load.member_name = member->getName();
					member_load.offset = static_cast<int>(result->adjusted_offset);
					member_load.ref_qualifier = ((member->is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member->is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
					member_load.struct_type_info = nullptr;
					if (loaded.loads_pointer_value) {
						member_load.is_pointer_to_member = true;
					}
					ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(member_load), Token()));
					LValueInfo lvalue_info(
						LValueInfo::Kind::Member,
						StringTable::getOrInternStringHandle("this"),
						static_cast<int>(result->adjusted_offset));
					lvalue_info.member_name = member->getName();
					lvalue_info.is_pointer_to_member = true;
					setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(lvalue_info, TypeCategory::Invalid, 0));
					if (context == ExpressionContext::LValueAddress && member->is_reference()) {
						LValueInfo reference_lvalue_info(LValueInfo::Kind::Indirect, result_temp, 0);
						setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(reference_lvalue_info, TypeCategory::Invalid, 0));
					}
					return makeIdentifierResult(member->memberType(), loaded.size_bits, result_temp, loaded.semantic_type, loaded.pointer_depth);
				}
			}
		}
	}

	// Check using declarations from local scope FIRST, before local symbol table lookup
	// This handles cases like: using ::globalValue; return globalValue;
	// where globalValue should resolve to the global namespace version even if there's
	// a namespace-scoped version with the same name
	std::optional<ASTNode> symbol;
	bool is_global = false;
	std::optional<StringHandle> resolved_qualified_name;	 // Track the qualified name from using declaration

	if (global_symbol_table_) {
		auto using_declarations = symbol_table.get_current_using_declaration_handles();
		for (const auto& [local_name, target_info] : using_declarations) {
			if (local_name == identifierNode.name()) {
				const auto& [namespace_handle, original_name] = target_info;
				StringHandle original_handle = StringTable::getOrInternStringHandle(original_name);
				resolved_qualified_name = namespace_handle.isGlobal()
											  ? original_handle
											  : gNamespaceRegistry.buildQualifiedIdentifier(namespace_handle, original_handle);

					// Resolve using the global symbol table
				symbol = global_symbol_table_->lookup_qualified(namespace_handle, original_handle);
				if (symbol.has_value()) {
					is_global = true;
					break;
				}
			}
		}
	}

		// If not resolved via using declaration, try local symbol table (for local variables, parameters, etc.)
		// This ensures constructor parameters shadow member variables in initializer expressions
	if (!symbol.has_value()) {
		symbol = symbol_table.lookup(identifierNode.name());
	}

		// If not found locally, try global symbol table (for enum values, global variables, namespace-scoped variables, etc.)
	if (!symbol.has_value() && global_symbol_table_) {
		symbol = global_symbol_table_->lookup(identifierNode.name());
		is_global = symbol.has_value();	// If found in global table, it's a global

			// If still not found, check using directives from local scope in the global symbol table
			// This handles cases like: using namespace X; int y = X_var;
			// where X_var is defined in namespace X
		if (!symbol.has_value()) {
			auto using_directives = symbol_table.get_current_using_directive_handles();
			for (NamespaceHandle ns_handle : using_directives) {
				symbol = global_symbol_table_->lookup_qualified(ns_handle, identifierNode.name());
				if (symbol.has_value()) {
					is_global = true;
					break;
				}
			}
		}

			// If still unresolved, try unqualified lookup through the current namespace chain.
			// This handles unscoped enum enumerators in namespace scope (e.g., memory_order_relaxed in std).
		if (!symbol.has_value() && !current_namespace_stack_.empty()) {
			NamespaceHandle current_ns = buildNamespaceHandleFromStrings(current_namespace_stack_);
			if (current_ns.isValid()) {
				if (auto resolved = global_symbol_table_->lookup_in_namespace_chain(current_ns, identifier_handle); resolved.has_value()) {
					symbol = std::move(resolved->symbol);
					is_global = true;
					resolved_qualified_name = resolved->namespace_handle.isGlobal()
												  ? identifier_handle
												  : gNamespaceRegistry.buildQualifiedIdentifier(resolved->namespace_handle, identifier_handle);
				}
			}
		}

			// If still unresolved, consult namespace-scope using declarations/directives
			// recorded in the global symbol table (e.g. using std::memory_order_relaxed;).
		if (!symbol.has_value()) {
			auto global_using_declarations = global_symbol_table_->get_current_using_declaration_handles();
			for (const auto& [local_name, target_info] : global_using_declarations) {
				if (local_name == identifierNode.name()) {
					const auto& [namespace_handle, original_name] = target_info;
					symbol = global_symbol_table_->lookup_qualified(namespace_handle, original_name);
					if (symbol.has_value()) {
						is_global = true;
						StringHandle original_handle = StringTable::getOrInternStringHandle(original_name);
						resolved_qualified_name = namespace_handle.isGlobal()
													  ? original_handle
													  : gNamespaceRegistry.buildQualifiedIdentifier(namespace_handle, original_handle);
						break;
					}
				}
			}
		}
		if (!symbol.has_value()) {
			auto global_using_directives = global_symbol_table_->get_current_using_directive_handles();
			for (NamespaceHandle ns_handle : global_using_directives) {
				symbol = global_symbol_table_->lookup_qualified(ns_handle, identifierNode.name());
				if (symbol.has_value()) {
					is_global = true;
					resolved_qualified_name = ns_handle.isGlobal()
												  ? identifier_handle
												  : gNamespaceRegistry.buildQualifiedIdentifier(ns_handle, identifier_handle);
					break;
				}
			}
		}
	}

	// Global/namespace storage keeps explicit asm/C-linkage symbols first;
	// otherwise using-declarations and directives resolve to the declaration's
	// canonical data symbol.
	if (symbol.has_value() && is_global) {
		const DeclarationNode* global_decl = get_decl_from_symbol(*symbol);
		const VariableDeclarationNode* global_variable = symbol->get_if<VariableDeclarationNode>();
		const bool explicit_mangled_name = global_decl != nullptr && global_decl->has_mangled_name();
		const bool c_linkage = global_variable != nullptr && global_variable->linkage() == Linkage::C;
		if (explicit_mangled_name) {
			resolved_qualified_name = global_decl->mangled_name_handle();
		} else if (c_linkage) {
			resolved_qualified_name = StringTable::getOrInternStringHandle(global_decl->identifier_token().value());
		} else if (global_variable != nullptr && global_variable->has_variable_template_identity()) {
			const NameMangling::MangledName canonical = NameMangling::tryGenerateCanonicalVariableTemplateDataSymbolName(
				*global_variable, global_variable->declaration().type_specifier_node());
			if (!canonical.empty()) {
				resolved_qualified_name = static_cast<StringHandle>(canonical);
			}
		} else if (global_decl != nullptr && (symbol->is<DeclarationNode>() || symbol->is<VariableDeclarationNode>())) {
			const NameMangling::MangledName canonical = NameMangling::tryGenerateCanonicalNamespaceDataSymbolName(*global_decl, global_decl->type_specifier_node());
			if (!canonical.empty()) {
				resolved_qualified_name = static_cast<StringHandle>(canonical);
			}
		}
	}

		// Only check if it's a member variable if NOT found in symbol tables
		// This gives priority to parameters and local variables over member variables
		// Skip this for [*this] lambdas - they need to access through __copy_this instead
		// Also check that we're not in a lambda context where this would be an enclosing struct member
	if (!symbol.has_value() && current_struct_name_.isValid() &&
		!isInCopyThisLambda() && !current_lambda_context_.isActive()) {
			// Look up the struct type
		auto type_it = getTypesByNameMap().find(current_struct_name_);
		if (type_it != getTypesByNameMap().end() && type_it->second->isStruct()) {
			TypeIndex struct_type_index = type_it->second->type_index_;
			const StructTypeInfo* struct_info = type_it->second->getStructInfo();
			if (struct_info) {
					// Check if this identifier is a member of the struct
				auto result = FlashCpp::gLazyMemberResolver.resolve(struct_type_index, var_name_str);
				if (result) {
					const StructMember* member = result.member;
						// This is a member variable access - generate MemberAccess IR with implicit 'this'
					TempVar result_temp = var_counter.next();
					MemberLoadOp member_load;
					member_load.result.value = result_temp;
					const MemberValueLoad loaded = classifyMemberValueLoad(*member);
					applyMemberValueLoad(member_load, *member, loaded);
					member_load.object = StringTable::getOrInternStringHandle("this");  // implicit this pointer
					member_load.member_name = member->getName();
					member_load.offset = static_cast<int>(result.adjusted_offset);
					member_load.ref_qualifier = ((member->is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member->is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
					member_load.struct_type_info = nullptr;
					if (loaded.loads_pointer_value) {
						member_load.is_pointer_to_member = true;
					}
					ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(member_load), Token()));

						// Mark as lvalue with member metadata for unified assignment handler
					LValueInfo lvalue_info(
						LValueInfo::Kind::Member,
						StringTable::getOrInternStringHandle("this"),
						static_cast<int>(result.adjusted_offset));
					lvalue_info.member_name = member->getName();
					lvalue_info.is_pointer_to_member = true;
					setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(lvalue_info, TypeCategory::Invalid, 0));
					if (context == ExpressionContext::LValueAddress && member->is_reference()) {
						LValueInfo reference_lvalue_info(
							LValueInfo::Kind::Indirect,
							result_temp,
							0);
						setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(reference_lvalue_info, TypeCategory::Invalid, 0));
					}

					return makeIdentifierResult(member->memberType(), loaded.size_bits, result_temp, loaded.semantic_type, loaded.pointer_depth);
				}

					// Check if this identifier is a static member
				const StructStaticMember* static_member = struct_info->findStaticMember(var_name_str);
				if (static_member) {
						// This is a static member access - generate GlobalLoad IR
					const NameMangling::MangledName canonical_static_name =
						NameMangling::tryGenerateCanonicalDataMemberSymbolName(*struct_info, *static_member);
					auto qualified_name = canonical_static_name.empty()
						? StringTable::getOrInternStringHandle(StringBuilder().append(current_struct_name_).append("::"sv).append(var_name_str))
						: static_cast<StringHandle>(canonical_static_name);

					int member_size_bits = static_cast<int>(static_member->size * 8);
					if (member_size_bits == 0) {
						member_size_bits = queryConcreteAliasResolvedStaticMemberSizeBits(*static_member);
					}

					// A static object of aggregate type is represented by its
					// address, like any other global object. A scalar GlobalLoad
					// would truncate it before a member access can use the layout.
					bool static_member_is_aggregate = static_member->is_array ||
						(static_member->pointer_depth == 0 && is_struct_type(static_member->type_index.category()));
					if (!static_member_is_aggregate && static_member->canonical_type_id) {
						const CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
						const CanonicalTypeKind kind = canonical_types.node(
							canonical_types.withoutTopLevelQualifiers(static_member->canonical_type_id)).kind;
						static_member_is_aggregate = kind == CanonicalTypeKind::Record ||
							kind == CanonicalTypeKind::TemplateSpecialization || kind == CanonicalTypeKind::Array;
					}
					if ((context == ExpressionContext::LValueAddress || static_member_is_aggregate) && !static_member->is_reference()) {
						TypeIndex type_index = (is_struct_type(static_member->type_index.category())) ? static_member->type_index : TypeIndex{};
						return makeExprResult(
							type_index.withCategory(static_member->memberType()),
							SizeInBits{member_size_bits},
							IrOperand{qualified_name},
							PointerDepth{},
							ValueStorage::ContainsData);
					}

					TempVar result_temp = var_counter.next();
					GlobalLoadOp op;
					op.result.setType(static_member->type_index.category());
					op.result.ir_type = toIrType(static_member->memberType());
					op.result.size_in_bits = SizeInBits{static_cast<int>(member_size_bits)};
					op.result.value = result_temp;
					op.global_name = qualified_name;
					ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(op), Token()));

						// Preserve static-storage lvalue metadata so reference returns and
						// compound assignments can recover the backing global address.
					setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(
												LValueInfo(LValueInfo::Kind::Global, qualified_name, 0),
												static_member->type_index.category(), member_size_bits));

					TypeIndex type_index = (is_struct_type(static_member->type_index.category())) ? static_member->type_index : TypeIndex{};
					return makeIdentifierResult(static_member->memberType(), member_size_bits, result_temp, type_index);
				}
			}
		}
	}
		// If still not found and we're in a struct, check nested enum enumerators
		// Unscoped enums declared inside a class make their enumerators accessible in the class scope
		// Only search enums tracked as nested within the current struct to avoid
		// incorrectly resolving enumerators from unrelated structs.
	if (!symbol.has_value() && current_struct_name_.isValid()) {
		auto type_it = getTypesByNameMap().find(current_struct_name_);
		if (type_it != getTypesByNameMap().end() && type_it->second->isStruct()) {
			const StructTypeInfo* struct_info = type_it->second->getStructInfo();
			if (struct_info) {
				StringHandle id_handle = StringTable::getOrInternStringHandle(identifierNode.name());
				for (TypeIndex enum_idx : struct_info->getNestedEnumIndices()) {
					if (const TypeInfo* enum_type_info = tryGetTypeInfo(enum_idx)) {
						const EnumTypeInfo* enum_info = enum_type_info->getEnumInfo();
						if (enum_info && !enum_info->is_scoped) {
							if (std::optional<ExprResult> enumerator_constant = tryMakeEnumeratorConstantExpr(*enum_info, id_handle)) {
								return *enumerator_constant;
							}
						}
					}
				}
			}
		}
	}
	if (!symbol.has_value() && global_symbol_table_ && !current_namespace_stack_.empty()) {
		NamespaceHandle current_ns = buildNamespaceHandleFromStrings(current_namespace_stack_);
		if (current_ns.isValid()) {
			struct StaticMemberNamespaceMatch {
				const TypeInfo* owner_type = nullptr;
				const StructStaticMember* static_member = nullptr;
			};
			std::optional<StaticMemberNamespaceMatch> unique_match;
			std::unordered_set<const TypeInfo*> visited_type_infos;

			for (NamespaceHandle search_ns = current_ns; search_ns.isValid(); search_ns = search_ns.isGlobal() ? NamespaceHandle{} : gNamespaceRegistry.getParent(search_ns)) {
				for (const auto& [_, type_info] : getTypesByNameMap()) {
					if (!type_info) {
						continue;
					}
					if (type_info->namespaceHandle() != search_ns) {
						continue;
					}
					if (!visited_type_infos.insert(type_info).second) {
						continue;
					}
					const StructTypeInfo* struct_info = type_info->getStructInfo();
					if (!struct_info) {
						continue;
					}
					const StructStaticMember* static_member = struct_info->findStaticMember(var_name_str);
					if (!static_member) {
						continue;
					}
					if (unique_match.has_value()) {
						unique_match.reset();
						search_ns = NamespaceHandle{};
						break;
					}
					unique_match = StaticMemberNamespaceMatch{type_info, static_member};
				}
				if (unique_match.has_value() || !search_ns.isValid() || search_ns.isGlobal()) {
					break;
				}
			}

			if (unique_match.has_value()) {
				const NameMangling::MangledName canonical_static_name = NameMangling::tryGenerateCanonicalDataMemberSymbolName(
					*unique_match->owner_type, *unique_match->static_member, NameMangling::tryGetStaticMemberDeclaredTypeSyntax(*unique_match->static_member));
				StringHandle qualified_name;
				if (!canonical_static_name.empty()) {
					qualified_name = static_cast<StringHandle>(canonical_static_name);
				} else {
					qualified_name = StringTable::getOrInternStringHandle(StringBuilder()
						.append(StringTable::getStringView(unique_match->owner_type->name())).append("::").append(identifierNode.name()).commit());
				}
				int member_size_bits = static_cast<int>(unique_match->static_member->size * 8);
				if (member_size_bits == 0) {
					member_size_bits = queryConcreteAliasResolvedStaticMemberSizeBits(*unique_match->static_member);
				}

				if (context == ExpressionContext::LValueAddress && !unique_match->static_member->is_reference()) {
					TypeIndex type_index = (is_struct_type(unique_match->static_member->type_index.category())) ? unique_match->static_member->type_index : TypeIndex{};
					return makeExprResult(
						type_index.withCategory(unique_match->static_member->memberType()),
						SizeInBits{member_size_bits},
						IrOperand{qualified_name},
						PointerDepth{},
						ValueStorage::ContainsData);
				}

				TempVar result_temp = var_counter.next();
				GlobalLoadOp op;
				op.result.setType(unique_match->static_member->type_index.category());
				op.result.ir_type = toIrType(unique_match->static_member->memberType());
				op.result.size_in_bits = SizeInBits{member_size_bits};
				op.result.value = result_temp;
				op.global_name = qualified_name;
				ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(op), Token()));
				setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(
												LValueInfo(LValueInfo::Kind::Global, qualified_name, 0),
												unique_match->static_member->type_index.category(), member_size_bits));

				TypeIndex type_index = (is_struct_type(unique_match->static_member->type_index.category())) ? unique_match->static_member->type_index : TypeIndex{};
				return makeIdentifierResult(unique_match->static_member->memberType(), member_size_bits, result_temp, type_index);
			}
		}
	}
	if (!symbol.has_value()) {
		if (auto static_member_function_address =
				tryEmitCurrentStructStaticMemberFunctionAddress(
					StringTable::getOrInternStringHandle(identifierNode.name()),
					Token());
			static_member_function_address.has_value()) {
			return *static_member_function_address;
		}

		FLASH_LOG(Codegen, Error, "Symbol '", identifierNode.name(), "' not found in symbol table during code generation");
		FLASH_LOG(Codegen, Error, "  Current function: ", current_function_name_);
		FLASH_LOG(Codegen, Error, "  Current struct: ", current_struct_name_);
		throw InternalError("Expected symbol '" + std::string(identifierNode.name()) + "' to exist in code generation");
		return ExprResult{};
	}

	// Frame name of the resolved declaration. Parameters, `this`, globals and
	// other non-local entities keep their spelling; a local that shadows an
	// outer declaration of the same spelling names its own frame instead.
	const VariableKey identifier_frame_name = variableKeyForSymbol(*symbol, identifier_handle);

	if (symbol->is<DeclarationNode>()) {
		const auto& decl_node = symbol->as<DeclarationNode>();
		const auto& type_node = decl_node.type_specifier_node();

			// Check if this is an enum value (enumerator constant)
			// IMPORTANT: References and pointers to enum are VARIABLES, not enumerator constants
			// Only non-reference, non-pointer enum-typed identifiers CAN BE enumerators
			// We must verify the identifier actually exists as an enumerator before treating it as a constant
		if (std::optional<ExprResult> enumerator_constant = tryMakeEnumeratorConstantExpr(
				type_node,
				StringTable::getOrInternStringHandle(identifierNode.name()))) {
			return *enumerator_constant;
		}

			// Check if this is a global variable
		if (is_global) {
			StringHandle effective_global_name;
				// If we resolved this via a using declaration, use the resolved qualified name
				// Otherwise, check if this global has a mangled name (e.g., anonymous namespace variable)
			if (resolved_qualified_name.has_value()) {
				effective_global_name = *resolved_qualified_name;
			} else {
					// Phase 4: Using StringHandle for lookup
				StringHandle simple_name_handle = StringTable::getOrInternStringHandle(identifierNode.name());
				auto it = global_variable_names_.find(simple_name_handle);
				effective_global_name = (it != global_variable_names_.end()) ? it->second : StringTable::getOrInternStringHandle(identifierNode.name());
			}
			if (type_node.is_reference()) {
				return emitReferenceAccessFromAddress(emitGlobalStoredAddressLoad(effective_global_name, Token()), type_node,
					sema_.declarationDenotesArrayObject(decl_node), context, Token());
			}
			// The cascade path must honour the same published fact as the fast
			// path; a value load has no authority to name the global's storage.
			if (context == ExpressionContext::LValueAddress && canUseExplicitAddress(type_node, sema_.declarationDenotesArrayObject(decl_node))) {
				return emitPublishedStorageLValue(type_node, sema_.declarationDenotesArrayObject(decl_node));
			}
				// Generate GlobalLoad IR instruction
			TempVar result_temp = var_counter.next();
				// For arrays, result is a pointer (64-bit address)
			const bool is_array_type = sema_.declarationDenotesArrayObject(decl_node);
			int size_bits = (type_node.runtime_pointer_depth() > 0 || is_array_type) ? 64 : static_cast<int>(type_node.size_in_bits());
			GlobalLoadOp op;
			op.result.setType(type_node.category());
			op.result.ir_type = toIrType(type_node.type());
			op.result.size_in_bits = SizeInBits{static_cast<int>(size_bits)};
			op.result.value = result_temp;
			op.global_name = effective_global_name;

			op.is_array = is_array_type;	 // Arrays need LEA to get address
			StringHandle saved_global_name = op.global_name;
			ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(op), Token()));
			if (is_array_type) {
					// handleGlobalLoad emits LEA for an array, so this temp already
					// holds the array's address. Mark it as an address so a reference
					// binding copies the value instead of materialising the temp's own
					// frame slot.
				setTempVarMetadata(result_temp, TempVarMetadata::makeAddressOnly(
					nativeTypeIndex(type_node.type()), SizeInBits{size_bits}, ValueCategory::LValue));
			} else {
				setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(
													LValueInfo(LValueInfo::Kind::Global, saved_global_name, 0),
													type_node.category(), size_bits));
			}

				// Return the temp variable that will hold the loaded value
				// For pointers and arrays, return 64 bits (pointer size)
				// Include type_index for struct types
			ExprResult global_result = makeIdentifierResultFromTypeNode(type_node, size_bits, result_temp, true);
			if (is_array_type) {
				global_result.storage = ValueStorage::ContainsAddress;
			}
			return global_result;
		}

			// Check if this is a reference parameter - if so, we need to dereference it
			// EXCEPT for array references, where the reference IS the array pointer
			// IMPORTANT: When context is LValueAddress (e.g., LHS of assignment), DON'T dereference - return the parameter name directly
			//
			// NOTE: This handles both reference PARAMETERS and local reference VARIABLES (like structured binding references)
			// The distinction is:
			// - Reference parameters: stored in VariableDeclOp with is_reference=true during code generation
			// - Local reference variables: created with DeclarationNode that has reference TypeSpecifierNode
		if (type_node.is_reference()) {
				// A local reference, reference parameter, and namespace-scope
				// reference all store the referent's address in one word. Array
				// referents expose that address directly; scalar referents
				// dereference it, and LValueAddress yields an indirect lvalue.
			return emitReferenceAccessFromAddress(toVariableBase(identifier_frame_name), type_node, sema_.declarationDenotesArrayObject(decl_node), context, Token());
		}

			// Regular local variable
			// Use helper function to calculate size_bits with proper fallback handling
		int size_bits = calculateIdentifierSizeBits(type_node, decl_node.is_array(), identifierNode.name());

			// Lower non-pointer variables to their runtime representation. For enums
			// this produces the underlying integer type/size while preserving
			// semantic type metadata separately via type_index below.
		assert(type_node.runtime_pointer_depth() <= static_cast<size_t>(std::numeric_limits<int>::max()) &&
			   "Pointer depth exceeds maximum int value for PointerDepth construction");
		PointerDepth identifier_pointer_depth{static_cast<int>(type_node.runtime_pointer_depth())};
		TypeCategory return_type = getRuntimeValueType(type_node.type_index(), identifier_pointer_depth);
		size_bits = getRuntimeValueSizeBits(
			type_node.type_index(),
			size_bits,
			identifier_pointer_depth);

			// For the 4th element:
			// - For struct types, ALWAYS return type_index (even if it's a pointer to struct)
			// - For enum types, return type_index to preserve type information
			// - For non-struct/enum pointer types, return pointer_depth
			// - Otherwise return 0
			// Guard with is_valid() so primitive typedefs (Type::UserDefined but
			// no struct/enum info) don't propagate a stale type_index.
		TypeIndex type_index = (carriesSemanticTypeIndex(type_node.type()) && type_node.type_index().is_valid())
								   ? type_node.type_index()
								   : TypeIndex{};
			// Enums are scalar (carry pointer_depth like integers), while structs
			// use type_index for layout and zero pointer_depth here.
		PointerDepth pointer_depth{isIrStructType(toIrType(type_node.type()))
									   ? 0
									   : static_cast<int>(type_node.runtime_pointer_depth())};
		ExprResult result = makeIdentifierResult(return_type, size_bits, toIrOperand(identifier_frame_name), type_index, pointer_depth);
		if (type_node.is_member_object_pointer_type()) {
			result.ir_type = IrType::MemberObjectPointer;
		}
		return result;
	}

		// Check if it's a VariableDeclarationNode
	if (symbol->is<VariableDeclarationNode>()) {
		const auto& var_decl_node = symbol->as<VariableDeclarationNode>();
		const auto& decl_node = var_decl_node.declaration();
		const auto& type_node = decl_node.type_specifier_node();

			// Check if this is actually a global variable
		if (is_global) {
			// The cascade path must honour the same published fact as the fast
			// path; a value load has no authority to name the global's storage.
			if (context == ExpressionContext::LValueAddress && canUseExplicitAddress(type_node, sema_.declarationDenotesArrayObject(decl_node))) {
				return emitPublishedStorageLValue(type_node, sema_.declarationDenotesArrayObject(decl_node));
			}
				// This is a global variable - generate GlobalLoad
			TempVar result_temp = var_counter.next();
				// For arrays, pointers, and references, result is a pointer (64-bit address)
			const bool is_array_type = sema_.declarationDenotesArrayObject(decl_node);
			bool is_ptr_or_ref = type_node.runtime_pointer_depth() > 0 || type_node.is_reference() || type_node.is_function_pointer();
			int size_bits = (is_array_type || is_ptr_or_ref) ? 64 : static_cast<int>(type_node.size_in_bits());
			GlobalLoadOp op;
			op.result.setType(type_node.category());
			op.result.ir_type = toIrType(type_node.type());
			op.result.size_in_bits = SizeInBits{static_cast<int>(size_bits)};
			op.result.value = result_temp;

				// If we resolved this via a using declaration, use the resolved qualified name
				// Otherwise, check if this global has a mangled name (e.g., anonymous namespace variable)
			if (resolved_qualified_name.has_value()) {
				op.global_name = *resolved_qualified_name;
			} else {
					// Phase 4: Using StringHandle for lookup
				StringHandle simple_name_handle = StringTable::getOrInternStringHandle(identifierNode.name());
				auto it = global_variable_names_.find(simple_name_handle);
				if (it != global_variable_names_.end()) {
					op.global_name = it->second;	 // Use mangled StringHandle
				} else {
					op.global_name = StringTable::getOrInternStringHandle(identifierNode.name());  // Use simple name as StringHandle
				}
			}

			op.is_array = is_array_type;	 // Arrays need LEA to get address
			StringHandle saved_global_name = op.global_name;	 // save before move
			ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(op), Token()));

				// Register Global lvalue metadata so compound assignments (+=, -=, etc.) can write back
			if (is_array_type) {
					// handleGlobalLoad emits LEA for an array, so this temp already
					// holds the array's address. Mark it as an address so a reference
					// binding copies the value instead of materialising the temp's own
					// frame slot.
				setTempVarMetadata(result_temp, TempVarMetadata::makeAddressOnly(
					nativeTypeIndex(type_node.type()), SizeInBits{size_bits}, ValueCategory::LValue));
			} else {
				setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(
													LValueInfo(LValueInfo::Kind::Global, saved_global_name, 0),
													type_node.category(), size_bits));
			}

				// Return the temp variable that will hold the loaded value
				// Include type_index for struct types
			ExprResult global_result = makeIdentifierResultFromTypeNode(type_node, size_bits, result_temp, true);
			if (is_array_type) {
				global_result.storage = ValueStorage::ContainsAddress;
			}
			return global_result;
		} else {
				// This is a local variable

				// Check if this is a reference variable - if so, we need to dereference it
				// Reference variables (both lvalue & and rvalue &&) hold an address, and we need to load the value from that address
				// EXCEPT for array references, where the reference IS the array pointer
			if (type_node.is_reference()) {
				FLASH_LOG_FORMAT(Codegen, Debug, "VariableDecl reference '{}': context={}",
								 identifierNode.name(), context == ExpressionContext::LValueAddress ? "LValueAddress" : "Load");

				// For references to arrays (e.g., int (&arr)[3]), the reference variable
				// already holds the array address directly. We don't dereference it.
				// Array extents can live on either the declaration node or the type node,
				// so check both representations before treating this like an ordinary
				// reference value. Non-projectable ordered referents such as
				// int (* (&)[N])[M] only expose their outer array on the ordered spine.
				if (sema_.declarationDenotesArrayObject(decl_node)) {
						// Return the array reference as a 64-bit pointer
					return makeExprResult(nativeTypeIndex(type_node.type()), SizeInBits{POINTER_SIZE_BITS}, toIrOperand(identifier_frame_name), PointerDepth{}, ValueStorage::ContainsData);
				}

					// For LValueAddress context (assignment LHS), we need to treat the reference variable
					// as an indirect lvalue (pointer that needs dereferencing for stores)
				if (context == ExpressionContext::LValueAddress) {
					FLASH_LOG_FORMAT(Codegen, Debug, "VariableDecl reference '{}': Creating addr_temp for LValueAddress", identifierNode.name());
					TypeCategory pointee_type = type_node.type();
					int pointee_size = requireConcreteAliasResolvedCodegenSizeBits(type_node, "reference variable lvalue lowering");

						// The reference variable holds a pointer address
						// We need to load it into a temp and mark it with Indirect LValue metadata
					TempVar addr_temp = var_counter.next();
					IrValue var_handle = toIrValue(identifier_frame_name);

						// Use AssignmentOp to copy the pointer value to a temp
					AssignmentOp assign_op;
					assign_op.result = addr_temp;
					assign_op.lhs = withStorage(
						makeTypedValue(pointee_type, SizeInBits{64}, addr_temp),
						ValueStorage::ContainsAddress);
					assign_op.rhs = withStorage(
						makeTypedValue(pointee_type, SizeInBits{64}, var_handle),
						ValueStorage::ContainsAddress);
					assign_op.is_pointer_store = false;
					assign_op.dereference_rhs_references = false;  // Don't dereference - just copy the pointer!
					assign_op.propagate_rhs_address_metadata = true;
					ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), Token()));

						// Mark the temp with Indirect LValue metadata
						// This tells the assignment handler to use DereferenceStore
					LValueInfo lvalue_info(
						LValueInfo::Kind::Indirect,
						addr_temp,  // The temp holding the pointer address
						0  // offset is 0 for dereference
					);
					setTempVarMetadata(addr_temp, TempVarMetadata::makeLValue(lvalue_info, TypeCategory::Invalid, 0));

					TypeIndex type_index = preserveSemanticTypeIndex(pointee_type, type_node.type_index());
					return makeExprResult(type_index.withCategory(pointee_type), SizeInBits{pointee_size}, IrOperand{addr_temp},
						PointerDepth{static_cast<int>(type_node.runtime_pointer_depth())}, ValueStorage::ContainsAddress);
				}

					// For Load context (reading the value), dereference to get the value

				TypeCategory pointee_type = type_node.type();
				int pointee_size = requireConcreteAliasResolvedCodegenSizeBits(type_node, "reference variable load lowering");

				// Same reference-depth rule as parameter loads: a referenced pointer
				// stays a pointer. Depth 1 would load a float/double pointee instead.
				assert(type_node.runtime_pointer_depth() <= static_cast<size_t>(std::numeric_limits<int>::max()) &&
					"Pointer depth exceeds maximum int value for PointerDepth construction");
				const int referenced_pointer_depth = static_cast<int>(type_node.runtime_pointer_depth());
				TempVar result_temp = emitDereference(pointee_type, pointee_size, referenced_pointer_depth + 1,
													  toIrValue(identifier_frame_name));

					// Mark as lvalue with ReferenceDeref metadata for unified assignment handler
					// ReferenceDeref (vs plain Indirect) signals downstream code that the base is a C++ reference variable.
				LValueInfo lvalue_info(
					LValueInfo::Kind::ReferenceDeref,
					toVariableBase(identifier_frame_name),	 // The reference variable name
					0  // offset is 0 for simple dereference
				);
				setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(lvalue_info, TypeCategory::Invalid, 0));

				TypeIndex type_index = preserveSemanticTypeIndex(type_node.type(), type_node.type_index());
				const PointerDepth result_pointer_depth{isIrStructType(toIrType(type_node.type())) ? 0 : referenced_pointer_depth};
				return makeIdentifierResult(pointee_type, pointee_size, result_temp, type_index, result_pointer_depth);
			}

				// Regular local variable (not a reference) - return variable name.
			int size_bits = calculateIdentifierSizeBits(type_node, decl_node.is_array(), identifierNode.name());
			TypeCategory result_type = resolveCodegenTypeCategory(type_node, "identifier lowering");
			TypeIndex result_type_index = type_node.type_index();

				// For the 4th element:
				// - For struct types, ALWAYS return type_index (even if it's a pointer to struct)
				// - For non-struct pointer types, return pointer_depth
				// - Otherwise return 0
			ExprResult result = makeIdentifierResult(
				result_type,
				size_bits,
				toIrOperand(identifier_frame_name),
				carriesSemanticTypeIndex(result_type)
					? result_type_index
					: TypeIndex{},
				PointerDepth{isIrStructType(toIrType(result_type))
								 ? 0
								 : static_cast<int>(type_node.runtime_pointer_depth())});
			if (type_node.is_member_object_pointer_type()) {
				result.ir_type = IrType::MemberObjectPointer;
			}
			return result;
		}
	}

		// Check if it's a FunctionDeclarationNode (function name used as value)
	if (symbol->is<FunctionDeclarationNode>()) {
		return emitFunctionAddress(symbol->as<FunctionDeclarationNode>(), StringTable::getOrInternStringHandle(identifierNode.name()), Token{});
	}

		// Check if it's a TemplateVariableDeclarationNode (variable template)
	if (symbol->is<TemplateVariableDeclarationNode>()) {
			// Variable template without instantiation - should not reach codegen
			// The parser should have instantiated it already
		throw InternalError("Uninstantiated variable template in codegen");
		return ExprResult{};
	}

		// If we get here, the symbol is not a known type
	FLASH_LOG(Codegen, Error, "Unknown symbol type for identifier '", identifierNode.name(), "'");
	throw InternalError("Identifier is not a DeclarationNode");
	return ExprResult{};
}

ExprResult AstToIr::generateQualifiedIdentifierIr(const QualifiedIdentifierNode& qualifiedIdNode,
												  ExpressionContext context) {
	auto emitQualifiedGlobalLoad = [&](const TypeSpecifierNode& type_node, bool is_array_decl) -> ExprResult {
		// Sema publishes the named storage for this expression. Lowering reads
		// that fact rather than choosing between a spelling designator and a
		// loaded designator by syntax; no fact means no authority to name it.
		const auto addressability = sema_.expressionAddressability(&qualifiedIdNode);
		if (!addressability.has_value() || !addressability->storage_name.isValid()) {
			const std::string message(StringBuilder().append("qualified identifier lowering has no published addressability for '"sv)
				.append(qualifiedIdNode.name()).append("'"sv).commit());
			throw InternalError(message);
		}
		const StringHandle global_name = addressability->storage_name;
		if (type_node.is_reference()) {
			return emitReferenceAccessFromAddress(emitGlobalStoredAddressLoad(global_name, Token()), type_node, is_array_decl || sema_.typeDenotesArrayObject(type_node),
				context, Token());
		}
		const bool is_array_type = is_array_decl || sema_.typeDenotesArrayObject(type_node) || orderedDeclaratorIsArrayObject(type_node);
		// An aggregate record object is named by its address. A scalar GlobalLoad
		// would truncate it before a member access or virtual call can use it.
		if (!is_array_type && type_node.runtime_pointer_depth() == 0 && !type_node.has_ordered_declarator() &&
			is_struct_type(type_node.category())) {
			return makeExprResult(type_node.type_index(), SizeInBits{static_cast<int>(type_node.size_in_bits())},
				IrOperand{global_name}, PointerDepth{}, ValueStorage::ContainsData);
		}
		if (type_node.has_ordered_declarator() &&
			type_node.runtime_pointer_depth() == 0 &&
			!type_node.is_reference() &&
			!type_node.is_member_function_pointer() &&
			!type_node.is_member_object_pointer_type() &&
			!orderedDeclaratorIsArrayObject(type_node)) {
			// Ordered pointer objects lower as pointer-sized values; ordered
			// member pointers lower as fixed-size scalars. Ordered array/callable
			// objects stay fail-closed. Ordered references keep address-sized
			// storage.
			type_node.require_legacy_declarator_projection(
				"qualified identifier IR lowering");
		}
		TempVar result_temp = var_counter.next();
		const size_t runtime_pointer_depth = type_node.runtime_pointer_depth();
		const bool ordered_pointer =
			!type_node.ordered_declarator_has_legacy_projection();
		const bool is_ptr_or_ref = runtime_pointer_depth > 0 || type_node.is_reference() || type_node.is_function_pointer();
		const int size_bits = (is_array_type || is_ptr_or_ref) ? 64 : static_cast<int>(type_node.size_in_bits());
		GlobalLoadOp op;
		op.result.setType(type_node.category());
		op.result.ir_type = toIrType(type_node.type());
		op.result.size_in_bits = SizeInBits{size_bits};
		op.result.value = result_temp;
		op.global_name = global_name;
		op.is_array = is_array_type;
		ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(op), Token()));
		ValueStorage storage = ValueStorage::ContainsData;
		if (is_array_type) {
			// handleGlobalLoad emits LEA for an array, so this temp already holds
			// the array's address. Mark it so array-to-pointer decay reuses that
			// address instead of materializing the temp's own frame slot.
			setTempVarMetadata(result_temp, TempVarMetadata::makeAddressOnly(nativeTypeIndex(type_node.type()), SizeInBits{size_bits}, ValueCategory::LValue));
			storage = ValueStorage::ContainsAddress;
		} else {
			setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(LValueInfo(LValueInfo::Kind::Global, global_name, 0), type_node.category(), size_bits));
		}
		TypeIndex type_index = (type_node.category() == TypeCategory::Struct) ? type_node.type_index() : nativeTypeIndex(type_node.type());
		const PointerDepth pointer_depth{ordered_pointer ? static_cast<int>(runtime_pointer_depth) : 0};
		return makeExprResult(type_index, SizeInBits{size_bits}, IrOperand{result_temp}, pointer_depth, storage);
	};

		// First preserve the legacy local enum-class lookup path.  Function-local
		// enum types can collide by name in getTypesByNameMap(), so codegen must
		// still prefer the local symbol-table TypeIndex before consulting sema's
		// broader qualified-identifier metadata.
	NamespaceHandle ns_handle = qualifiedIdNode.namespace_handle();
	if (!ns_handle.isGlobal()) {
			// The struct/enum name is the last namespace component (the name of the namespace handle)
		std::string_view struct_or_enum_name = gNamespaceRegistry.getName(ns_handle);

			// Could be EnumName::EnumeratorName
			// Check the codegen-local symbol table first before getTypesByNameMap().
			// getTypesByNameMap() uses unordered_map::emplace which is a no-op on duplicate
			// keys, so when two functions define `enum class Priority`, the second
			// function's TypeInfo is never registered under "Priority" — it always
			// resolves to the first function's TypeInfo.
			// visitEnumDeclarationNode inserts the correct TypeInfo (via TypeIndex
			// stored in the AST node at parse time) into the local symbol table,
			// so we must prefer that over the global getTypesByNameMap() lookup.
		const TypeInfo* scoped_enum_type_info = nullptr;
		{
			const std::optional<ASTNode> local_sym = symbol_table.lookup(struct_or_enum_name);
			if (local_sym && local_sym->is<DeclarationNode>()) {
				const auto& decl = local_sym->as<DeclarationNode>();
				{
					const auto& ts = decl.type_specifier_node();
					if (ts.category() == TypeCategory::Enum)
						scoped_enum_type_info = tryGetTypeInfo(ts.type_index());
				}
			}
		}
		if (!scoped_enum_type_info) {
			auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(struct_or_enum_name));
			if (type_it != getTypesByNameMap().end() && type_it->second->isEnum())
				scoped_enum_type_info = type_it->second;
		}
		if (scoped_enum_type_info) {
			const EnumTypeInfo* enum_info = scoped_enum_type_info->getEnumInfo();
			if (enum_info) {
					// Qualified enum access is valid for both scoped and unscoped enums.
				long long enum_value = enum_info->getEnumeratorValue(StringTable::getOrInternStringHandle(qualifiedIdNode.name()));
					// Return the enum value as a constant
				return makeExprResult(nativeTypeIndex(enum_info->underlying_type), enum_info->underlying_size, static_cast<unsigned long long>(enum_value), PointerDepth{}, ValueStorage::ContainsData);
			}
		}

		if (auto resolved = sema_.getResolvedQualifiedIdentifier(&qualifiedIdNode); resolved.has_value()) {
				switch (resolved->kind) {
					case SemanticAnalysis::ResolvedQualifiedIdentifierInfo::Kind::EnumConstant:
						return makeExprResult(
							nativeTypeIndex(resolved->constant_type),
							resolved->constant_size,
							resolved->constant_value,
							PointerDepth{},
							ValueStorage::ContainsData);
					case SemanticAnalysis::ResolvedQualifiedIdentifierInfo::Kind::Symbol:
						if (resolved->symbol.is<DeclarationNode>()) {
							const auto& decl_node = resolved->symbol.as<DeclarationNode>();
							const auto& type_node = decl_node.type_specifier_node();
							if (resolved->is_global) {
								return emitQualifiedGlobalLoad(type_node, decl_node.is_array());
							}
							TypeIndex type_index = (type_node.category() == TypeCategory::Struct) ? type_node.type_index() : nativeTypeIndex(type_node.type());
							return makeExprResult(type_index, SizeInBits{static_cast<int>(type_node.size_in_bits())}, IrOperand{StringTable::getOrInternStringHandle(qualifiedIdNode.name())}, PointerDepth{}, ValueStorage::ContainsData);
						}
						if (resolved->symbol.is<VariableDeclarationNode>()) {
							const auto& decl_node = resolved->symbol.as<VariableDeclarationNode>().declaration_node().as<DeclarationNode>();
							const auto& type_node = decl_node.type_specifier_node();
							return emitQualifiedGlobalLoad(type_node, decl_node.is_array());
						}
						if (resolved->symbol.is<FunctionDeclarationNode>()) {
							return emitFunctionAddress(resolved->symbol.as<FunctionDeclarationNode>(),
								qualifiedIdNode.identifier_token().handle(), qualifiedIdNode.identifier_token());
						}
						break;
					case SemanticAnalysis::ResolvedQualifiedIdentifierInfo::Kind::StaticMember:
						if (resolved->storage_name.isValid() &&
							!resolved->type.is_reference() &&
							resolved->type.category() != TypeCategory::Struct) {
							return emitQualifiedGlobalLoad(resolved->type, resolved->type.is_array());
						}
						break;
					case SemanticAnalysis::ResolvedQualifiedIdentifierInfo::Kind::NonStaticDataMember:
						// A non-static data member is only named as a value through
						// `&Class::member`; the address-of path handles that form, so
						// a plain qualified-id value has no lowering here.
						break;
					case SemanticAnalysis::ResolvedQualifiedIdentifierInfo::Kind::MemberFunction:
						if (resolved->is_static_member_function && resolved->member_function != nullptr) {
							return emitFunctionAddress(
								*resolved->member_function, qualifiedIdNode.identifier_token().handle(), qualifiedIdNode.identifier_token());
						}
						break;
				}
			}

			// Check if this is a static member access (e.g., StructName::static_member or ns::StructName::static_member)
			// For nested types (depth > 1), try fully qualified name FIRST to avoid ambiguity
			// This handles member template specializations like MakeUnsigned::List_int_char
		auto struct_type_it = getTypesByNameMap().end();

		if (gNamespaceRegistry.getDepth(ns_handle) > 1) {
			StringHandle ns_qualified_handle = gNamespaceRegistry.getQualifiedNameHandle(ns_handle);
			std::string_view full_qualified_name = StringTable::getStringView(ns_qualified_handle);

				// First try with the namespace handle directly
			struct_type_it = getTypesByNameMap().find(ns_qualified_handle);
			if (struct_type_it != getTypesByNameMap().end()) {
				struct_or_enum_name = full_qualified_name;
				FLASH_LOG(Codegen, Debug, "Found struct with full qualified name: ", full_qualified_name);
			} else {
					// Fallback: search by string content
					// This handles cases where the type was registered with a different StringHandle
					// but has the same string content (e.g., type aliases in templates)
				for (const auto& [key, val] : getTypesByNameMap()) {
					std::string_view key_str = StringTable::getStringView(key);
					if (key_str == full_qualified_name) {
						struct_type_it = getTypesByNameMap().find(key);
						if (struct_type_it != getTypesByNameMap().end()) {
							struct_or_enum_name = key_str;
							FLASH_LOG(Codegen, Debug, "Found struct by string content: ", full_qualified_name);
						}
						break;
					}
				}
			}
		}

			// If not found with fully qualified name, try simple name
		if (struct_type_it == getTypesByNameMap().end()) {
			struct_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(struct_or_enum_name));
			FLASH_LOG(Codegen, Debug, "generateQualifiedIdentifierIr: struct_or_enum_name='", struct_or_enum_name, "', found=", (struct_type_it != getTypesByNameMap().end()));
		}

			// If not found directly, search for template instantiation using TypeInfo metadata
			// This handles cases like has_type<T>::value where T has a default = void argument
			// Uses TypeInfo::baseTemplateName() for deterministic lookup instead of prefix scanning
			// Selection is deterministic by choosing the instantiation with the smallest type_index_
		if (struct_type_it == getTypesByNameMap().end()) {
				// Use TypeInfo metadata to find instantiation with matching base template name
				// We select deterministically by choosing the smallest type_index_ among matches
			StringHandle base_name_handle = StringTable::getOrInternStringHandle(struct_or_enum_name);
			TypeIndex best_type_index = std::numeric_limits<TypeIndex>::max();
			for (auto it = getTypesByNameMap().begin(); it != getTypesByNameMap().end(); ++it) {
				if (it->second->isStruct() && it->second->isTemplateInstantiation()) {
						// Use TypeInfo metadata for matching
					if (it->second->baseTemplateName() == base_name_handle) {
							// Deterministic selection: prefer smallest type_index_
						if (it->second->type_index_ < best_type_index) {
							best_type_index = it->second->type_index_;
							struct_type_it = it;
							FLASH_LOG(Codegen, Debug, "Found struct via TypeInfo metadata: baseTemplate=",
									  struct_or_enum_name, " -> ", StringTable::getStringView(it->first),
									  " (type_index=", it->second->type_index_, ")");
						}
					}
				}
			}
		}

			// Fallback: try old-style _void suffix for backward compatibility with legacy code
		if (struct_type_it == getTypesByNameMap().end()) {
			std::string_view struct_name_with_void = StringBuilder().append(struct_or_enum_name).append("_void"sv).commit();
			struct_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(struct_name_with_void));
			if (struct_type_it != getTypesByNameMap().end()) {
				FLASH_LOG(Codegen, Debug, "Found struct with _void suffix: ", struct_name_with_void);
			}
		}

		if (struct_type_it != getTypesByNameMap().end()) {
			const TypeInfo* accessed_type_info = struct_type_it->second;
			// Template substitution can leave a qualified owner on a placeholder
			// TypeInfo while the materialized struct specialization lives under a
			// concrete key. Match published canonical arguments; if the placeholder
			// carries unresolved arguments only an unambiguous single candidate may
			// stand in. Never select by type-table slot order.
			if (!accessed_type_info->isStruct() && accessed_type_info->baseTemplateName().isValid()) {
				const StringHandle base_name = accessed_type_info->baseTemplateName();
				const auto& placeholder_args = accessed_type_info->templateArgs();
				auto matchesPublishedArguments = [&](const TypeInfo& candidate) {
					if (!candidate.isStruct() || candidate.baseTemplateName() != base_name ||
						candidate.templateArgs().size() != placeholder_args.size()) {
						return false;
					}
					CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
					CanonicalTypeTransaction transaction(canonical_types);
					for (size_t index = 0; index < placeholder_args.size(); ++index) {
						const TypeInfo::TemplateArgInfo& left = placeholder_args[index];
						const TypeInfo::TemplateArgInfo& right = candidate.templateArgs()[index];
						if (left.is_value || right.is_value || left.is_pack || right.is_pack ||
							left.is_template_template_arg || right.is_template_template_arg) {
							return false;
						}
						const std::optional<TypeSpecifierNode> left_syntax = makeTypeSpecifierFromTemplateArgInfo(left, Token{});
						const std::optional<TypeSpecifierNode> right_syntax = makeTypeSpecifierFromTemplateArgInfo(right, Token{});
						if (!left_syntax.has_value() || !right_syntax.has_value()) {
							return false;
						}
						TypeSpecifierNode left_bound = *left_syntax;
						TypeSpecifierNode right_bound = *right_syntax;
						tryBindPublishedTypeEntity(left_bound);
						tryBindPublishedTypeEntity(right_bound);
						const CanonicalTypeImport left_import = importCanonicalType(canonical_types, left_bound);
						const CanonicalTypeImport right_import = importCanonicalType(canonical_types, right_bound);
						if (left_import.status != CanonicalTypeImportStatus::Supported || right_import.status != CanonicalTypeImportStatus::Supported ||
							canonical_types.hasDependentTypeComponents(left_import.type) ||
							canonical_types.hasDependentTypeComponents(right_import.type) || left_import.type != right_import.type) {
							return false;
						}
					}
					return true;
				};
				const TypeInfo* canonical_match = nullptr;
				const TypeInfo* unique_struct = nullptr;
				bool ambiguous_canonical_match = false;
				const StructTypeInfo* canonical_match_struct = nullptr;
				size_t struct_candidate_count = 0;
				for (const auto& entry : getTypesByNameMap()) {
					const TypeInfo* candidate = entry.second;
					if (candidate == nullptr || !candidate->isStruct() || candidate->baseTemplateName() != base_name ||
						candidate->templateArgs().size() != placeholder_args.size()) {
						continue;
					}
					++struct_candidate_count;
					unique_struct = candidate;
					if (matchesPublishedArguments(*candidate)) {
						const StructTypeInfo* info = candidate->getStructInfo();
						if (canonical_match == nullptr) {
							canonical_match = candidate;
							canonical_match_struct = info;
						} else if (info != canonical_match_struct) {
							ambiguous_canonical_match = true;
						}
					}
				}
				if (!ambiguous_canonical_match && canonical_match != nullptr) {
					accessed_type_info = canonical_match;
				} else if (!ambiguous_canonical_match && struct_candidate_count == 1) {
					accessed_type_info = unique_struct;
				}
			}
			if (accessed_type_info->is_incomplete_instantiation_ && accessed_type_info->hasDependentQualifiedName() &&
				current_struct_name_.isValid()) {
				const std::string_view placeholder_name = StringTable::getStringView(accessed_type_info->name());
				const size_t placeholder_separator = placeholder_name.find("::");
				if (placeholder_separator != std::string_view::npos) {
					const std::string_view current_name = StringTable::getStringView(current_struct_name_);
					const size_t current_separator = current_name.find("::");
					const std::string_view current_root = current_name.substr(0, current_separator);
					const std::string_view placeholder_root = placeholder_name.substr(0, placeholder_separator);
					const auto current_struct_it = getTypesByNameMap().find(current_struct_name_);
					const TypeInfo* current_struct_type = current_struct_it != getTypesByNameMap().end() ? current_struct_it->second : nullptr;
					const StringHandle current_base_template = current_struct_type != nullptr ? current_struct_type->baseTemplateName() : StringHandle{};
					if (current_struct_type != nullptr &&
						(current_struct_type->isTemplateInstantiation() || current_struct_type->hasInstantiationContext()) &&
						current_base_template.isValid() && current_base_template == accessed_type_info->baseTemplateName() &&
						current_root != placeholder_root) {
						const std::string_view remapped_name =
							StringBuilder().append(current_root).append(placeholder_name.substr(placeholder_separator)).commit();
						const auto remapped_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(remapped_name));
						if (remapped_it != getTypesByNameMap().end() && remapped_it->second != nullptr) {
							accessed_type_info = remapped_it->second;
						}
					}
				}
			}
			const StructTypeInfo* struct_info = accessed_type_info->isStruct()
				? accessed_type_info->getStructInfo()
				: nullptr;
			const TypeInfo* resolved_accessed_type = accessed_type_info;
			for (int alias_depth = 0; struct_info == nullptr && resolved_accessed_type != nullptr && alias_depth < 64; ++alias_depth) {
				if (!resolved_accessed_type->type_index_.is_valid()) {
					break;
				}
				const TypeInfo* next_type = tryGetTypeInfo(resolved_accessed_type->type_index_);
				if (next_type == nullptr || next_type == resolved_accessed_type) {
					break;
				}
				resolved_accessed_type = next_type;
				struct_info = resolved_accessed_type->getStructInfo();
			}
			if (struct_info) {
				FLASH_LOG(Codegen, Debug, "Looking for static member '", qualifiedIdNode.name(), "' in struct '", struct_or_enum_name, "'");
					// Look for static member recursively (checks base classes too)
				auto [static_member, owner_struct] = struct_info->findStaticMemberRecursive(StringTable::getOrInternStringHandle(qualifiedIdNode.name()));
				FLASH_LOG(Codegen, Debug, "findStaticMemberRecursive result: static_member=", (static_member != nullptr), ", owner_struct=", (owner_struct != nullptr));
				if (static_member && owner_struct) {
					if (context != ExpressionContext::LValueAddress &&
						static_member->is_constexpr &&
						!is_struct_type(static_member->memberType()) &&
						!static_member->is_array) {
						ConstExpr::EvaluationContext eval_ctx = makeEvalContext(symbol_table);
						if (global_symbol_table_) {
							eval_ctx.global_symbols = global_symbol_table_;
						}
						eval_ctx.struct_info = owner_struct;
						if (owner_struct->own_type_index_.has_value()) {
							eval_ctx.struct_type_index = *owner_struct->own_type_index_;
						}
						ConstExpr::EvalResult static_value =
							ConstExpr::Evaluator::tryReadStaticMemberConstant(*static_member, eval_ctx, true);
						ExprResult constexpr_result = makeScalarConstexprEvalResult(static_value);
						if (constexpr_result.effectiveIrType() != IrType::Void) {
							return constexpr_result;
						}
						ConstExpr::EvalResult qualified_eval =
							ConstExpr::Evaluator::evaluate(ASTNode(&qualifiedIdNode), eval_ctx);
						constexpr_result = makeScalarConstexprEvalResult(qualified_eval);
						if (constexpr_result.effectiveIrType() != IrType::Void) {
							return constexpr_result;
						}
					}

						// Check if the owner struct is an incomplete template instantiation
					auto owner_type_it = getTypesByNameMap().find(owner_struct->getName());
					if (owner_type_it != getTypesByNameMap().end() && owner_type_it->second->is_incomplete_instantiation_) {
						std::string_view owner_name = StringTable::getStringView(owner_struct->getName());
						FLASH_LOG(Codegen, Error, "Cannot access static member '", qualifiedIdNode.name(),
								  "' from incomplete template instantiation '", owner_name, "'");
							// Return a placeholder value instead of generating GlobalLoad
							// This prevents linker errors from undefined references to incomplete instantiations
						return makeExprResult(nativeTypeIndex(TypeCategory::Bool), SizeInBits{8}, 0ULL, PointerDepth{}, ValueStorage::ContainsData);
					}

						// Determine the correct qualified name to use
						// If we accessed through a type alias (struct_type_it->second) that resolves to
						// a different struct than the owner, we should use the resolved struct name
					StringHandle qualified_struct_name = owner_struct->getName();

						// Check if we're accessing through a type alias by comparing names
					if (struct_type_it->second->name() != owner_struct->getName()) {
							// Accessing through type alias or derived class
							// First, check if this is inheritance (owner_struct is a base class of accessed struct)
							// In that case, we should use owner_struct's name directly, not do type alias resolution
						bool is_inheritance = false;
						const StructTypeInfo* accessed_struct = struct_type_it->second->getStructInfo();
						if (accessed_struct) {
							for (const auto& base : accessed_struct->base_classes) {
								if (const TypeInfo* base_type = tryGetTypeInfo(base.type_index)) {
									const StructTypeInfo* base_struct = base_type->getStructInfo();
									if (base_struct && base_struct->getName() == owner_struct->getName()) {
										is_inheritance = true;
										FLASH_LOG(Codegen, Debug, "Static member found via inheritance from base class: ", owner_struct->getName());
										break;
									}
								}
							}
						}

							// Skip type alias resolution for inheritance - use owner_struct's name directly
						if (!is_inheritance) {
								// Try to resolve to the actual instantiated type
							const TypeInfo* resolved_type = struct_type_it->second;

								// Special handling for true_type and false_type
								// These should resolve to integral_constant<bool, 1> and integral_constant<bool, 0>
								// but the template system doesn't instantiate them properly
							std::string_view alias_name = StringTable::getStringView(resolved_type->name());
							if (alias_name == "true_type" || alias_name == "false_type") {
									// Generate the value directly without needing a static member
									// true_type -> 1, false_type -> 0
								bool value = (alias_name == "true_type") ? true : false;
								FLASH_LOG(Codegen, Debug, "Special handling for ", alias_name, " -> value=", value);
								return makeExprResult(nativeTypeIndex(TypeCategory::Bool), SizeInBits{8}, static_cast<unsigned long long>(value), PointerDepth{}, ValueStorage::ContainsData);
							}

								// Follow the full type alias chain (e.g., true_type -> bool_constant -> integral_constant)
							std::unordered_set<TypeIndex> visited;
							while (resolved_type &&
								   resolved_type->type_index_.is_valid() &&
								   !visited.contains(resolved_type->type_index_)) {
								visited.insert(resolved_type->type_index_);
								const TypeInfo* target_type = tryGetTypeInfo(resolved_type->type_index_);

								if (target_type && target_type->isStruct() && target_type->getStructInfo()) {
										// Use the target struct's name
									qualified_struct_name = target_type->name();
									FLASH_LOG(Codegen, Debug, "Resolved type alias to: ", qualified_struct_name);

										// If target is also an alias, continue following
									if (target_type->type_index_.is_valid() && target_type->type_index_ != resolved_type->type_index_) {
										resolved_type = target_type;
									} else {
										break;
									}
								} else {
									break;
								}
							}

								// If still resolving to a primary template (no template args in name),
								// try to find a properly instantiated version by checking emitted static members
							std::string_view owner_name_str = StringTable::getStringView(qualified_struct_name);
							bool looks_like_primary_template =
								(owner_name_str.find('_') == std::string_view::npos ||
								 owner_name_str == StringTable::getStringView(owner_struct->getName()));

							if (looks_like_primary_template) {
									// Search for an instantiated version that has this static member
								std::string search_suffix = std::string("::") + std::string(StringTable::getStringView(StringTable::getOrInternStringHandle(qualifiedIdNode.name())));
								for (const auto& emitted_handle : emitted_static_members_) {
									std::string_view emitted = StringTable::getStringView(emitted_handle);
									if (emitted.find(search_suffix) != std::string::npos &&
										emitted.find(std::string(owner_name_str) + "_") == 0) {
											// Found an instantiated version - extract the struct name
										size_t colon_pos = emitted.find("::");
										if (colon_pos != std::string::npos) {
											std::string inst_name = std::string(emitted.substr(0, colon_pos));
											qualified_struct_name = StringTable::getOrInternStringHandle(inst_name);
											FLASH_LOG(Codegen, Debug, "Using instantiated version: ", inst_name, " instead of primary template");
											break;
										}
									}
								}
							}
						}
					}

						// This is a static member access - generate GlobalLoad
					FLASH_LOG(Codegen, Debug, "Found static member in owner struct: ", owner_struct->getName(), ", using qualified name with: ", qualified_struct_name);
					int qsm_size_bits = static_cast<int>(static_member->size * 8);
					if (qsm_size_bits == 0) {
						qsm_size_bits = queryConcreteAliasResolvedStaticMemberSizeBits(*static_member);
					}
					const NameMangling::MangledName canonical_static_name =
						NameMangling::tryGenerateCanonicalDataMemberSymbolName(*owner_struct, *static_member);
					const StringHandle qualified_static_name = canonical_static_name.empty()
						? StringTable::getOrInternStringHandle(StringBuilder().append(qualified_struct_name).append("::"sv).append(qualifiedIdNode.name()))
						: static_cast<StringHandle>(canonical_static_name);
					// An aggregate static object is named by its address; a scalar
					// GlobalLoad would truncate it before a member access can use
					// the complete layout.
					if (!static_member->is_reference() && !static_member->is_array && static_member->pointer_depth == 0 &&
						is_struct_type(static_member->memberType())) {
						return makeExprResult(static_member->type_index, SizeInBits{qsm_size_bits},
							IrOperand{qualified_static_name}, PointerDepth{}, ValueStorage::ContainsData);
					}
					TempVar result_temp = var_counter.next();
					GlobalLoadOp op;
					op.result.setType(static_member->type_index.category());
					op.result.ir_type = toIrType(static_member->memberType());
					op.result.size_in_bits = SizeInBits{static_cast<int>(qsm_size_bits)};
					op.result.value = result_temp;
						// Use qualified name as the global symbol name: StructName::static_member
					op.global_name = qualified_static_name;
					op.is_array = static_member->is_array;
					ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(op), Token()));

						// For reference members, the global holds a pointer — dereference it
					if (static_member->is_reference()) {
						TempVar deref_temp = var_counter.next();
						DereferenceOp deref_op;
						deref_op.result = deref_temp;
						deref_op.pointer.setType(static_member->type_index.category());
						deref_op.pointer.type_index = static_member->type_index;
						deref_op.pointer.size_in_bits = SizeInBits{get_type_size_bits(static_member->memberType())};
						deref_op.pointer.pointer_depth = PointerDepth{1};
						deref_op.pointer.value = result_temp;
						ir_.addInstruction(IrInstruction(IrOpcode::Dereference, deref_op, Token()));
						TypeIndex type_index = (is_struct_type(static_member->type_index.category())) ? static_member->type_index : TypeIndex{};
						return makeExprResult(type_index.withCategory(static_member->memberType()), SizeInBits{get_type_size_bits(static_member->memberType())}, IrOperand{deref_temp}, PointerDepth{}, ValueStorage::ContainsData);
					}

						// Return the temp variable that will hold the loaded value
					TypeIndex type_index = (is_struct_type(static_member->type_index.category())) ? static_member->type_index : TypeIndex{};
					return makeExprResult(type_index.withCategory(static_member->memberType()), SizeInBits{qsm_size_bits}, IrOperand{result_temp}, PointerDepth{}, ValueStorage::ContainsData);
				}
				// No static member found with that name. If the qualifier denotes the current
				// class or one of its base-class subobjects, and the named identifier is a
				// non-static data member, emit a this->member MemberLoadOp — identical to
				// the implicit-this path in generateIdentifierIr.
				if (current_struct_name_.isValid()) {
					bool is_current_struct = (struct_type_it->second->name() == current_struct_name_);
					if (!is_current_struct) {
						// Also accept template instantiations: current_struct_name_="Foo$hash",
						// qualifier="Foo" (the primary template name).
						std::string_view cur_sv = StringTable::getStringView(current_struct_name_);
						std::string_view qual_sv = StringTable::getStringView(struct_type_it->second->name());
						is_current_struct = (cur_sv.starts_with(qual_sv) &&
											 cur_sv.size() > qual_sv.size() &&
											 cur_sv[qual_sv.size()] == '$');
					}
					auto cur_it = getTypesByNameMap().find(current_struct_name_);
					TypeIndex current_complete_type_idx = (cur_it != getTypesByNameMap().end() && cur_it->second != nullptr)
						? cur_it->second->type_index_
						: struct_type_it->second->type_index_;
					StringHandle member_name_h = qualifiedIdNode.nameHandle();
					FlashCpp::MemberResolutionResult qualified_member_resolution;
					if (is_current_struct) {
						qualified_member_resolution =
							FlashCpp::gLazyMemberResolver.resolve(current_complete_type_idx, member_name_h);
					} else {
						qualified_member_resolution =
							FlashCpp::gLazyMemberResolver.resolveQualified(
								current_complete_type_idx,
								struct_type_it->second->type_index_,
								member_name_h);
					}
					if (qualified_member_resolution) {
						const auto& mr = qualified_member_resolution;
						const StructMember* member = mr.member;
						FLASH_LOG(Codegen, Debug, "Resolved qualified non-static member '",
							qualifiedIdNode.name(), "' as this->member (offset=", mr.adjusted_offset, ")");
						if (member->is_array) {
							TempVar addr_temp = var_counter.next();
							AddressOfMemberOp addr_op;
							addr_op.result = addr_temp;
							addr_op.base_object = StringTable::getOrInternStringHandle("this");
							addr_op.member_offset = static_cast<int>(mr.adjusted_offset);
							addr_op.member_type_index = member->type_index.withCategory(member->memberType());
							addr_op.member_size_in_bits = static_cast<int>(member->size * 8);
							ir_.addInstruction(IrInstruction(IrOpcode::AddressOfMember, std::move(addr_op), Token()));
							TypeIndex arr_ti = member->type_index;
							return makeExprResult(arr_ti.withCategory(member->memberType()), SizeInBits{POINTER_SIZE_BITS},
								IrOperand{addr_temp}, PointerDepth{member->pointer_depth + 1}, ValueStorage::ContainsData);
						}
						TempVar result_temp = var_counter.next();
						MemberLoadOp member_load;
						member_load.result.value = result_temp;
						const MemberValueLoad loaded = classifyMemberValueLoad(*member);
						applyMemberValueLoad(member_load, *member, loaded);
						member_load.object = StringTable::getOrInternStringHandle("this");
						member_load.member_name = member->getName();
						member_load.offset = static_cast<int>(mr.adjusted_offset);
						member_load.ref_qualifier = member->is_rvalue_reference()
							? CVReferenceQualifier::RValueReference
							: (member->is_reference() ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None);
						member_load.struct_type_info = nullptr;
						member_load.is_pointer_to_member = true;
						ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(member_load), Token()));
						LValueInfo lvalue_info(LValueInfo::Kind::Member,
							StringTable::getOrInternStringHandle("this"),
							static_cast<int>(mr.adjusted_offset));
						lvalue_info.member_name = member->getName();
						lvalue_info.is_pointer_to_member = true;
						if (context == ExpressionContext::LValueAddress && member->is_reference()) {
							// Match the implicit-this path: in address context a reference member load
							// yields the stored pointer, so assignment/addressing must go indirectly.
							LValueInfo reference_lvalue_info(LValueInfo::Kind::Indirect, result_temp, 0);
							setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(reference_lvalue_info, TypeCategory::Invalid, 0));
						} else {
							setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(lvalue_info, TypeCategory::Invalid, 0));
						}
						return makeExprResult(loaded.semantic_type.withCategory(member->memberType()),
							SizeInBits{loaded.size_bits}, IrOperand{result_temp},
							loaded.pointer_depth, ValueStorage::ContainsData);
					}
				}
			}
		}

		// If the qualifier resolved to a struct, check unscoped-enum enumerators in
		// nested enum indices (e.g., Container::Ok from `typedef enum {Ok} Status;`).
		// This mirrors the simple-identifier path that checks getNestedEnumIndices()
		// when resolving bare names inside a struct body.
		if (struct_type_it != getTypesByNameMap().end() && struct_type_it->second->isStruct()) {
			const StructTypeInfo* struct_info_ne = struct_type_it->second->getStructInfo();
			if (struct_info_ne) {
				StringHandle member_handle = StringTable::getOrInternStringHandle(qualifiedIdNode.name());
				for (TypeIndex enum_idx : struct_info_ne->getNestedEnumIndices()) {
					if (const TypeInfo* enum_type_info = tryGetTypeInfo(enum_idx)) {
						const EnumTypeInfo* enum_info = enum_type_info->getEnumInfo();
						if (enum_info && !enum_info->is_scoped) {
							if (std::optional<ExprResult> enumerator_result =
									tryMakeEnumeratorConstantExpr(*enum_info, member_handle)) {
								return *enumerator_result;
							}
						}
					}
				}
			}
		}
	}

		// Look up the qualified identifier in the symbol table
	const std::optional<ASTNode> symbol = symbol_table.lookup_qualified(qualifiedIdNode.qualifiedIdentifier());

		// Also try global symbol table for namespace-qualified globals
	std::optional<ASTNode> global_symbol;
	if (!symbol.has_value() && global_symbol_table_) {
		global_symbol = global_symbol_table_->lookup_qualified(qualifiedIdNode.qualifiedIdentifier());
	}

	const std::optional<ASTNode>& found_symbol = symbol.has_value() ? symbol : global_symbol;

	if (!found_symbol.has_value()) {
			// For external functions (like std::print), we might not have them in our symbol table
			// Return a placeholder - the actual linking will happen later
		return makeExprResult(nativeTypeIndex(TypeCategory::Int), SizeInBits{32}, IrOperand{StringTable::getOrInternStringHandle(qualifiedIdNode.name())}, PointerDepth{}, ValueStorage::ContainsData);
	}

	if (found_symbol->is<DeclarationNode>()) {
		const auto& decl_node = found_symbol->as<DeclarationNode>();
		const auto& type_node = decl_node.type_specifier_node();

			// Check if this is a global variable (namespace-scoped)
			// If found in global symbol table, it's a global variable
		bool is_global = global_symbol.has_value();

		if (is_global) {
				// Generate GlobalLoad for namespace-qualified global variable
			TempVar result_temp = var_counter.next();
			const bool is_array_type = sema_.declarationDenotesArrayObject(decl_node);
			bool is_ptr_or_ref = type_node.runtime_pointer_depth() > 0 || type_node.is_reference() || type_node.is_function_pointer();
			int size_bits = (is_array_type || is_ptr_or_ref) ? 64 : static_cast<int>(type_node.size_in_bits());
			GlobalLoadOp op;
			op.result.setType(type_node.category());
			op.result.ir_type = toIrType(type_node.type());
			op.result.size_in_bits = SizeInBits{static_cast<int>(size_bits)};
			op.result.value = result_temp;
			const VariableDeclarationNode* variable_node = found_symbol->get_if<VariableDeclarationNode>();
			const bool c_linkage = variable_node != nullptr && variable_node->linkage() == Linkage::C;
			if (decl_node.has_mangled_name()) {
				op.global_name = decl_node.mangled_name_handle();
			} else if (c_linkage) {
				op.global_name = StringTable::getOrInternStringHandle(decl_node.identifier_token().value());
			} else {
				const NameMangling::MangledName canonical_global = variable_node != nullptr && variable_node->has_variable_template_identity()
					? NameMangling::tryGenerateCanonicalVariableTemplateDataSymbolName(*variable_node, type_node)
					: NameMangling::tryGenerateCanonicalNamespaceDataSymbolName(decl_node, type_node);
				if (!canonical_global.empty()) {
					op.global_name = static_cast<StringHandle>(canonical_global);
				} else {
					op.global_name = gNamespaceRegistry.buildQualifiedIdentifier(
						qualifiedIdNode.namespace_handle(), StringTable::getOrInternStringHandle(qualifiedIdNode.name()));
				}
			}
			op.is_array = is_array_type;
			StringHandle saved_global_name = op.global_name;
			ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(op), Token()));
			if (!is_array_type) {
				setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(
													LValueInfo(LValueInfo::Kind::Global, saved_global_name, 0),
													type_node.category(), size_bits));
			}

				// Return the temp variable that will hold the loaded value
			TypeIndex type_index = (type_node.category() == TypeCategory::Struct) ? type_node.type_index() : nativeTypeIndex(type_node.type());
			return makeExprResult(type_index, SizeInBits{size_bits}, IrOperand{result_temp}, PointerDepth{}, ValueStorage::ContainsData);
		} else {
				// Local variable - return the frame name of the resolved declaration
			TypeIndex type_index = (type_node.category() == TypeCategory::Struct) ? type_node.type_index() : nativeTypeIndex(type_node.type());
			StringHandle qualified_name_handle = StringTable::getOrInternStringHandle(qualifiedIdNode.name());
			return makeExprResult(type_index, SizeInBits{static_cast<int>(type_node.size_in_bits())}, toIrOperand(variableKeyForSymbol(*found_symbol, qualified_name_handle)), PointerDepth{}, ValueStorage::ContainsData);
		}
	}

	if (found_symbol->is<VariableDeclarationNode>()) {
		const auto& var_decl_node = found_symbol->as<VariableDeclarationNode>();
		const auto& decl_node = var_decl_node.declaration_node().as<DeclarationNode>();
		const auto& type_node = decl_node.type_specifier_node();

			// Namespace-scoped variables are always global
			// Generate GlobalLoad for namespace-qualified global variable
		TempVar result_temp = var_counter.next();
		const bool is_array_type = sema_.declarationDenotesArrayObject(decl_node);
		bool is_ptr_or_ref = type_node.runtime_pointer_depth() > 0 || type_node.is_reference() || type_node.is_function_pointer();
		int size_bits = (is_array_type || is_ptr_or_ref) ? 64 : static_cast<int>(type_node.size_in_bits());
		GlobalLoadOp op;
		op.result.setType(type_node.category());
		op.result.ir_type = toIrType(type_node.type());
		op.result.size_in_bits = SizeInBits{static_cast<int>(size_bits)};
		op.result.value = result_temp;
		if (decl_node.has_mangled_name()) {
			op.global_name = decl_node.mangled_name_handle();
		} else if (var_decl_node.linkage() == Linkage::C) {
			op.global_name = StringTable::getOrInternStringHandle(decl_node.identifier_token().value());
		} else {
			const NameMangling::MangledName canonical_global = var_decl_node.has_variable_template_identity()
				? NameMangling::tryGenerateCanonicalVariableTemplateDataSymbolName(var_decl_node, type_node)
				: NameMangling::tryGenerateCanonicalNamespaceDataSymbolName(decl_node, type_node);
			if (!canonical_global.empty()) {
				op.global_name = static_cast<StringHandle>(canonical_global);
			} else {
				op.global_name = gNamespaceRegistry.buildQualifiedIdentifier(
					qualifiedIdNode.namespace_handle(), StringTable::getOrInternStringHandle(qualifiedIdNode.name()));
			}
		}
		op.is_array = is_array_type;
		StringHandle saved_global_name = op.global_name;
		ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(op), Token()));
		if (!is_array_type) {
			setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(
												LValueInfo(LValueInfo::Kind::Global, saved_global_name, 0),
												type_node.category(), size_bits));
		}

			// Return the temp variable that will hold the loaded value
			// For pointers, return 64 bits (pointer size)
		TypeIndex type_index = (type_node.category() == TypeCategory::Struct) ? type_node.type_index() : nativeTypeIndex(type_node.type());
		return makeExprResult(type_index, SizeInBits{size_bits}, IrOperand{result_temp}, PointerDepth{}, ValueStorage::ContainsData);
	}

	if (found_symbol->is<FunctionDeclarationNode>()) {
			// This is a function - just return the name for function calls
			// The actual function call handling is done elsewhere
		return makeExprResult(nativeTypeIndex(TypeCategory::Function), SizeInBits{64}, IrOperand{StringTable::getOrInternStringHandle(qualifiedIdNode.name())}, PointerDepth{}, ValueStorage::ContainsData);
	}

		// If we get here, the symbol is not a supported type
	throw InternalError("Qualified identifier is not a supported type");
	return ExprResult{};
}

ExprResult
AstToIr::generateNumericLiteralIr(const NumericLiteralNode& numericLiteralNode) {
		// Generate IR for numeric literal using the actual type from the literal
		// Check if it's a floating-point type
	if (is_floating_point_type(numericLiteralNode.type())) {
			// For floating-point literals, the value is stored as double
		return makeExprResult(nativeTypeIndex(numericLiteralNode.type()), SizeInBits{static_cast<int>(numericLiteralNode.sizeInBits())}, std::get<double>(numericLiteralNode.value()), PointerDepth{}, ValueStorage::ContainsData);
	} else {
			// For integer literals, the value is stored as unsigned long long
		return makeExprResult(nativeTypeIndex(numericLiteralNode.type()), SizeInBits{static_cast<int>(numericLiteralNode.sizeInBits())}, std::get<unsigned long long>(numericLiteralNode.value()), PointerDepth{}, ValueStorage::ContainsData);
	}
}
