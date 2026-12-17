#include "Parser.h"
#include "IrGenerator.h"
#include "IROperandHelpers.h"
#include "MigrationStats.h"
#include "SemanticAnalysis.h"
#include "CallNodeHelpers.h"
#include "Parser_FunctionTypeHelpers.h"
#include "TypeSizeQuery.h"
#include "TypeTraitEvaluator.h"
#include "CanonicalShapeTelemetry.h"

// Returns the ExprResult for a sizeof/alignof/offsetof result with the correct size_t
// type for the current target data model (unsigned long long on LLP64/Windows,
// unsigned long on LP64/Linux/macOS).
static ExprResult makeSizeTExprResult(size_t value) {
	const TypeCategory size_t_cat = (g_target_data_model == TargetDataModel::LLP64)
		? TypeCategory::UnsignedLongLong
		: TypeCategory::UnsignedLong;
	return makeExprResult(
		nativeTypeIndex(size_t_cat),
		SizeInBits{get_type_size_bits(size_t_cat)},
		IrOperand{static_cast<unsigned long long>(value)},
		PointerDepth{},
		ValueStorage::ContainsData);
}

static std::optional<size_t> tryGetTypeSizeForSizeof(const TypeSpecifierNode& type_spec) {
	if (type_spec.is_array()) {
		TypeSpecifierNode element_type = type_spec;
		element_type.set_array_dimensions({});
		const int element_size_bits = queryConcreteAliasResolvedTypeSizeBits(element_type).size_bits;
		if (element_size_bits <= 0) {
			return std::nullopt;
		}
		size_t total_size = static_cast<size_t>(element_size_bits) / 8;
		std::vector<size_t> extent_storage;
		const std::span<const size_t> dimensions = copyRequiredArrayExtents(requireFrontendContext().canonicalTypes(), type_spec, extent_storage);
		for (size_t dimension : dimensions) {
			// The canonical extent query stores an unknown bound as 0. Such an
			// array has no object size ([expr.sizeof]/2); never guess one from
			// the element type.
			if (dimension == 0) {
				return std::nullopt;
			}
			total_size *= dimension;
		}
		return total_size;
	}

	const int size_bits = queryConcreteAliasResolvedTypeSizeBits(type_spec).size_bits;
	if (size_bits <= 0) {
		return std::nullopt;
	}
	return static_cast<size_t>(size_bits) / 8;
}

// The declared entity's complete type: the specifier plus the declaration's
// array bounds, including an omitted outer bound. sizeof consults this single
// canonical shape instead of re-evaluating declaration-side bound expressions.
static TypeSpecifierNode declaredEntityTypeSpecifier(const DeclarationNode& decl, ConstExpr::EvaluationContext& eval_ctx) {
	TypeSpecifierNode declared_type = decl.type_specifier_node();
	applyDeclarationArrayBoundsToTypeSpec(decl, declared_type, eval_ctx);
	if (decl.is_unsized_array() && decl.is_array_object() && !declared_type.is_array() && !declared_type.has_ordered_declarator()) {
		// An omitted-bound array entity whose bound could not be folded into its
		// type would otherwise be sized from the element type. Fail closed
		// instead of guessing an object size.
		throw InternalError("array declaration bounds were not resolved into the declared type");
	}
	return declared_type;
}

static bool orderedSpecifierIsArrayObject(const TypeSpecifierNode& type_spec) {
	if (!type_spec.has_ordered_declarator() || type_spec.declarator_components().empty()) {
		return false;
	}
	const DeclaratorComponentKind kind =
		type_spec.declarator_components().front().kind;
	return kind == DeclaratorComponentKind::Array ||
		kind == DeclaratorComponentKind::UnknownBoundArray;
}

// Ordered declarators already carry the complete shape for the size query.
static std::optional<size_t> tryGetOrderedAwareTypeSize(const TypeSpecifierNode& type_spec) {
	if (!type_spec.has_ordered_declarator()) {
		return tryGetTypeSizeForSizeof(type_spec);
	}
	const int size_bits = queryConcreteAliasResolvedTypeSizeBits(type_spec).size_bits;
	if (size_bits <= 0) {
		return std::nullopt;
	}
	return static_cast<size_t>(size_bits) / 8;
}

static TypeSpecifierNode orderedArrayElementType(const TypeSpecifierNode& type_spec) {
	TypeSpecifierNode element_type = type_spec;
	while (orderedSpecifierIsArrayObject(element_type)) {
		element_type.remove_outermost_ordered_declarator_component();
	}
	return element_type;
}

static std::optional<size_t> tryGetTypeAlignmentForAlignof(const TypeSpecifierNode& type_spec) {
	TypeSpecifierNode aligned_type = type_spec;
	if (aligned_type.is_array()) {
		aligned_type.set_array_dimensions({});
	}

	// C++20 [expr.alignof]: a pointer or reference object is always a 64-bit
	// aligned entity on x64, whatever its pointee.  The parser-set
	// size_in_bits() and any alias/struct resolution describe the base type
	// before declarator postfixes were applied.
	if (aligned_type.runtime_pointer_depth() > 0 ||
		aligned_type.reference_qualifier() != ReferenceQualifier::None) {
		return 8;
	}

	TypeCategory aligned_category = aligned_type.category();
	if (aligned_type.type_index().is_valid()) {
		const ResolvedAliasTypeInfo resolved_alias = resolveAliasTypeInfo(aligned_type.type_index());
		if (resolved_alias.type_index.is_valid()) {
			aligned_category = resolved_alias.type_index.category();
			if (const StructTypeInfo* struct_info = tryGetStructTypeInfo(resolved_alias.type_index)) {
				return struct_info->alignment;
			}
		}
	}

	const int size_bits = queryConcreteAliasResolvedTypeSizeBits(aligned_type).size_bits;
	if (size_bits <= 0) {
		return std::nullopt;
	}

	const size_t size_in_bytes = static_cast<size_t>(size_bits) / 8;
	return calculate_alignment_from_size(size_in_bytes, aligned_category);
}

// Canonical way to derive the per-element stride (in bits) for an array subscript
// when the array expression is a non-decl-backed value (e.g. a member access result
// that produced a TempVar). Such results historically carry the *aggregate* size of
// the underlying array member in their `size_in_bits`, which is wrong for indexing.
//
// This helper is the single source of truth: given the element's `TypeCategory` (and
// `TypeIndex` for struct elements), it returns the element stride in bits with the
// following precedence:
//   1. If the element type provides a usable stride, prefer it — except when the
//      carry-through size is a positive value no larger than one element. That case
//      indicates the result has already been transformed (e.g. pointer-decayed array
//      sized to POINTER_SIZE_BITS) and must not be overridden.
//   2. If the element type yields no stride at all, fall back to the carry-through.
static int deriveElementStrideBitsFromType(
	TypeCategory element_type,
	TypeIndex element_type_index,
	int aggregate_fallback_bits) {
	int element_stride_bits = get_type_size_bits(element_type);
	if (element_stride_bits == 0 && element_type_index.is_valid()) {
		TypeSpecifierNode element_type_spec(
			element_type_index.withCategory(element_type),
			SizeInBits{0},
			Token{},
			CVQualifier::None,
			ReferenceQualifier::None);
		element_stride_bits = queryConcreteAliasResolvedTypeSizeBits(element_type_spec).size_bits;
	}

	// Element type provided no usable stride — trust the carry-through verbatim.
	if (element_stride_bits <= 0) {
		return aggregate_fallback_bits;
	}

	// Carry-through is a positive value that already fits within one element stride
	// (typical for pointer-decayed arrays). Treat it as authoritative and don't
	// override with the raw element stride.
	if (aggregate_fallback_bits > 0 && aggregate_fallback_bits <= element_stride_bits) {
		return aggregate_fallback_bits;
	}

	// Otherwise the carry-through is the array aggregate (or zero/negative and thus
	// unusable); the element stride is the right value for indexing.
	return element_stride_bits;
}

size_t AstToIr::getEffectiveArrayDimensionCountForCodegen(const DeclarationNode& decl) const {
	const TypeSpecifierNode& type_spec = decl.type_specifier_node();
	if (type_spec.is_array() || type_spec.has_pointee_array_declarator()) {
		std::vector<size_t> storage;
		return copyRequiredArrayExtents(requireFrontendContext().canonicalTypes(), type_spec, storage).size();
	}
	if (!decl.is_array()) {
		return 0;
	}
	// Missing canonical shape: array rank still stored as declaration bound expressions.
	return decl.array_dimension_count();
}

std::vector<size_t> AstToIr::getEffectiveArrayDimensionsForCodegen(const DeclarationNode& decl) const {
	const TypeSpecifierNode& type_spec = decl.type_specifier_node();
	if (type_spec.is_array() || type_spec.has_pointee_array_declarator()) {
		std::vector<size_t> storage;
		const std::span<const size_t> extents = copyRequiredArrayExtents(requireFrontendContext().canonicalTypes(), type_spec, storage);
		return std::vector<size_t>(extents.begin(), extents.end());
	}
	if (!decl.is_array()) {
		return {};
	}
	std::vector<size_t> dim_sizes;
	// Missing canonical shape: array extents still stored as declaration bound expressions.
	dim_sizes.reserve(decl.array_dimension_count());
	ConstExpr::EvaluationContext ctx = makeEvalContext(gSymbolTable);
	for (const auto& dim_expr : decl.array_dimensions()) {
		auto eval_result = ConstExpr::Evaluator::evaluate(dim_expr, ctx);
		if (!eval_result.success() || eval_result.as_int() <= 0) {
			return {};
		}
		dim_sizes.push_back(static_cast<size_t>(eval_result.as_int()));
	}
	return dim_sizes;
}

TypeId AstToIr::canonicalOperandStructuralTypeId(const ASTNode& operand) const {
	if (!operand.is<ExpressionNode>()) {
		return TypeId{};
	}
	const ExpressionNode& expression = operand.as<ExpressionNode>();
	if (const auto* identifier = std::get_if<IdentifierNode>(&expression)) {
		if (const DeclarationNode* declaration = lookupDeclaration(identifier->name())) {
			TypeSpecifierNode declared_type = declaration->type_specifier_node();
			// A declaration can keep its array bounds on the declaration node
			// instead of the type specifier, so materialize the complete entity
			// type before asking the canonical shape.
			if (!declared_type.is_array() && !declared_type.has_pointee_array_declarator() && declaration->is_array()) {
				ConstExpr::EvaluationContext eval_ctx = makeEvalContext(gSymbolTable);
				declared_type = declaredEntityTypeSpecifier(*declaration, eval_ctx);
			}
			if (const TypeId declared_type_id = sema_.canonicalStructuralTypeId(declared_type)) {
				return declared_type_id;
			}
		}
	}
	return sema_.getExpressionStructuralTypeId(operand);
}

std::optional<CanonicalArrayDecayStep> AstToIr::canonicalArrayDecayStepForOperand(const ASTNode& operand) const {
	const TypeId structural_type_id = canonicalOperandStructuralTypeId(operand);
	if (!structural_type_id) {
		return std::nullopt;
	}
	return canonicalArrayDecayStep(requireFrontendContext().canonicalTypes(), structural_type_id);
}

AstToIr::MultiDimSubscriptChain AstToIr::collectMultiDimSubscriptChain(
	const ArraySubscriptNode& subscript) {
	MultiDimSubscriptChain chain;
	const ExpressionNode* current = &subscript.array_expr().as<ExpressionNode>();
	chain.subscripts.push_back(&subscript);
	while (std::holds_alternative<ArraySubscriptNode>(*current)) {
		const ArraySubscriptNode& inner = std::get<ArraySubscriptNode>(*current);
		chain.subscripts.push_back(&inner);
		current = &inner.array_expr().as<ExpressionNode>();
	}
	std::reverse(chain.subscripts.begin(), chain.subscripts.end());
	chain.root_expression = current;
	return chain;
}

std::optional<AstToIr::MultiDimMemberArrayAccess> AstToIr::resolveMultiDimMemberArrayBase(
	const MultiDimSubscriptChain& chain) {
	if (chain.subscripts.size() <= 1 || chain.root_expression == nullptr ||
		!std::holds_alternative<MemberAccessNode>(*chain.root_expression)) {
		return std::nullopt;
	}

	const MemberAccessNode* access = &std::get<MemberAccessNode>(*chain.root_expression);
	std::vector<std::string_view> member_path;
	const IdentifierNode* object_ident = nullptr;
	while (true) {
		if (access->is_arrow() || !access->object().is<ExpressionNode>()) {
			return std::nullopt;
		}
		member_path.push_back(access->member_name());
		const ExpressionNode& object_expr = access->object().as<ExpressionNode>();
		if (const auto* nested_access = std::get_if<MemberAccessNode>(&object_expr)) {
			access = nested_access;
			continue;
		}
		object_ident = std::get_if<IdentifierNode>(&object_expr);
		break;
	}
	if (object_ident == nullptr) {
		return std::nullopt;
	}
	std::reverse(member_path.begin(), member_path.end());

	MultiDimMemberArrayAccess result;
	const std::string_view object_name = object_ident->name();
	const StringHandle object_spelling = StringTable::getOrInternStringHandle(object_name);
	const std::optional<ASTNode> symbol = lookupSymbol(object_name);
	result.object_key = resolvedVariableKey(object_spelling);
	StringBuilder qualified_name_builder;
	if (const auto* storage_name = std::get_if<StringHandle>(&result.object_key); storage_name != nullptr) {
		qualified_name_builder.append(storage_name->view());
	} else {
		qualified_name_builder.append(object_name);
	}
	for (std::string_view path_member : member_path) {
		qualified_name_builder.append(".").append(path_member);
	}
	result.qualified_member_name =
		StringTable::getOrInternStringHandle(qualified_name_builder.commit());
	const DeclarationNode* decl_node = symbol.has_value() ? get_decl_from_symbol(*symbol) : nullptr;
	if (decl_node == nullptr) {
		return std::nullopt;
	}

	const TypeSpecifierNode& object_type = decl_node->type_specifier_node();
	result.object_is_address = object_type.is_reference() || object_type.is_rvalue_reference() ||
		object_type.runtime_pointer_depth() > 0;
	TypeIndex current_type = object_type.type_index();
	int64_t accumulated_offset = 0;
	if (!is_struct_type(object_type.category()) || !current_type.is_valid()) {
		return std::nullopt;
	}
	for (size_t member_index = 0; member_index < member_path.size(); ++member_index) {
		const StringHandle member_handle = StringTable::getOrInternStringHandle(member_path[member_index]);
		auto member_result = FlashCpp::gLazyMemberResolver.resolve(current_type, member_handle);
		if (!member_result || !member_result.member) {
			return std::nullopt;
		}
		const StructMember* member = member_result.member;
		accumulated_offset += static_cast<int64_t>(member_result.adjusted_offset);
		if (member_index + 1 == member_path.size()) {
			result.member_info = member;
			result.object_relative_offset = accumulated_offset;
		} else if (member->pointer_depth == 0 && !member->is_reference() &&
			is_struct_type(member->type_index.category()) && member->type_index.is_valid()) {
			current_type = member->type_index;
		} else {
			return std::nullopt;
		}
	}

	const StructMember* member = result.member_info;
	if (member == nullptr || member->array_dimensions.empty()) {
		return std::nullopt;
	}
	result.member_shape = sema_.memberPointerToArrayShape(*member);
	const bool pointer_to_array_rows = result.member_shape.is_pointer_to_array &&
		result.member_shape.known_dimensions.size() + 1 == chain.subscripts.size();
	if (!((member->is_array || member->is_reference()) &&
		  member->array_dimensions.size() == chain.subscripts.size()) && !pointer_to_array_rows) {
		return std::nullopt;
	}
	return result;
}

std::optional<AstToIr::MultiDimArrayAccess> AstToIr::resolveMultiDimIdentifierArrayBase(
	const MultiDimSubscriptChain& chain) {
	if (chain.subscripts.size() <= 1 || chain.root_expression == nullptr ||
		!std::holds_alternative<IdentifierNode>(*chain.root_expression)) {
		return std::nullopt;
	}

	const IdentifierNode& base_ident = std::get<IdentifierNode>(*chain.root_expression);
	const StringHandle base_name_handle = StringTable::getOrInternStringHandle(base_ident.name());
	MultiDimArrayAccess result;
	// Resolve the declaration visible here so shadowed arrays retain their own
	// frame identity during lowering.
	result.base_array_name = resolvedVariableKey(base_name_handle);
	result.base_decl = lookupDeclaration(base_name_handle);
	if (result.base_decl == nullptr) {
		return std::nullopt;
	}

	const TypeSpecifierNode& base_type = result.base_decl->type_specifier_node();
	// Interleaved pointer/array objects have no single row-major dimension list;
	// an array of pointers followed by pointer-to-array steps is not contiguous.
	// Leave those chains to the stepwise built-in subscript lowering, which
	// resolves each selected type from canonical identity.
	if (base_type.has_ordered_declarator() &&
		!base_type.ordered_declarator_has_legacy_projection()) {
		return std::nullopt;
	}
	// The pointer-to-array rows shape comes from the declaration's published
	// structural identity, not the flat declarator projection.
	const CanonicalTypeId base_type_id = sema_.canonicalizeTypeForImplicitConversion(base_type);
	result.base_shape = sema_.pointerToArrayShape(sema_.typeContext().get(base_type_id));
	const bool pointer_to_array_rows = result.base_shape.is_pointer_to_array && result.base_shape.known_dimensions.size() + 1 == chain.subscripts.size();
	if (getEffectiveArrayDimensionCountForCodegen(*result.base_decl) != chain.subscripts.size() &&
		!pointer_to_array_rows) {
		return std::nullopt;
	}
	return result;
}

std::optional<AstToIr::MultiDimPointeeDerefArrayAccess> AstToIr::resolveMultiDimPointeeDerefArrayBase(
	const MultiDimSubscriptChain& chain) {
	if (chain.subscripts.size() <= 1 || chain.root_expression == nullptr ||
		!std::holds_alternative<UnaryOperatorNode>(*chain.root_expression)) {
		return std::nullopt;
	}
	const UnaryOperatorNode& deref = std::get<UnaryOperatorNode>(*chain.root_expression);
	if (deref.op() != "*" || !deref.get_operand().is<ExpressionNode>()) {
		return std::nullopt;
	}
	const ExpressionNode& deref_operand_expr = deref.get_operand().as<ExpressionNode>();

	// Sema owns expression typing ([expr.unary.op]/1): prefer an existing
	// semantic slot, otherwise canonicalize the identifier's declaration type.
	CanonicalTypeId operand_type_id{};
	if (const auto operand_slot = sema_.getSlot(deref.get_operand());
		operand_slot.has_value() && operand_slot->has_type()) {
		operand_type_id = operand_slot->type_id;
	} else if (std::holds_alternative<IdentifierNode>(deref_operand_expr)) {
		const DeclarationNode* operand_decl = lookupDeclaration(
			std::get<IdentifierNode>(deref_operand_expr).name());
		if (operand_decl != nullptr) {
			operand_type_id = sema_.canonicalizeTypeForImplicitConversion(
				operand_decl->type_specifier_node());
		}
	}
	if (!operand_type_id) {
		return std::nullopt;
	}
	const CanonicalTypeDesc& desc = sema_.typeContext().get(operand_type_id);
	// C++20 [dcl.ptr]/1: only a declarator whose bounds bind inside the
	// pointer yields an array object on dereference, and every subscript in
	// the chain consumes one bound. The shape comes from the descriptor's
	// published structural identity.
	const PointerToArrayShape shape = sema_.pointerToArrayShape(desc);
	if (!shape.is_pointer_to_array || shape.known_dimensions.empty() ||
		shape.known_dimensions.size() +
			static_cast<size_t>(shape.has_unsized_outer_array_dimension) != chain.subscripts.size()) {
		return std::nullopt;
	}

	MultiDimPointeeDerefArrayAccess result;
	result.pointee_desc = desc;
	result.shape = shape;
	result.deref_operand = &deref_operand_expr;
	return result;
}

TypedValue AstToIr::lowerSubscriptIndex(const ArraySubscriptNode& subscript) {
	if (!subscript.index_expr().is<ExpressionNode>()) {
		throw InternalError("Array subscript index is not an expression");
	}
	TypedValue index = toTypedValue(visitExpressionNode(subscript.index_expr().as<ExpressionNode>()));
	if (std::holds_alternative<LocalVarId>(index.value) || std::holds_alternative<StringHandle>(index.value)) {
		// A named operand can change during a later operand's evaluation.
		const TempVar captured = var_counter.next();
		AssignmentOp copy;
		copy.result = captured;
		copy.rhs = index;
		index.value = captured;
		copy.lhs = index;
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(copy), subscript.bracket_token()));
	}
	return index;
}

TempVar AstToIr::emitRowMajorSubscriptIndex(const MultiDimSubscriptChain& chain, std::span<const size_t> dimensions,
	std::span<const std::optional<TypedValue>> leading_indices, const Token& token) {
	if (chain.subscripts.size() != dimensions.size() || dimensions.empty()) {
		throw InternalError("Row-major array access requires one index per dimension");
	}
	std::vector<size_t> strides(dimensions.size(), 1);
	for (size_t dimension = dimensions.size() - 1; dimension > 0; --dimension) {
		const size_t extent = dimensions[dimension];
		if (extent != 0 && strides[dimension] > std::numeric_limits<size_t>::max() / extent) {
			throw InternalError("Row-major array stride is not representable");
		}
		strides[dimension - 1] = strides[dimension] * extent;
	}

	const auto integerValue = [](IrValue value) { return makeTypedValue(TypeCategory::LongLong, SizeInBits{64}, value); };
	TypedValue flat_index = integerValue(0ULL);
	for (size_t index = 0; index < dimensions.size(); ++index) {
		const ArraySubscriptNode& subscript = *chain.subscripts[index];
		const bool index_captured = !leading_indices.empty() && leading_indices[index].has_value();
		TypedValue component = index_captured ? *leading_indices[index] : lowerSubscriptIndex(subscript);
		if (strides[index] != 1) {
			const TempVar scaled = var_counter.next();
			BinaryOp multiply;
			multiply.lhs = integerValue(static_cast<unsigned long long>(strides[index]));
			multiply.rhs = component;
			multiply.result = scaled;
			ir_.addInstruction(IrInstruction(IrOpcode::Multiply, std::move(multiply), token));
			component = integerValue(scaled);
		}

		const TempVar sum = var_counter.next();
		BinaryOp add;
		add.lhs = flat_index;
		add.rhs = component;
		add.result = sum;
		ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(add), token));
		flat_index = integerValue(sum);
	}
	return std::get<TempVar>(flat_index.value);
}

ExprResult AstToIr::emitSubscriptAccess(ArrayAccessOp access, TypeIndex result_type, SizeInBits result_size, PointerDepth result_pointer_depth,
	ValueStorage result_storage, ExpressionContext context, const Token& token) {
	access.element_pointer_depth = result_pointer_depth;
	const auto base_is_indirect_parameter = [&](std::variant<StringHandle, TempVar, LocalVarId> base) {
		const auto* spelling = std::get_if<StringHandle>(&base);
		if (spelling == nullptr || current_function_node_ == nullptr) {
			return false;
		}
		std::string_view object_name = spelling->view();
		const size_t dot = object_name.find('.');
		if (dot == std::string_view::npos) {
			return false;
		}
		object_name = object_name.substr(0, dot);
		for (const ASTNode& parameter : current_function_node_->parameter_nodes()) {
			if (!parameter.is<DeclarationNode>()) {
				continue;
			}
			const DeclarationNode& parameter_declaration = parameter.as<DeclarationNode>();
			if (parameter_declaration.identifier_token().value() != object_name) {
				continue;
			}
			const TypeSpecifierNode& parameter_type = parameter_declaration.type_specifier_node();
			return recordParameterIsPassedIndirectly(parameter_type.is_reference() || parameter_type.is_rvalue_reference(),
				is_struct_type(parameter_type.category()) && parameter_type.runtime_pointer_depth() == 0, getTypeSpecSizeBits(parameter_type),
				context_->isLLP64());
		}
		return false;
	};
	if (base_is_indirect_parameter(access.array)) {
		access.base_holds_address = true;
	}
	const bool result_is_record_object = result_storage != ValueStorage::ContainsAddress &&
		is_struct_type(result_type.category()) && result_pointer_depth.value == 0;
	const bool result_publishes_address = result_storage == ValueStorage::ContainsAddress || result_is_record_object;
	const TempVar result = var_counter.next();
	if (context == ExpressionContext::LValueAddress || result_storage == ValueStorage::ContainsAddress) {
		ComputeAddressOp address;
		address.result = result;
		address.base = access.array;
		// Legacy member-array loads name object.member and carry the byte offset separately.
		if (const auto* spelling = std::get_if<StringHandle>(&address.base)) {
			const std::string_view name = spelling->view();
			if (const size_t dot = name.find('.'); dot != std::string_view::npos) {
				address.base = StringTable::getOrInternStringHandle(name.substr(0, dot));
			}
		}
		address.base_storage = access.base_holds_address ? ValueStorage::ContainsAddress : ValueStorage::ContainsData;
		address.total_member_offset = static_cast<int>(access.member_offset);
		address.result_type_index = result_type;
		address.result_size_bits = result_size;
		ComputeAddressOp::ArrayIndex index;
		index.index = std::visit([](auto value) -> decltype(index.index) {
			if constexpr (std::is_same_v<decltype(value), double>) {
				throw InternalError("Array subscript index is not integral");
			} else {
				return value;
			}
		}, access.index.value);
		index.element_size_bits = SizeInBits{access.element_size_in_bits};
		index.index_type_index = access.index.type_index;
		index.index_size_bits = access.index.size_in_bits;
		address.array_indices.push_back(std::move(index));
		ir_.addInstruction(IrInstruction(IrOpcode::ComputeAddress, std::move(address), token));
		if (result_storage == ValueStorage::ContainsAddress) {
			setTempVarMetadata(result, TempVarMetadata::makeAddressOnly(result_type, result_size, ValueCategory::LValue));
		} else {
			LValueInfo lvalue(LValueInfo::Kind::Indirect, result);
			setTempVarMetadata(result, TempVarMetadata::makeLValue(lvalue, result_type.category(), result_size.value));
		}
		return makeExprResult(result_type, result_size, result, result_pointer_depth, ValueStorage::ContainsAddress);
	}

	LValueInfo lvalue(LValueInfo::Kind::ArrayElement, access.array, static_cast<int>(access.member_offset));
	lvalue.array_index = access.index.value;
	lvalue.base_holds_address = access.base_holds_address;
	setTempVarMetadata(result, TempVarMetadata::makeLValue(lvalue, TypeCategory::Invalid, 0));
	access.result = result;
	ir_.addInstruction(IrInstruction(IrOpcode::ArrayAccess, std::move(access), token));
	return makeExprResult(result_type, result_size, result, result_pointer_depth,
		result_publishes_address ? ValueStorage::ContainsAddress : ValueStorage::ContainsData);
}

ExprResult AstToIr::generateArraySubscriptIr(const ArraySubscriptNode& arraySubscriptNode,
											 ExpressionContext context) {
	// If sema resolved this subscript to operator[], dispatch to member function call IR.
	ResolvedFunctionQueryResult op_subscript_query =
		sema_.parserSemanticServices().getResolvedOpSubscriptQuery(&arraySubscriptNode);
	if (op_subscript_query.state == ResolvedFunctionQueryResult::State::Available) {
		const FunctionDeclarationNode* op_subscript = op_subscript_query.function;
		ChunkedVector<ASTNode> args;
		args.push_back(arraySubscriptNode.index_expr());
		CallExprNode member_call = makeResolvedMemberCallExpr(
			arraySubscriptNode.array_expr(),
			*op_subscript,
			std::move(args),
			arraySubscriptNode.bracket_token());
		return generateMemberFunctionCallIr(member_call, context);
	}
	if (sema_normalized_current_function_ &&
		op_subscript_query.state == ResolvedFunctionQueryResult::State::NotYetAnalyzed) {
		throw InternalError("Normalized operator[] query remained NotYetAnalyzed");
	}

	const Token& token = arraySubscriptNode.bracket_token();
	std::optional<TypeSpecifierNode> subscript_result_type;
	std::optional<int> subscript_size_bits;
	if (const auto slot = sema_.getSlotBySyntaxHandle(&arraySubscriptNode); slot && slot->has_type()) {
		subscript_result_type = materializeCanonicalTypeSpecifier(sema_.typeContext().get(slot->type_id));
		if (const auto size = sema_.getTypeSizeBytes(slot->type_id); size && *size <= std::numeric_limits<int>::max() / 8) {
			subscript_size_bits = static_cast<int>(*size * 8);
		}
	}
	const bool subscript_result_is_array = subscript_result_type && (subscript_result_type->has_ordered_declarator()
		? orderedSpecifierIsArrayObject(*subscript_result_type) : subscript_result_type->is_array_object());
	// The selected object and its stride come from the canonical operand shape.
	// `subscript_size_bits` describes the expression result, which sema may have
	// already converted to the decayed pointer type (int* for `grid[1]` of
	// int[2][3]); using that width as the stride lands on the previous row.
	const std::optional<CanonicalArrayDecayStep> canonical_decay_step = canonicalArrayDecayStepForOperand(arraySubscriptNode.array_expr());
	const std::optional<int> canonical_stride_bits = canonical_decay_step.has_value() ? std::optional<int>(canonical_decay_step->element_size_bits) : std::nullopt;
	using OperandOrder = ArraySubscriptNode::OperandOrder;
	std::optional<TypedValue> leading_index;
	if (arraySubscriptNode.operandOrder() == OperandOrder::IndexFirst) {
		leading_index = lowerSubscriptIndex(arraySubscriptNode);
	}
	const auto captureBaseAddress = [&](ArrayAccessOp& access) {
		if (!access.base_holds_address || std::holds_alternative<TempVar>(access.array)) {
			return;
		}
		IrValue source;
		if (const auto* name = std::get_if<StringHandle>(&access.array)) {
			const std::string_view spelling = name->view();
			source = StringTable::getOrInternStringHandle(spelling.substr(0, spelling.find('.')));
		} else {
			source = std::get<LocalVarId>(access.array);
		}

		const TempVar captured = var_counter.next();
		AssignmentOp copy;
		copy.result = captured;
		copy.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{POINTER_SIZE_BITS}, captured);
		copy.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{POINTER_SIZE_BITS}, source);
		copy.dereference_rhs_references = false;
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(copy), token));
		access.array = captured;
	};
	const auto getIndex = [&](ArrayAccessOp& access) {
		captureBaseAddress(access);
		return leading_index ? *leading_index : lowerSubscriptIndex(arraySubscriptNode);
	};
	const auto lowerLeadingIndices = [&](const MultiDimSubscriptChain& chain) {
		std::vector<std::optional<TypedValue>> indices;
		// Index-first operands run while descending toward the base. The
		// remaining indices run on the way back out, in row-major order.
		for (size_t remaining = chain.subscripts.size(); remaining > 0; --remaining) {
			const ArraySubscriptNode* step = chain.subscripts[remaining - 1];
			if (step->operandOrder() != OperandOrder::IndexFirst) {
				continue;
			}
			if (indices.empty()) {
				indices.resize(chain.subscripts.size());
			}
			indices[remaining - 1] = step == &arraySubscriptNode ? *leading_index : lowerSubscriptIndex(*step);
		}
		return indices;
	};
	const auto emitScalarAccess = [&](ArrayAccessOp access, PointerDepth pointer_depth, std::optional<int> stride_override) {
		if (subscript_result_type && subscript_result_type->runtime_pointer_depth() > 0) {
			pointer_depth = PointerDepth{static_cast<int>(subscript_result_type->runtime_pointer_depth())};
			if (!stride_override.has_value()) {
				access.element_size_in_bits = POINTER_SIZE_BITS;
			}
		}
		const int stride_bits = stride_override.value_or(access.element_size_in_bits);
		access.element_size_in_bits = stride_bits;
		// The result keeps the width sema published (possibly the decayed
		// pointer), while the stride advances by the selected object's size.
		const SizeInBits size{subscript_size_bits.value_or(stride_bits)};
		const TypeIndex type = access.element_type_index;
		return emitSubscriptAccess(std::move(access), type, size, pointer_depth, ValueStorage::ContainsData, context, token);
	};
	const auto emitFlattenedAccess = [&](ArrayAccessOp access, const MultiDimSubscriptChain& chain, std::span<const size_t> dimensions,
		std::span<const std::optional<TypedValue>> leading_indices, PointerDepth pointer_depth) {
		captureBaseAddress(access);
		const TempVar flat_index = emitRowMajorSubscriptIndex(chain, dimensions, leading_indices, token);
		access.index = makeTypedValue(TypeCategory::LongLong, SizeInBits{64}, flat_index);
		// The flattened row-major index already encodes every extent stride.
		return emitScalarAccess(std::move(access), pointer_depth, std::nullopt);
	};

	auto materializeMemberArrayBase = [&](const ExpressionNode& member_expression,
										  ExpressionContext member_context) -> std::variant<StringHandle, TempVar, LocalVarId> {
		const ExprResult member_result = visitExpressionNode(member_expression, member_context);
		if (const auto* temp_var = std::get_if<TempVar>(&member_result.value)) {
			return *temp_var;
		}
		if (const auto* local_id = std::get_if<LocalVarId>(&member_result.value)) {
			return *local_id;
		}
		if (const auto* string = std::get_if<StringHandle>(&member_result.value)) {
			return *string;
		}
		throw InternalError("Array member expression produced an unsupported base operand");
	};

	// Generate IR for array[index] expression
	// This computes the address: base_address + (index * element_size)

	const ASTNode& array_expr_node = arraySubscriptNode.array_expr();

	// Check for multidimensional array access pattern (arr[i][j])
	// If the array expression is itself an ArraySubscriptNode, we have a multidimensional access
	const ExpressionNode& array_expr = array_expr_node.as<ExpressionNode>();
	FLASH_LOG_FORMAT(Codegen, Debug, "generateArraySubscriptIr: array_expr is ArraySubscriptNode = {}",
					 std::holds_alternative<ArraySubscriptNode>(array_expr));
	if (std::holds_alternative<ArraySubscriptNode>(array_expr)) {
		const MultiDimSubscriptChain multi_dim_chain = collectMultiDimSubscriptChain(arraySubscriptNode);
		// C++20 [dcl.ptr]/1, [expr.sub]/1: a subscript chain rooted at a
		// pointer-to-array dereference indexes the pointee array object. Each
		// subscript consumes one bound, so (*p)[i][j] over T(*)[2][4] reads
		// element p[i][j] with row-major strides ([dcl.array]/1). The whole
		// chain is flattened here, mirroring the identifier and member
		// multidimensional collectors below.
		auto pointee_deref_multi_dim = resolveMultiDimPointeeDerefArrayBase(multi_dim_chain);
		if (pointee_deref_multi_dim) {
			const CanonicalTypeDesc& pointee_desc = pointee_deref_multi_dim->pointee_desc;
			const TypeCategory element_type = pointee_desc.category();
			TypeIndex element_type_index = pointee_desc.type_index;
			int element_size_bits = get_type_size_bits(element_type);
			if (element_size_bits == 0 && element_type_index.is_valid()) {
				TypeSpecifierNode element_type_spec(
					element_type_index.withCategory(element_type),
					SizeInBits{0},
					Token{},
					CVQualifier::None,
					ReferenceQualifier::None);
				element_size_bits = queryConcreteAliasResolvedTypeSizeBits(element_type_spec).size_bits;
			}
			if (element_size_bits <= 0) {
				throw InternalError("Pointer-to-array subscript could not resolve element size");
			}
			const PointerToArrayShape& shape = pointee_deref_multi_dim->shape;
			std::vector<size_t> dim_sizes;
			dim_sizes.reserve(shape.known_dimensions.size() + static_cast<size_t>(shape.has_unsized_outer_array_dimension));
			if (shape.has_unsized_outer_array_dimension) {
				// The unknown outer extent affects the number of rows, but not the
				// stride within a row. Zero is safe here because stride calculation
				// only multiplies extents following the current dimension.
				dim_sizes.push_back(0);
			}
			dim_sizes.insert(dim_sizes.end(), shape.known_dimensions.begin(), shape.known_dimensions.end());

			const auto leading_indices = lowerLeadingIndices(multi_dim_chain);
			const TempVar address = var_counter.next();
			const ExprResult pointer = visitExpressionNode(*pointee_deref_multi_dim->deref_operand);
			AssignmentOp copy;
			copy.result = address;
			copy.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{POINTER_SIZE_BITS}, address);
			copy.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{POINTER_SIZE_BITS}, toIrValue(pointer.value));
			copy.dereference_rhs_references = false;
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(copy), token));

			ArrayAccessOp access;
			access.array = address;
			access.base_holds_address = true;
			access.element_type_index = element_type_index.withCategory(element_type);
			access.element_size_in_bits = element_size_bits;
			return emitFlattenedAccess(std::move(access), multi_dim_chain, dim_sizes, leading_indices, PointerDepth{});
		}

		// First check if this is a multidimensional member array access (obj.arr[i][j])
		auto member_multi_dim = resolveMultiDimMemberArrayBase(multi_dim_chain);
		FLASH_LOG_FORMAT(Codegen, Debug, "Member multidim check: is_valid={}", member_multi_dim.has_value());

		if (member_multi_dim && member_multi_dim->member_info) {
			FLASH_LOG(Codegen, Debug, "Flattening multidimensional member array access!");
			// We have a valid multidimensional member array access
			// For obj.arr[M][N] accessed as obj.arr[i][j], compute flat_index = i*N + j

			const StructMember* member = member_multi_dim->member_info;
			TypeCategory element_type = member->memberType();
			TypeIndex element_type_index = member->type_index;
			int base_element_size = deriveElementStrideBitsFromType(element_type, element_type_index, static_cast<int>(member->size * 8));
			PointerDepth element_pointer_depth{};
			if (member->is_array && member->canonical_type_id) {
				TypeSpecifierNode element_spec = typeSpecifierFromStructMemberProjection(*member);
				if (element_spec.has_ordered_declarator()) {
					while (element_spec.has_ordered_declarator() &&
						(element_spec.declarator_components().front().kind == DeclaratorComponentKind::Array ||
							 element_spec.declarator_components().front().kind == DeclaratorComponentKind::UnknownBoundArray)) {
						if (!element_spec.remove_outermost_ordered_declarator_component()) {
							throw InternalError("Multidimensional member TypeId lost an array component");
						}
					}
				} else {
					if (!element_spec.is_array()) {
						throw InternalError("Multidimensional member TypeId lost its array shape");
					}
					element_spec.set_array_dimensions({});
				}
				element_type = element_spec.category();
				element_type_index = element_spec.type_index().withCategory(element_type);
				base_element_size = queryConcreteAliasResolvedTypeSizeBits(element_spec).size_bits;
				element_pointer_depth = PointerDepth{static_cast<int>(element_spec.runtime_pointer_depth())};
				if (base_element_size <= 0) {
					throw InternalError("Multidimensional member element TypeId has no concrete object size");
				}
			}

			// A pointer-to-array member has one extra outer pointer subscript
			// before the dimensions bound inside the pointer, e.g. p[0][i] for
			// T (*p)[N]. The identifier path uses the same leading extent.
			const bool pointer_to_array_rows =
				member_multi_dim->member_shape.is_pointer_to_array &&
				member_multi_dim->member_shape.known_dimensions.size() + 1 == multi_dim_chain.subscripts.size();
			std::vector<size_t> dim_sizes;
			dim_sizes.reserve(member->array_dimensions.size() + static_cast<size_t>(pointer_to_array_rows));
			if (pointer_to_array_rows) {
				dim_sizes.push_back(1);
			}
			dim_sizes.insert(dim_sizes.end(), member->array_dimensions.begin(), member->array_dimensions.end());

			const auto leading_indices = lowerLeadingIndices(multi_dim_chain);

			// Generate single array access with flat index
			// A local object is named by its numeric id so a shadowed array member
			// is not read from the outer object of the same spelling. Non-locals
			// keep the object.member qualified spelling.
			std::variant<StringHandle, TempVar, LocalVarId> base_object;
			int64_t access_member_offset = member_multi_dim->object_relative_offset;
			const bool member_stores_address =
				member->is_reference() || member->is_rvalue_reference() ||
				(member->pointer_depth > 0 && !member->is_array);
			if (pointer_to_array_rows || member_stores_address) {
				if (multi_dim_chain.root_expression == nullptr) {
					throw InternalError("Address-based member array subscript has no member expression");
				}
				const bool is_reference_member = member->is_reference() || member->is_rvalue_reference();
				base_object = materializeMemberArrayBase(
					*multi_dim_chain.root_expression,
					is_reference_member ? ExpressionContext::LValueAddress : ExpressionContext::Load);
				access_member_offset = 0;
			} else if (const auto* local_id = std::get_if<LocalVarId>(&member_multi_dim->object_key)) {
				base_object = *local_id;
			} else {
				base_object = member_multi_dim->qualified_member_name;
			}

			// The base operand holds an address when the member is a reference or
			// pointer, or when the object itself is a reference/pointer. Otherwise
			// the flattened access indexes inline member storage.
			const bool member_base_holds_address = member_stores_address || member_multi_dim->object_is_address;

			ArrayAccessOp access;
			access.array = base_object;
			access.member_offset = access_member_offset;
			access.base_holds_address = member_base_holds_address;
			access.element_type_index = element_type_index.withCategory(element_type);
			access.element_size_in_bits = base_element_size;
			return emitFlattenedAccess(std::move(access), multi_dim_chain, dim_sizes, leading_indices, element_pointer_depth);
		}

		// This could be a multidimensional array access
		auto multi_dim = resolveMultiDimIdentifierArrayBase(multi_dim_chain);

		if (multi_dim) {
			// We have a valid multidimensional array access
			// For arr[M][N][P] accessed as arr[i][j][k], compute flat_index = i*N*P + j*P + k

			const auto& type_node = multi_dim->base_decl->type_specifier_node();
			int element_size_bits = static_cast<int>(type_node.size_in_bits());
			TypeIndex element_type_index = (type_node.category() == TypeCategory::Struct) ? type_node.type_index() : nativeTypeIndex(type_node.type());

			if (element_size_bits == 0) {
				element_size_bits = queryConcreteAliasResolvedTypeSizeBits(type_node).size_bits;
			}

			// Get all dimension sizes
			std::vector<size_t> dim_sizes = getEffectiveArrayDimensionsForCodegen(*multi_dim->base_decl);
			const bool pointer_to_array_rows =
				multi_dim->base_shape.is_pointer_to_array &&
				multi_dim->base_shape.known_dimensions.size() + 1 == multi_dim_chain.subscripts.size();
			if (pointer_to_array_rows) {
				dim_sizes.clear();
				dim_sizes.push_back(1);
				dim_sizes.insert(dim_sizes.end(), multi_dim->base_shape.known_dimensions.begin(), multi_dim->base_shape.known_dimensions.end());
			}
			// A reference bound to an array stores the array address, exactly like
			// a pointer-to-array, so the flattened access must index through the
			// stored pointer rather than treat the frame slot as inline elements.
			// The extents already match the subscript count, so dim_sizes stays as
			// returned by the declaration instead of being prepended with a row.
			const bool reference_to_array =
				(type_node.is_reference() || type_node.is_rvalue_reference()) && type_node.is_array();
			const bool index_through_stored_address = pointer_to_array_rows || reference_to_array;

			if (dim_sizes.size() == multi_dim_chain.subscripts.size()) {
				const auto leading_indices = lowerLeadingIndices(multi_dim_chain);
				ArrayAccessOp access;
				access.array = toVariableBase(multi_dim->base_array_name);
				access.base_holds_address = index_through_stored_address;
				access.element_type_index = element_type_index;
				access.element_size_in_bits = element_size_bits;
				return emitFlattenedAccess(std::move(access), multi_dim_chain, dim_sizes, leading_indices, PointerDepth{});
			}
		}

		// A braced array prvalue has no declaration. Its type carries the bounds,
		// and the temporary's address is indexed with the same row-major strides
		// as a declared array of that type.
		if (multi_dim_chain.root_expression != nullptr && std::holds_alternative<ConstructorCallNode>(*multi_dim_chain.root_expression)) {
			const ConstructorCallNode& constructed_array = std::get<ConstructorCallNode>(*multi_dim_chain.root_expression);
			const TypeSpecifierNode& array_type = constructed_array.type_node();
			noteCanonicalShapeImport(
				requireFrontendContext().canonicalTypes(), array_type, CanonicalShapeSite::IrGenerator_MemberAccess_ArrayExtent);
			std::vector<size_t> extent_storage;
			const std::span<const size_t> dimensions = copyRequiredArrayExtents(requireFrontendContext().canonicalTypes(), array_type, extent_storage);
			if (constructed_array.isAggregateInitialization() && array_type.is_array() && dimensions.size() == multi_dim_chain.subscripts.size()) {
				const TypeCategory element_type = array_type.category();
				const int element_size_bits = get_type_size_bits(element_type);
				if (element_size_bits <= 0) {
					throw InternalError("Array prvalue subscript could not resolve the element size");
				}
				const auto leading_indices = lowerLeadingIndices(multi_dim_chain);
				const ExprResult array_address = visitExpressionNode(*multi_dim_chain.root_expression);
				const TempVar* address_temp = std::get_if<TempVar>(&array_address.value);
				if (address_temp == nullptr) {
					throw InternalError("Array prvalue subscript did not receive the temporary address");
				}
				ArrayAccessOp access;
				access.array = *address_temp;
				access.base_holds_address = true;
				access.element_type_index = nativeTypeIndex(element_type);
				access.element_size_in_bits = element_size_bits;
				return emitFlattenedAccess(std::move(access), multi_dim_chain, dimensions, leading_indices, PointerDepth{});
			}
		}
	}

	// Check if the array expression is a member access (e.g., obj.array[index])
	if (!subscript_result_is_array && std::holds_alternative<MemberAccessNode>(array_expr)) {
		const MemberAccessNode& member_access = std::get<MemberAccessNode>(array_expr);
		const ASTNode& object_node = member_access.object();
		std::string_view member_name = member_access.member_name();
		// Handle simple case: obj.array[index]
		if (object_node.is<ExpressionNode>()) {
			const ExpressionNode& obj_expr = object_node.as<ExpressionNode>();
			if (std::holds_alternative<IdentifierNode>(obj_expr)) {
				const IdentifierNode& object_ident = std::get<IdentifierNode>(obj_expr);
				std::string_view object_name = object_ident.name();
				// Look up the object to get struct type (also checks global scope for global vars)
				const std::optional<ASTNode> symbol = lookupSymbol(object_name);
				auto emitResolvedArrayAccess = [&](TypeCategory element_type,
												  int element_size_bits,
												  TypeIndex element_type_index,
												  std::variant<StringHandle, TempVar, LocalVarId> base_object,
												  int64_t member_offset,
												  bool base_is_address) -> ExprResult {
					ArrayAccessOp access;
					access.element_type_index = element_type_index.withCategory(element_type);
					access.element_size_in_bits = element_size_bits;
					access.array = base_object;
					access.member_offset = member_offset;
					access.base_holds_address = base_is_address;
					access.index = getIndex(access);
					return emitScalarAccess(std::move(access), PointerDepth{}, canonical_stride_bits);
				};

				const DeclarationNode* member_decl_ptr = symbol.has_value() ? get_decl_from_symbol(*symbol) : nullptr;
				if (member_decl_ptr) {
					const auto& type_node = member_decl_ptr->type_specifier_node();
					if (is_struct_type(type_node.category())) {
						TypeIndex struct_type_index = type_node.type_index();
						if (struct_type_index.is_valid()) {
							auto member_result = FlashCpp::gLazyMemberResolver.resolve(
								struct_type_index,
								StringTable::getOrInternStringHandle(std::string(member_name)));

							if (member_result) {
								const StructMember* member = member_result.member;
								TypeCategory element_type = member->memberType();
								int element_size_bits = static_cast<int>(member->size * 8);
								if (member->is_array && !member->array_dimensions.empty()) {
									size_t total_elements = 1;
									for (auto dim : member->array_dimensions)
										total_elements *= dim;
									if (total_elements > 0)
										element_size_bits /= static_cast<int>(total_elements);
								} else {
									int base_element_size = get_type_size_bits(element_type);
									if (base_element_size > 0 && element_size_bits > base_element_size)
										element_size_bits = base_element_size;
								}

								// Prefer the object's numeric id for a local so a
								// shadowed member array is not read from the outer
								// object; non-locals keep the qualified spelling.
								std::variant<StringHandle, TempVar, LocalVarId> base_object;
								int64_t access_member_offset = static_cast<int64_t>(member_result.adjusted_offset);
								const bool member_stores_address =
									member->is_reference() || member->is_rvalue_reference() ||
									(member->pointer_depth > 0 && !member->is_array);
								if (member_stores_address) {
									base_object = materializeMemberArrayBase(
										array_expr,
										member->is_reference() || member->is_rvalue_reference()
											? ExpressionContext::LValueAddress
											: ExpressionContext::Load);
									access_member_offset = 0;
								} else {
									const VariableKey object_key = resolvedVariableKey(
										StringTable::getOrInternStringHandle(object_name));
									if (const auto* local_id = std::get_if<LocalVarId>(&object_key)) {
										base_object = *local_id;
									} else if (const auto* storage_name = std::get_if<StringHandle>(&object_key); storage_name != nullptr) {
										base_object = StringTable::getOrInternStringHandle(
											StringBuilder().append(storage_name->view()).append(".").append(member_name));
									} else {
										base_object = StringTable::getOrInternStringHandle(
											StringBuilder().append(object_name).append(".").append(member_name));
									}
								}
								// The operand holds an address when it is a materialized
								// member pointer/reference or when the object itself is indirect.
								const bool base_holds_address = member_stores_address ||
									type_node.is_reference() || type_node.is_rvalue_reference() ||
									type_node.runtime_pointer_depth() > 0;
								return emitResolvedArrayAccess(
									element_type,
									element_size_bits,
									member->type_index,
									base_object,
									access_member_offset,
									base_holds_address);
							}
						}
					}
				} else {
					auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(object_name));
					if (type_it != getTypesByNameMap().end() && type_it->second->isStruct()) {
						const StructTypeInfo* struct_info = type_it->second->getStructInfo();
						if (struct_info) {
							auto [static_member, owner_struct] = struct_info->findStaticMemberRecursive(
								StringTable::getOrInternStringHandle(member_name));
							if (static_member && owner_struct && static_member->is_array) {
								TypeCategory element_type = static_member->memberType();
								int element_size_bits = static_cast<int>(static_member->size * 8);
								if (!static_member->array_dimensions.empty()) {
									size_t total_elements = 1;
									for (auto dim : static_member->array_dimensions)
										total_elements *= dim;
									if (total_elements > 0)
										element_size_bits /= static_cast<int>(total_elements);
								} else {
									int base_element_size = get_type_size_bits(element_type);
									if (base_element_size > 0 && element_size_bits > base_element_size)
										element_size_bits = base_element_size;
								}

								const NameMangling::MangledName canonical_static_name =
									NameMangling::tryGenerateCanonicalDataMemberSymbolName(*owner_struct, *static_member);
								StringHandle qualified_name = canonical_static_name.empty()
									? StringTable::getOrInternStringHandle(StringBuilder()
										.append(StringTable::getStringView(owner_struct->getName())).append("::"sv).append(member_name).commit())
									: static_cast<StringHandle>(canonical_static_name);
								return emitResolvedArrayAccess(
									element_type,
									element_size_bits,
									static_member->type_index,
									qualified_name,
									0,
									static_member->is_reference() || static_member->is_rvalue_reference() ||
										(static_member->pointer_depth > 0 && !static_member->is_array));
							}
						}
					}
				}
			}
		}
	}

	// Fall back to default handling for regular arrays
	// Get the array expression (should be an identifier for now)
	if (!subscript_result_is_array && std::holds_alternative<IdentifierNode>(array_expr)) {
		const IdentifierNode& arr_ident = std::get<IdentifierNode>(array_expr);
		if (current_struct_name_.isValid() && !lookupDeclaration(arr_ident.name())) {
			auto type_it = getTypesByNameMap().find(current_struct_name_);
			if (type_it != getTypesByNameMap().end() && type_it->second->isStruct()) {
				if (auto member_result = FlashCpp::gLazyMemberResolver.resolve(
						type_it->second->type_index_,
						StringTable::getOrInternStringHandle(arr_ident.name()))) {
					const StructMember* member = member_result.member;
					if (member->is_array) {
						TypeCategory element_type = member->memberType();
						int element_size_bits = static_cast<int>(member->size * 8);
						if (!member->array_dimensions.empty()) {
							size_t total_elements = 1;
							for (size_t dim : member->array_dimensions) {
								total_elements *= dim;
							}
							if (total_elements > 0) {
								element_size_bits /= static_cast<int>(total_elements);
							}
						}

						ArrayAccessOp access;
						access.array = StringTable::getOrInternStringHandle("this"sv);
						access.member_offset = static_cast<int64_t>(member_result.adjusted_offset);
						access.base_holds_address = true;
						access.element_type_index = member->type_index.withCategory(element_type);
						access.element_size_in_bits = element_size_bits;
						access.index = getIndex(access);
						return emitScalarAccess(std::move(access), PointerDepth{}, canonical_stride_bits);
					}
				}
			}
		}
	}

	ExprResult array_result = visitExpressionNode(array_expr_node.as<ExpressionNode>());

	// Get array type information
	TypeCategory element_type = array_result.typeEnum();
	int element_size_bits = array_result.size_in_bits.value;

	// Check if this is a pointer type (e.g., int* arr)
	// If so, we need to get the base type size, not the pointer size (64)
	// Look up the identifier to get the actual type info
	bool base_holds_address = false;
	TypeIndex element_type_index = TypeIndex{}; // Track type_index for struct elements
	int element_pointer_depth = 0; // Track pointer depth for pointer array elements
	bool applied_subscript_pointer_conversion = false;

	// Bases reached through expressions (e.g. (*ptr)[i] on a pointer-to-array
	// of structs) carry their pointee identity in the result type; adopt it so
	// downstream member access keeps the struct TypeIndex.
	if (!element_type_index.is_valid() && array_result.type_index.is_valid()) {
		element_type_index = array_result.type_index;
	}

	if (array_expr_node.is<ExpressionNode>()) {
		const auto slot = sema_.getSlot(array_expr_node);
		if (slot.has_value() && slot->has_cast()) {
			const ImplicitCastInfo& cast_info =
				sema_.castInfoTable()[slot->cast_info_index.value - 1];
			const CanonicalTypeDesc& source_desc = sema_.typeContext().get(cast_info.source_type_id);
			const CanonicalTypeDesc& target_desc = sema_.typeContext().get(cast_info.target_type_id);
			if (cast_info.cast_kind == StandardConversionKind::UserDefined && source_desc.category() == TypeCategory::Struct) {
				const CanonicalTypeId element_type_id = sema_.structPointerConversionElementType(cast_info.target_type_id);
				if (!element_type_id) {
					throw InternalError("Sema-selected subscript conversion has no element type");
				}
				const TypeInfo* const source_type_info = tryGetTypeInfo(source_desc.type_index);
				if (source_type_info == nullptr || !cast_info.selected_conversion_function) {
					throw InternalError("Sema must select the struct-to-pointer subscript conversion");
				}
				if (auto converted = emitSemaSelectedConversionOperatorCall(array_result, *source_type_info, cast_info, target_desc.category(),
					arraySubscriptNode.bracket_token(), ExpressionContext::Load)) {
					array_result = *converted;
					const CanonicalTypeDesc& element_desc = sema_.typeContext().get(element_type_id);
					element_type = element_desc.category();
					element_type_index = element_desc.type_index.withCategory(element_type);
					element_pointer_depth = static_cast<int>(element_desc.pointer_levels.size());
					element_size_bits = element_pointer_depth > 0
											? POINTER_SIZE_BITS
											: get_type_size_bits(element_type);
					if (element_size_bits == 0 && element_type_index.is_valid()) {
						TypeSpecifierNode element_spec(
							element_type_index.withCategory(element_type),
							SizeInBits{0},
							Token{},
							CVQualifier::None,
							ReferenceQualifier::None);
						element_size_bits = queryConcreteAliasResolvedTypeSizeBits(element_spec).size_bits;
					}
					base_holds_address = true;
					applied_subscript_pointer_conversion = true;
				} else {
					throw InternalError("Sema-selected subscript conversion failed to lower");
				}
			}
		}
	}
	const ExpressionNode& arr_expr = array_expr_node.as<ExpressionNode>();
	if (!applied_subscript_pointer_conversion && std::holds_alternative<IdentifierNode>(arr_expr)) {
		const IdentifierNode& arr_ident = std::get<IdentifierNode>(arr_expr);
		const DeclarationNode* decl_ptr = lookupDeclaration(arr_ident.name());
		if (decl_ptr) {
			const auto& type_node = decl_ptr->type_specifier_node();

			// Capture type_index for struct and native types (important for member access on array elements)
			if (type_node.category() == TypeCategory::Struct) {
				element_type_index = type_node.type_index();
			} else {
				element_type_index = nativeTypeIndex(type_node.type());
			}

			// A pointer-to-array declarator stores its bound on the declaration
			// node but denotes a scalar pointer object, not an array object.
			const bool base_is_array_object = decl_ptr->denotes_array_object();
			const bool reference_to_array = decl_ptr->denotes_reference_to_array();
			const bool base_uses_array_elements = base_is_array_object || reference_to_array;
			if (reference_to_array) {
				base_holds_address = true;
			}

			// For array types, ALWAYS get the element size from type_node, not from array_operands
			// array_operands[1] contains 64 (pointer size) for arrays, not the element size
			if (base_uses_array_elements) {
				// Check if this is an array of pointers (e.g., int* ptrs[3])
				// In this case, the element size should be the pointer size (64 bits), not the base type size
				if (type_node.hasPointerElement()) {
					// Array of pointers: element size is always 64 bits (pointer size)
					element_size_bits = 64;
					// Track pointer depth for the array element (e.g., for int* arr[3], element has pointer_depth=1)
					element_pointer_depth = static_cast<int>(type_node.elementPointerDepth());
				} else {
					// Get the element size from type_node
					element_size_bits = static_cast<int>(type_node.size_in_bits());
					if (element_size_bits == 0) {
						element_size_bits = queryConcreteAliasResolvedTypeSizeBits(type_node).size_bits;
					}
				}
			}
			// For array parameters with explicit size (e.g., reference-to-array params),
			// we need pointer indirection
			// NOTE: Local arrays with explicit size (e.g., int arr[3]) are NOT pointers
			// EXCEPTION: Reference-to-array parameters (e.g., int (&arr)[3]) ARE pointers
			// Missing canonical shape: declaration array bound expression.
			if (base_uses_array_elements && decl_ptr->array_size().has_value()) {
				// Check if this is a reference to an array (parameter)
				// References to arrays need pointer indirection
				if (type_node.is_reference() || type_node.is_rvalue_reference()) {
					base_holds_address = true;
				}
				// Local arrays with explicit size are NOT pointers (they're actual arrays on stack)
				// We don't set base_holds_address for non-reference arrays
			}
			// For pointer types or reference types (not arrays), get the pointee size.
			// A pointer-to-array declarator takes this branch even though the
			// declaration retains array extents for its pointee.
			else if (!base_uses_array_elements && (type_node.runtime_pointer_depth() > 0 || type_node.is_reference() || type_node.is_rvalue_reference())) {
				if (type_node.runtime_pointer_depth() > 1) {
					element_size_bits = POINTER_SIZE_BITS;
					element_pointer_depth = static_cast<int>(type_node.runtime_pointer_depth() - 1);
				} else {
					// Single-level pointer/reference indexing yields the base object.
					element_size_bits = static_cast<int>(type_node.size_in_bits());
					if (element_size_bits == 0) {
						element_size_bits = queryConcreteAliasResolvedTypeSizeBits(type_node).size_bits;
					}
					if (element_size_bits == 0) {
						element_size_bits = get_type_size_bits(type_node.category());
					}
				}
				base_holds_address = true; // This is a pointer or reference, not an actual array
			}
		}
	}

	// Fix element size for array members accessed through TempVar (e.g., vls.values[i],
	// holder.items[i]). When the base comes from member access we can accidentally carry the
	// TOTAL array size instead of the single-element stride. Apply the canonical derivation
	// only for non-pointer elements: for pointer results (e.g. built-in subscript on a
	// conversion returning T**), the carry-through size is already the correct pointer width
	// and re-deriving from the pointee category would incorrectly shrink the load width.
	if (std::holds_alternative<TempVar>(array_result.value) && element_pointer_depth == 0) {
		element_size_bits = deriveElementStrideBitsFromType(
			element_type, element_type_index, element_size_bits);
	}

	// Built-in subscripting selects one pointer/array step. For an ordered
	// interleaved declarator the flat projection cannot describe that step, so
	// derive the selected object from the sema-published canonical type. The
	// selected object's size is the pointer stride; an array result decays to a
	// pointer to its element for the enclosing expression.
	const bool has_structural_result_shape = subscript_result_type &&
		(subscript_result_type->has_ordered_declarator() || subscript_result_is_array || subscript_size_bits.has_value());
	if (subscript_size_bits) {
		element_size_bits = *subscript_size_bits;
	} else if (has_structural_result_shape) {
		if (const auto selected_size = tryGetOrderedAwareTypeSize(*subscript_result_type)) {
			element_size_bits = static_cast<int>(*selected_size * 8);
		}
	}

	TypeCategory result_type = element_type;
	TypeIndex result_type_index = element_type_index;
	int result_size_bits = element_size_bits;
	int result_pointer_depth = element_pointer_depth;
	if (has_structural_result_shape) {
		if (subscript_result_is_array) {
			TypeSpecifierNode element_type_spec = orderedArrayElementType(*subscript_result_type);
			if (!element_type_spec.has_ordered_declarator()) {
				element_type_spec.set_array_dimensions({});
			}
			if (const std::optional<size_t> element_size =
					tryGetOrderedAwareTypeSize(element_type_spec);
				element_size.has_value()) {
				result_type = element_type_spec.category();
				result_type_index = element_type_spec.type_index().withCategory(
					element_type_spec.category());
				result_size_bits = static_cast<int>(*element_size * 8);
				result_pointer_depth = static_cast<int>(
					element_type_spec.runtime_pointer_depth());
			}
		} else {
			result_type = subscript_result_type->category();
			result_type_index = subscript_result_type->type_index().withCategory(
				subscript_result_type->category());
			result_pointer_depth = static_cast<int>(
				subscript_result_type->runtime_pointer_depth());
		}
	}

	// If the array expression resolved to a TempVar that actually refers to a member,
	// recover the qualified name and offset from its lvalue metadata so we don't lose
	// struct/offset information (important for member arrays).
	std::variant<StringHandle, TempVar, LocalVarId> base_variant;
	int base_member_offset = 0;
	bool base_is_pointer_to_member = false;
	bool base_resolved_from_member_lvalue = false;
	if (applied_subscript_pointer_conversion) {
		base_variant = std::get<TempVar>(array_result.value);
	} else if (std::holds_alternative<MemberAccessNode>(array_expr)) {
		// For a member array, use its name and offset within the object.
		const auto& member_access = std::get<MemberAccessNode>(array_expr);
		if (member_access.object().is<ExpressionNode>()) {
			const ExpressionNode& obj_expr = member_access.object().as<ExpressionNode>();
			if (std::holds_alternative<IdentifierNode>(obj_expr)) {
				const auto& object_ident = std::get<IdentifierNode>(obj_expr);
				std::string_view object_name = object_ident.name();
				auto symbol = lookupSymbol(object_name);
				const DeclarationNode* decl_node = symbol.has_value() ? get_decl_from_symbol(*symbol) : nullptr;
				if (symbol.has_value() && decl_node) {
					const auto& type_node = decl_node->type_specifier_node();
					if (is_struct_type(type_node.category()) && type_node.type_index().is_valid()) {
						auto member_result = FlashCpp::gLazyMemberResolver.resolve(
							type_node.type_index(),
							StringTable::getOrInternStringHandle(std::string(member_access.member_name())));
						if (member_result) {
							const VariableKey object_key = variableKeyForSymbol(
								*symbol,
								StringTable::getOrInternStringHandle(object_name));
							if (const auto* local_id = std::get_if<LocalVarId>(&object_key)) {
								base_variant = *local_id;
							} else {
								base_variant = StringTable::getOrInternStringHandle(
									StringBuilder().append(object_name).append(".").append(member_access.member_name()));
							}
							base_member_offset = static_cast<int>(member_result.adjusted_offset);
							// Member access via '.' is not a pointer access for locals
						}
					}
				}
			}
		}
		// If object isn't a simple identifier (e.g., arr[i].member), fall back to using the
		// computed operands to keep a valid base (TempVar or StringHandle) instead of
		// leaving an empty StringHandle that leads to invalid offsets.
		if (base_variant.valueless_by_exception()) {
			if (const auto* temp_var = std::get_if<TempVar>(&array_result.value)) {
				base_variant = *temp_var;
			} else if (const auto* string_ptr = std::get_if<StringHandle>(&array_result.value)) {
				base_variant = *string_ptr;
			} else if (const auto* local_id = std::get_if<LocalVarId>(&array_result.value)) {
				base_variant = *local_id;
			}
		}
	}
	// Simple identifier array (non-member)
	else if (std::holds_alternative<IdentifierNode>(array_expr)) {
		const auto& ident = std::get<IdentifierNode>(array_expr);
		base_variant = toVariableBase(resolvedVariableKey(ident.name()));
	}
	if (!applied_subscript_pointer_conversion && std::holds_alternative<TempVar>(array_result.value)) {
		TempVar base_temp = std::get<TempVar>(array_result.value);
		if (auto base_lv = getTempVarLValueInfo(base_temp)) {
			if (base_lv->kind == LValueInfo::Kind::Member && base_lv->member_name.has_value()) {
				// Build qualified name: object.member, or carry the local id.
				if (std::holds_alternative<StringHandle>(base_lv->base)) {
					auto obj_name = std::get<StringHandle>(base_lv->base);
					base_variant = StringTable::getOrInternStringHandle(
						StringBuilder().append(StringTable::getStringView(obj_name)).append(".").append(StringTable::getStringView(base_lv->member_name.value())));
					base_member_offset = base_lv->offset;
					base_is_pointer_to_member = base_lv->is_pointer_to_member;
					base_resolved_from_member_lvalue = true;
				} else if (std::holds_alternative<LocalVarId>(base_lv->base)) {
					base_variant = std::get<LocalVarId>(base_lv->base);
					base_member_offset = base_lv->offset;
					base_is_pointer_to_member = base_lv->is_pointer_to_member;
					base_resolved_from_member_lvalue = true;
				}
			}
		}
	}
	if (!std::holds_alternative<StringHandle>(base_variant)) {
		if (const auto* string = std::get_if<StringHandle>(&array_result.value)) {
			base_variant = *string;
		} else if (const auto* local_id = std::get_if<LocalVarId>(&array_result.value)) {
			base_variant = *local_id;
		}
	}
	// Prefer keeping TempVar base when available to preserve stack offsets for nested accesses
	if (!base_resolved_from_member_lvalue &&
		!std::holds_alternative<TempVar>(base_variant) &&
		std::holds_alternative<TempVar>(array_result.value)) {
		base_variant = std::get<TempVar>(array_result.value);
	}
	// A TempVar base is a computed array address. Record that representation in
	// the IR payload here so conversion never has to infer it from the operand
	// variant or the frame slot that happens to hold it.
	const bool array_base_holds_address =
		base_holds_address || base_is_pointer_to_member || std::holds_alternative<TempVar>(base_variant);

	ArrayAccessOp access;
	access.array = base_variant;
	access.element_type_index = element_type_index.withCategory(element_type);
	access.element_size_in_bits = canonical_stride_bits.value_or(element_size_bits);
	access.member_offset = base_member_offset;
	access.base_holds_address = array_base_holds_address;
	access.index = getIndex(access);
	const ValueStorage result_storage = subscript_result_is_array ? ValueStorage::ContainsAddress : ValueStorage::ContainsData;
	return emitSubscriptAccess(std::move(access), result_type_index.withCategory(result_type), SizeInBits{result_size_bits},
		PointerDepth{result_pointer_depth}, result_storage, context, token);
}

bool AstToIr::validateAndSetupIdentifierMemberAccess(
	std::string_view object_name,
	std::variant<StringHandle, TempVar, LocalVarId>& base_object,
	TypeIndex& base_type_index,
	bool& is_pointer_dereference) {

	// Look up the object in the symbol table (local first, then global)
	std::optional<ASTNode> symbol = symbol_table.lookup(object_name);

	// If not found locally, try global symbol table (for global struct variables)
	if (!symbol.has_value() && global_symbol_table_) {
		symbol = global_symbol_table_->lookup(object_name);
	}

	// If not found in symbol tables, check if it's a type name (for static member access like ClassName::member)
	if (!symbol.has_value()) {
		FLASH_LOG(Codegen, Debug, "validateAndSetupIdentifierMemberAccess: object_name='", object_name, "' not in symbol table, checking getTypesByNameMap()");
		auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(object_name));
		if (type_it != getTypesByNameMap().end() && type_it->second->isStruct()) {
			// This is a type name - set up for static member access
			FLASH_LOG(Codegen, Debug, "Found type '", object_name, "' in getTypesByNameMap() with type_index=", type_it->second->type_index_);
			base_object = StringTable::getOrInternStringHandle(object_name);
			base_type_index = type_it->second->type_index_;
			is_pointer_dereference = false; // Type names don't need dereferencing
			return true;
		}

		// Check if this is an unqualified reference to a static member of the current struct.
		// This happens in default member initializers like: int value = payload.a;
		// where 'payload' is a static constexpr member of the same struct.
		if (current_struct_name_.isValid()) {
			auto struct_type_it = getTypesByNameMap().find(current_struct_name_);
			if (struct_type_it != getTypesByNameMap().end()) {
				const StructTypeInfo* struct_info = struct_type_it->second->getStructInfo();
				if (struct_info) {
					auto [static_member, owner_struct] = struct_info->findStaticMemberRecursive(
						StringTable::getOrInternStringHandle(object_name));
					if (static_member && owner_struct && is_struct_type(static_member->type_index.category())) {
						// Found: set up for member access on a struct-typed static member.
						// Use the canonical global name when publishable so codegen can resolve it.
						const NameMangling::MangledName canonical_name =
							NameMangling::tryGenerateCanonicalDataMemberSymbolName(*owner_struct, *static_member);
						StringHandle qualified_name;
						if (!canonical_name.empty()) {
							qualified_name = static_cast<StringHandle>(canonical_name);
						} else {
							StringBuilder qname_builder;
							qualified_name = StringTable::getOrInternStringHandle(qname_builder.append(owner_struct->getName()).append("::"sv).append(object_name).commit());
						}
						FLASH_LOG(Codegen, Debug, "Resolved unqualified static member '", object_name,
							"' to global '", StringTable::getStringView(qualified_name), "'");
						base_object = qualified_name;
						base_type_index = static_member->type_index;
						is_pointer_dereference = (static_member->pointer_depth > 0 || static_member->is_reference());
						return true;
					}
				}
			}
		}

		FLASH_LOG(Codegen, Error, "object '", object_name, "' not found in symbol table or type registry");
		return false;
	}

	// Use helper to get DeclarationNode from either DeclarationNode or VariableDeclarationNode
	const DeclarationNode* object_decl_ptr = get_decl_from_symbol(*symbol);
	if (!object_decl_ptr) {
		FLASH_LOG(Codegen, Error, "object '", object_name, "' is not a declaration");
		return false;
	}
	const DeclarationNode& object_decl = *object_decl_ptr;
	const TypeSpecifierNode& object_type = object_decl.type_specifier_node();

	// Verify this is a struct type (or a pointer/reference to a struct type)
	// References and pointers are automatically dereferenced for member access
	// Note: Type can be either Struct or UserDefined (for user-defined types like Point)
	// For pointers, the type might be Void with pointer_depth > 0 and type_index pointing to struct
	bool is_valid_for_member_access = is_struct_type(object_type.category()) ||
									  (object_type.runtime_pointer_depth() > 0 && object_type.type_index().is_valid());
	if (!is_valid_for_member_access) {
		FLASH_LOG(Codegen, Error, "member access '.' on non-struct type '", object_name, "'");
		return false;
	}

	// The member access base must name the frame of the declaration that is
	// visible here, so a shadowing local does not read the outer object.
	base_object = toVariableBase(variableKeyForSymbol(*symbol, StringTable::getOrInternStringHandle(object_name)));
	base_type_index = object_type.type_index();

	// Check if this is a pointer to struct (e.g., P* pp) or a reference to struct (e.g., P& pr)
	// In this case, member access like pp->member or pr.member should be treated as pointer dereference
	// References are implemented as pointers internally, so they need the same treatment
	if (object_type.runtime_pointer_depth() > 0 || object_type.is_reference() || object_type.is_rvalue_reference()) {
		is_pointer_dereference = true;
	}

	return true;
}

bool AstToIr::extractBaseFromOperands(
	const ExprResult& operands,
	std::variant<StringHandle, TempVar, LocalVarId>& base_object,
	TypeIndex& base_type_index,
	std::string_view error_context) {

	if (const auto* temp_var = std::get_if<TempVar>(&operands.value)) {
		base_object = *temp_var;
	} else if (const auto* string = std::get_if<StringHandle>(&operands.value)) {
		base_object = *string;
	} else if (const auto* local_id = std::get_if<LocalVarId>(&operands.value)) {
		base_object = *local_id;
	} else {
		FLASH_LOG(Codegen, Error, error_context, " result has unsupported value type");
		return false;
	}
	base_type_index = operands.type_index;
	return true;
}

ExprResult AstToIr::makeMemberResult(SizeInBits size_bits, TempVar result_var, TypeIndex type_index, PointerDepth pointer_depth, ValueStorage storage) {
	ExprResult result;
	result.ir_type = toIrType(type_index);
	result.size_in_bits = size_bits;
	result.value = result_var;
	result.pointer_depth = pointer_depth;
	result.storage = storage;
	// Preserve registered non-native user-defined/struct type indices so chained member access can
	// still recover the concrete instantiated type after deferred template materialization, without
	// manufacturing indices for placeholder categories that were never registered in gTypeInfo.
	TypeCategory cat = type_index.category();
	if (type_index.is_valid() && tryGetTypeInfo(type_index) &&
		(cat == TypeCategory::Struct || cat == TypeCategory::UserDefined)) {
		result.type_index = TypeIndex{type_index};
	} else {
		result.type_index = nativeTypeIndex(cat);
	}
	return result;
}

bool AstToIr::setupBaseFromIdentifier(
	const IdentifierNode& identifier,
	const Token& member_token,
	std::variant<StringHandle, TempVar, LocalVarId>& base_object,
	TypeIndex& base_type_index,
	bool& is_pointer_dereference) {

	if (identifier.name() == "this") {
		// First try [*this] capture - returns copy of the object
		if (auto copy_this_temp = emitLoadCopyThis(member_token)) {
			base_object = *copy_this_temp;
			base_type_index = current_lambda_context_.enclosing_struct_type_index;
			return true;
		}
		// Then try [this] capture - returns pointer to the object
		if (auto this_ptr_temp = emitLoadThisPointer(member_token)) {
			base_object = *this_ptr_temp;
			base_type_index = current_lambda_context_.enclosing_struct_type_index;
			is_pointer_dereference = true;
			return true;
		}
	}
	if (!validateAndSetupIdentifierMemberAccess(identifier.name(), base_object, base_type_index, is_pointer_dereference)) {
		return false;
	}
	const auto binding_info = resolveGlobalOrStaticBinding(identifier);
	const DeclarationNode* declared_base = lookupDeclaration(identifier.nameHandle().isValid() ? identifier.nameHandle() :
		StringTable::getOrInternStringHandle(identifier.name()));
	const bool referent_is_pointer = binding_info.is_reference && declared_base != nullptr && declared_base->type_specifier_node().runtime_pointer_depth() > 0;
	// Member-access validation resolves the declaration/type using the source-level identifier,
	// but codegen must use the actual storage symbol for globals/static locals.
	if (binding_info.is_global_or_static && std::holds_alternative<StringHandle>(base_object)) {
		if (referent_is_pointer) {
			// A reference to a pointer stores the address of the pointer object,
			// so the pointer value used as the member-access base is one load
			// further in than the reference slot itself.
			TempVar referent_address = emitGlobalStoredAddressLoad(binding_info.store_name, member_token);
			base_object = emitDereference(TypeCategory::UnsignedLongLong, POINTER_SIZE_BITS, 1, IrValue{referent_address});
		} else if (is_pointer_dereference) {
			TempVar pointer_value = var_counter.next();
			GlobalLoadOp load_op;
			load_op.result.value = pointer_value;
			load_op.result.setType(TypeCategory::UnsignedLongLong);
			load_op.result.ir_type = IrType::Integer;
			load_op.result.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
			load_op.global_name = binding_info.store_name;
			ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(load_op), member_token));
			base_object = pointer_value;
		} else {
			base_object = binding_info.store_name;
		}
	}
	return true;
}

ExprResult AstToIr::generateMemberAccessIr(const MemberAccessNode& memberAccessNode,
										   ExpressionContext context) {
	// Get the object being accessed
	ASTNode object_node = memberAccessNode.object();
	std::string_view member_name = memberAccessNode.member_name();
	bool is_arrow = memberAccessNode.is_arrow();

	// Variables to hold the base object info
	std::variant<StringHandle, TempVar, LocalVarId> base_object;
	TypeIndex base_type_index{};
	bool is_pointer_dereference = false; // Track if we're accessing through pointer (ptr->member)
	bool base_setup_complete = false;

	// Normalize: unwrap ExpressionNode to get the concrete variant pointer for unified dispatch
	const ExpressionNode* expr = object_node.is<ExpressionNode>() ? &object_node.as<ExpressionNode>() : nullptr;

	// Helper lambdas to check node types across both ExpressionNode variant and top-level ASTNode
	auto get_identifier = [&]() -> const IdentifierNode* {
		return tryGetIdentifier(object_node);
	};

	auto get_call_expr_with_receiver = [&]() -> const CallExprNode* {
		if (expr && std::holds_alternative<CallExprNode>(*expr) && std::get<CallExprNode>(*expr).has_receiver())
			return &std::get<CallExprNode>(*expr);
		if (object_node.is<CallExprNode>() && object_node.as<CallExprNode>().has_receiver())
			return &object_node.as<CallExprNode>();
		return nullptr;
	};

	auto getMemberReferenceQualifier = [](const StructMember& member) -> CVReferenceQualifier {
		if (member.is_rvalue_reference()) {
			return CVReferenceQualifier::RValueReference;
		}
		if (member.is_reference()) {
			return CVReferenceQualifier::LValueReference;
		}
		return CVReferenceQualifier::None;
	};

	auto getOperatorArrowMangledName = [&](const FunctionDeclarationNode& func_decl,
										   TypeIndex object_type_index) {
		const TypeSpecifierNode& return_type = func_decl.decl_node().type_specifier_node();
		StringHandle struct_name = getTypeInfo(object_type_index).name();
		std::string_view operator_func_name = "operator->";
		std::vector<TypeSpecifierNode> empty_params;
		std::vector<std::string_view> empty_namespace;
		return NameMangling::generateMangledName(operator_func_name, return_type, empty_params, false, struct_name, empty_namespace, Linkage::CPlusPlus,
			func_decl.is_const_member_function(), func_decl.function_reference_qualifier(), false, NameMangling::ConstructorVariant::Complete);
	};

	auto getStructObjectSizeBits = [&](TypeIndex object_type_index) -> int {
		if (object_type_index.is_valid()) {
			TypeSpecifierNode object_type(
				object_type_index.withCategory(object_type_index.category()),
				SizeInBits{0},
				Token{},
				CVQualifier::None,
				ReferenceQualifier::None);
			const int size_bits = queryConcreteAliasResolvedTypeSizeBits(object_type).size_bits;
			if (size_bits > 0) {
				return size_bits;
			}
		}
		return 64;
	};
	// OPERATOR-> OVERLOAD RESOLUTION
	// If this is arrow access (obj->member), check if the object has operator->() overload
	if (const IdentifierNode* ident = is_arrow ? get_identifier() : nullptr) {
		StringHandle identifier_handle = StringTable::getOrInternStringHandle(ident->name());

		const TypeSpecifierNode* type_node = nullptr;
		const StructMember* member_object = nullptr;
		size_t member_object_offset = 0;
		if (const DeclarationNode* decl = lookupDeclaration(identifier_handle)) {
			type_node = &decl->type_specifier_node();
		} else if (current_struct_name_.isValid()) {
			auto current_struct_it = getTypesByNameMap().find(current_struct_name_);
			if (current_struct_it != getTypesByNameMap().end() && current_struct_it->second->isStruct()) {
				TypeIndex current_struct_type = current_struct_it->second->type_index_;
				if (auto member_result = FlashCpp::gLazyMemberResolver.resolve(current_struct_type, identifier_handle)) {
					if (member_result.member &&
						is_struct_type(member_result.member->type_index.category()) &&
						// Intentionally exclude raw pointer members here: built-in pointer
						// arrow handling should dereference them later instead of trying to
						// dispatch operator-> on the pointee's class type.
						member_result.member->pointer_depth == 0) {
						member_object = member_result.member;
						member_object_offset = member_result.adjusted_offset;
					}
				}
			}
		}

		TypeIndex operator_object_type = type_node
			? type_node->type_index()
			: (member_object ? member_object->type_index : TypeIndex{});

		// Check if it's a struct with operator-> overload
		if ((type_node && type_node->category() == TypeCategory::Struct && type_node->pointer_depth() == 0) ||
			member_object) {
			auto overload_result = findUnaryOperatorOverload(operator_object_type, OverloadableOperator::Arrow);

			if (overload_result.has_match) {
				// Found an overload! Call operator->() to get pointer, then access member
				FLASH_LOG_FORMAT(Codegen, Debug, "Resolving operator-> overload for type index {}",
								 operator_object_type);

				const StructMemberFunction& member_func = *overload_result.member_overload;
				const FunctionDeclarationNode& func_decl = member_func.function_decl.as<FunctionDeclarationNode>();
				requestInlineFunctionEmission(func_decl);

				// Get the return type from the function declaration (should be a pointer)
				const TypeSpecifierNode& return_type = func_decl.decl_node().type_specifier_node();

				auto mangled_name = getOperatorArrowMangledName(func_decl, operator_object_type);

				// Generate the call to operator->()
				TempVar ptr_result = var_counter.next();

				CallOp call_op = createCallOp(ptr_result, StringHandle{}, return_type, true, false);
				call_op.applyFunctionControlFlow(func_decl);
				call_op.function_name = mangled_name;

				// Add 'this' pointer as first argument
				if (member_object) {
					TempVar member_object_temp = var_counter.next();
					MemberLoadOp member_load;
					member_load.result.value = member_object_temp;
					member_load.result.type_index = member_object->type_index;
					member_load.result.setType(member_object->type_index.category());
					member_load.result.size_in_bits = SizeInBits{static_cast<int>(member_object->size * 8)};
					member_load.object = StringTable::getOrInternStringHandle("this"sv);
					member_load.member_name = member_object->getName();
					member_load.offset = static_cast<int>(member_object_offset);
					member_load.ref_qualifier = getMemberReferenceQualifier(*member_object);
					member_load.struct_type_info = nullptr;
					member_load.is_pointer_to_member = true;
					ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(member_load), memberAccessNode.member_token()));

					LValueInfo lvalue_info(
						LValueInfo::Kind::Member,
						StringTable::getOrInternStringHandle("this"sv),
						static_cast<int>(member_object_offset));
					lvalue_info.member_name = member_object->getName();
					lvalue_info.is_pointer_to_member = true;
					setTempVarMetadata(member_object_temp, TempVarMetadata::makeLValue(lvalue_info, TypeCategory::Invalid, 0));

					// MemberAccess left an lvalue address in the temp; pass it as 'this'.
					call_op.args.push_back(makeMemberThisCallArgument(
						member_object->type_index,
						IrValue(member_object_temp)));
				} else {
					// The object is a named local when it resolved through the
					// scope chain, so pass its numeric identity rather than the
					// spelling: the converter keys locals by LocalVarId.
					const VariableKey this_key = resolvedVariableKey(identifier_handle);
					IrValue this_operand = std::holds_alternative<LocalVarId>(this_key)
						? IrValue(std::get<LocalVarId>(this_key))
						: IrValue(std::get<StringHandle>(this_key));
					TempVar this_ptr = emitAddressOf(
						type_node->category(),
						getStructObjectSizeBits(type_node->type_index()),
						this_operand,
						memberAccessNode.member_token());
					call_op.args.push_back(makeMemberThisCallArgument(
						type_node->type_index(),
						IrValue(this_ptr)));
				}

				// Add the function call instruction
				ir_.addInstruction(IrInstruction(IrOpcode::FunctionCall, std::move(call_op), memberAccessNode.member_token()));

				// operator-> should return a pointer, so we treat ptr_result as pointing to the actual object
				if (return_type.runtime_pointer_depth() > 0) {
					base_object = ptr_result;
					base_type_index = return_type.type_index();
					is_pointer_dereference = true;
					base_setup_complete = true;
				}
			}
		}
	}

	// Resolve the base object — single dispatch chain regardless of ExpressionNode wrapping
	if (!base_setup_complete) {
		if (const IdentifierNode* ident = get_identifier()) {
			if (!setupBaseFromIdentifier(*ident, memberAccessNode.member_token(),
										 base_object, base_type_index, is_pointer_dereference)) {
				throw InternalError(std::string("Failed to setup base from identifier '") + std::string(ident->name()) + "' for member access");
			}
		} else if (const QualifiedIdentifierNode* qualified_ident = tryGetQualifiedIdentifier(object_node)) {
			auto qualified_result = generateQualifiedIdentifierIr(*qualified_ident, ExpressionContext::Load);
			if (!extractBaseFromOperands(qualified_result, base_object, base_type_index, "qualified identifier")) {
				throw InternalError(std::string("Failed to extract base from qualified identifier result for '") + std::string(memberAccessNode.member_token().value()) + "'");
			}
			if (is_arrow) {
				is_pointer_dereference = true;
			}
		} else if (const CallExprNode* call_expr = get_call_expr_with_receiver()) {
			auto call_result = generateMemberFunctionCallIr(*call_expr, ExpressionContext::Load);
			if (!extractBaseFromOperands(call_result, base_object, base_type_index, "member function call")) {
				throw InternalError(std::string("Failed to extract base from member function call result for '") + std::string(memberAccessNode.member_token().value()) + "'");
			}
			if (is_arrow) {
				is_pointer_dereference = true;
			}
		} else if (expr && std::holds_alternative<MemberAccessNode>(*expr)) {
			auto nested_result = generateMemberAccessIr(std::get<MemberAccessNode>(*expr), context);
			if (!extractBaseFromOperands(nested_result, base_object, base_type_index, "nested member access")) {
				throw InternalError(std::string("Failed to evaluate nested member access for '") + std::string(memberAccessNode.member_token().value()) + "'");
			}
			if (!base_type_index.isStructLike()) {
				throw InternalError("nested member access on non-struct type");
			}
			// When the nested member access resolved a struct reference member (e.g. wp.p
			// where p is Point&), the result TempVar holds a pointer to the referenced struct.
			// Detect this via the LValue metadata and set is_pointer_dereference so the
			// subsequent MemberAccess instruction dereferences through the pointer.
			// Two cases:
			//   - Load context: struct ref member returns ValueStorage::ContainsAddress
			//   - LValueAddress context: struct ref member returns Kind::Indirect (pointer loaded)
			bool nested_record_object = false;
			if (!is_arrow && is_struct_type(nested_result.typeEnum()) && nested_result.pointer_depth.value == 0) {
				if (const StructTypeInfo* nested_struct = tryGetStructTypeInfo(nested_result.type_index)) {
					nested_record_object = !nested_struct->is_union;
				}
			}
			if (nested_result.storage == ValueStorage::ContainsAddress || nested_record_object ||
				(is_arrow && nested_result.pointer_depth.value > 0)) {
				is_pointer_dereference = true;
			}
			if (!is_pointer_dereference && std::holds_alternative<TempVar>(nested_result.value)) {
				TempVar nested_temp = std::get<TempVar>(nested_result.value);
				auto nested_lv = getTempVarLValueInfo(nested_temp);
				if (nested_lv.has_value() &&
					(nested_lv->kind == LValueInfo::Kind::Indirect ||
					 nested_lv->kind == LValueInfo::Kind::ReferenceDeref)) {
					is_pointer_dereference = true;
				}
			}
		} else if (expr && std::holds_alternative<UnaryOperatorNode>(*expr) &&
			sema_.getResolvedUnaryDereferenceOperator(&std::get<UnaryOperatorNode>(*expr)) != nullptr) {
			const UnaryOperatorNode& unary_op = std::get<UnaryOperatorNode>(*expr);
			ExprResult deref_result = generateUnaryOperatorIr(unary_op, ExpressionContext::Load);
			if (!extractBaseFromOperands(deref_result, base_object, base_type_index, "overloaded dereference")) {
				throw InternalError(std::string("Failed to extract base from overloaded operator* result for member '") +
					std::string(memberAccessNode.member_token().value()) + "'");
			}
			is_pointer_dereference = true;
		} else if (expr && std::holds_alternative<UnaryOperatorNode>(*expr)) {
			const UnaryOperatorNode& unary_op = std::get<UnaryOperatorNode>(*expr);

			if (unary_op.op() != "*") {
				throw InternalError(std::string("member access on non-dereference unary operator '") + std::string(unary_op.op()) + "' for member '" + std::string(memberAccessNode.member_token().value()) + "'");
			}

			const ASTNode& operand_node = unary_op.get_operand();
			if (!operand_node.is<ExpressionNode>()) {
				throw InternalError(std::string("dereference operand is not an expression for member '") + std::string(memberAccessNode.member_token().value()) + "' (unary op '" + std::string(unary_op.op()) + "')");
			}
			const ExpressionNode& operand_expr = operand_node.as<ExpressionNode>();

			// Special handling for 'this' in lambdas with [this] or [*this] capture
			bool is_lambda_this = false;
			if (std::holds_alternative<IdentifierNode>(operand_expr)) {
				const IdentifierNode& ptr_ident = std::get<IdentifierNode>(operand_expr);
				std::string_view ptr_name = ptr_ident.name();

				if (ptr_name == "this" && current_lambda_context_.isActive() &&
					current_lambda_context_.captures.find(StringTable::getOrInternStringHandle("this"sv)) != current_lambda_context_.captures.end()) {
					is_lambda_this = true;
					auto capture_kind_it = current_lambda_context_.capture_kinds.find(StringTable::getOrInternStringHandle("this"sv));
					if (capture_kind_it != current_lambda_context_.capture_kinds.end() &&
						capture_kind_it->second == LambdaCaptureNode::CaptureKind::CopyThis) {
						// [*this] capture: load from the copied object in __copy_this
						const StructTypeInfo* closure_struct = getCurrentClosureStruct();
						const StructMember* copy_this_member = closure_struct ? closure_struct->findMember("__copy_this") : nullptr;
						int copy_this_offset = copy_this_member ? static_cast<int>(copy_this_member->offset) : 0;
						int copy_this_size_bits = copy_this_member ? static_cast<int>(copy_this_member->size * 8) : 64;

						TempVar copy_this_ref = var_counter.next();
						MemberLoadOp load_copy_this;
						load_copy_this.result.value = copy_this_ref;
						load_copy_this.result.setType(TypeCategory::Struct);
						load_copy_this.result.ir_type = IrType::Struct;
						load_copy_this.result.size_in_bits = SizeInBits{static_cast<int>(copy_this_size_bits)};
						load_copy_this.object = StringTable::getOrInternStringHandle("this"sv);
						load_copy_this.member_name = StringTable::getOrInternStringHandle("__copy_this");
						load_copy_this.offset = copy_this_offset;
						load_copy_this.ref_qualifier = CVReferenceQualifier::None;
						load_copy_this.struct_type_info = nullptr;
						ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(load_copy_this), memberAccessNode.member_token()));

						LValueInfo lvalue_info(
							LValueInfo::Kind::Member,
							StringTable::getOrInternStringHandle("this"sv),
							copy_this_offset);
						lvalue_info.member_name = StringTable::getOrInternStringHandle("__copy_this");
						lvalue_info.is_pointer_to_member = true;
						setTempVarMetadata(copy_this_ref, TempVarMetadata::makeLValue(lvalue_info, TypeCategory::Invalid, 0));

						base_object = copy_this_ref;
						base_type_index = current_lambda_context_.enclosing_struct_type_index;
					} else {
						// [this] capture: load the pointer from __this
						int this_member_offset = getClosureMemberOffset("__this");

						TempVar this_ptr = var_counter.next();
						MemberLoadOp load_this;
						load_this.result.value = this_ptr;
						load_this.result.setType(TypeCategory::Void);
						load_this.result.ir_type = IrType::Void;
						load_this.result.size_in_bits = SizeInBits{64};
						load_this.object = StringTable::getOrInternStringHandle("this"sv);
						load_this.member_name = StringTable::getOrInternStringHandle("__this");
						load_this.offset = this_member_offset;
						load_this.ref_qualifier = CVReferenceQualifier::None;
						load_this.struct_type_info = nullptr;
						ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(load_this), memberAccessNode.member_token()));

						base_object = this_ptr;
						base_type_index = current_lambda_context_.enclosing_struct_type_index;
					}
				}
			}

			if (!is_lambda_this) {
				auto pointer_operands = visitExpressionNode(operand_expr);
				int operand_pointer_depth = pointer_operands.pointer_depth.value;
				if (operand_pointer_depth == 0) {
					if (const auto operand_slot = sema_.getSlotBySyntaxHandle(&operand_expr); operand_slot.has_value() && operand_slot->has_type()) {
						operand_pointer_depth = static_cast<int>(sema_.typeContext().get(operand_slot->type_id).pointer_levels.size());
					} else if (std::holds_alternative<IdentifierNode>(operand_expr)) {
						if (const DeclarationNode* operand_declaration = lookupDeclaration(std::get<IdentifierNode>(operand_expr).name())) {
							operand_pointer_depth = static_cast<int>(operand_declaration->type_specifier_node().runtime_pointer_depth());
						}
					}
				}
				if (operand_pointer_depth > 1) {
					// *ptr whose result is itself a pointer needs the intermediate pointer
					// value materialized before the following -> performs its own dereference.
					pointer_operands = visitExpressionNode(*expr, ExpressionContext::Load);
				}
				if (!extractBaseFromOperands(pointer_operands, base_object, base_type_index, "pointer expression")) {
					throw InternalError(std::string("Failed to extract base from pointer dereference for member '") + std::string(memberAccessNode.member_token().value()) + "'");
				}
				is_pointer_dereference = true;
			}
		} else if (expr && std::holds_alternative<ArraySubscriptNode>(*expr)) {
			auto array_operands = generateArraySubscriptIr(std::get<ArraySubscriptNode>(*expr));
			if (!extractBaseFromOperands(array_operands, base_object, base_type_index, "array subscript")) {
				throw InternalError(std::string("Failed to extract base from array subscript for member '") + std::string(memberAccessNode.member_token().value()) + "'");
			}
			if (array_operands.pointer_depth.value > 0 || (array_operands.storage == ValueStorage::ContainsAddress && !is_arrow)) {
				is_pointer_dereference = true;
			}
		} else if (expr) {
			// Materialize direct object expressions (constructor calls, braced construction,
			// casts, conditional expressions, etc.) so member access can operate on the
			// resulting temporary instead of special-casing each AST variant.
			auto object_result = visitExpressionNode(*expr, context);
			if (!extractBaseFromOperands(object_result, base_object, base_type_index, "object expression")) {
				throw InternalError(std::string("Failed to extract base from object expression result for member '") + std::string(memberAccessNode.member_token().value()) + "'");
			}
			if (object_result.storage == ValueStorage::ContainsAddress) {
				is_pointer_dereference = true;
			}
			if (is_arrow) {
				is_pointer_dereference = true;
			}
		} else {
			throw InternalError(std::string("member access on unsupported object expression type for member '") + std::string(memberAccessNode.member_token().value()) + "'" + (expr ? std::string(" (variant index ") + std::to_string(expr->index()) + ")" : " (no expression)"));
		}
	}

	if (is_arrow && !is_pointer_dereference && base_type_index.is_valid()) {
		auto overload_result = findUnaryOperatorOverload(base_type_index, OverloadableOperator::Arrow);
		if (overload_result.has_match) {
			const StructMemberFunction& member_func = *overload_result.member_overload;
			const FunctionDeclarationNode& func_decl = member_func.function_decl.as<FunctionDeclarationNode>();
			requestInlineFunctionEmission(func_decl);
			const TypeSpecifierNode& return_type = func_decl.decl_node().type_specifier_node();
			auto mangled_name = getOperatorArrowMangledName(func_decl, base_type_index);
			int base_size_bits = getStructObjectSizeBits(base_type_index);

			TempVar ptr_result = var_counter.next();
			CallOp call_op = createCallOp(ptr_result, StringHandle{}, return_type, true, false);
			call_op.applyFunctionControlFlow(func_decl);
			call_op.function_name = mangled_name;
			std::visit([&](auto&& base_value) {
				call_op.args.push_back(makeTypedValue(
					base_type_index,
					SizeInBits{base_size_bits},
					IrValue(base_value)));
			}, base_object);
			ir_.addInstruction(IrInstruction(IrOpcode::FunctionCall, std::move(call_op), memberAccessNode.member_token()));

			if (return_type.runtime_pointer_depth() > 0) {
				base_object = ptr_result;
				base_type_index = return_type.type_index();
				is_pointer_dereference = true;
			}
		}
	}

	// Now we have the base object (either a name or a temp var) and its type
	// Get the struct type info
	const TypeInfo* type_info = nullptr;

	// Try to find by direct index lookup
	if (const TypeInfo* ti = tryGetTypeInfo(base_type_index)) {
		if (is_struct_type(ti->typeEnum()) && ti->getStructInfo()) {
			type_info = ti;
		}
	}

	// If not found by index, search through all type info entries
	// This handles cases where type_index might not be set correctly
	if (!type_info) {
		forEachTypeInfo([&](const TypeInfo& ti) {
			if (type_info) {
				return;
			}
			if (ti.type_index_ == base_type_index && is_struct_type(ti.typeEnum()) && ti.getStructInfo()) {
				type_info = &ti;
			}
		});
	}
	const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr;
	if (!struct_info) {
		struct_info = tryGetStructTypeInfo(base_type_index);
		if (struct_info && !type_info) {
			forEachTypeInfo([&](const TypeInfo& ti) {
				if (type_info) {
					return;
				}
				if (ti.getStructInfo() == struct_info) {
					type_info = &ti;
				}
			});
		}
	}

	if (!struct_info) {
		std::cerr << "Error: Struct type info not found for type_index=" << base_type_index.index()
				  << " category=" << static_cast<int>(base_type_index.category()) << "\n";
		if (const TypeInfo* missing_info = tryGetTypeInfo(base_type_index)) {
			std::cerr << "  TypeInfo name: " << missing_info->name()
					  << " typeEnum=" << static_cast<int>(missing_info->typeEnum())
					  << " isAlias=" << missing_info->isTypeAlias()
					  << " dependentPlaceholder=" << missing_info->isDependentPlaceholder() << "\n";
		}
		if (const auto* string_ptr = std::get_if<StringHandle>(&base_object)) {
			std::cerr << "  Object name: " << *string_ptr << "\n";
		}
		// Avoid toIrType() here: placeholder Auto/Template TypeInfos throw and
		// replace the real member-access failure with a misleading category-25 error.
		std::cerr << "  Available struct types in gTypeInfo:\n";
		forEachTypeInfo([&](const TypeInfo& ti) {
			if (ti.getStructInfo() && is_struct_type(ti.typeEnum())) {
				std::cerr << "    - " << ti.name() << " (type_index=" << ti.type_index_.index() << ")\n";
			}
		});
		std::cerr << "error: struct type info not found\n";
		throw InternalError("struct type info not found for type_index=" + std::to_string(base_type_index.index()));
	}
	StringHandle struct_name_handle = type_info ? type_info->name() : struct_info->getName();

	// FIRST check if this is a static member (can be accessed via instance in C++)
	auto [static_member, owner_struct] = struct_info->findStaticMemberRecursive(StringTable::getOrInternStringHandle(member_name));
	if (static_member) {
		if (context != ExpressionContext::LValueAddress &&
			static_member->is_constexpr &&
			!is_struct_type(static_member->memberType()) &&
			!static_member->is_array) {
			ConstExpr::EvaluationContext eval_ctx = makeEvalContext(symbol_table);
			if (global_symbol_table_) {
				eval_ctx.global_symbols = global_symbol_table_;
			}
			eval_ctx.struct_info = owner_struct;
			if (owner_struct && owner_struct->own_type_index_.has_value()) {
				eval_ctx.struct_type_index = *owner_struct->own_type_index_;
			}
			ConstExpr::EvalResult static_value =
				ConstExpr::Evaluator::tryReadStaticMemberConstant(*static_member, eval_ctx, true);
			ExprResult constexpr_result = makeScalarConstexprEvalResult(static_value);
			if (constexpr_result.effectiveIrType() != IrType::Void) {
				return constexpr_result;
			}
		}

		// This is a static member! Access it via GlobalLoad instead of MemberLoad
		// Static members use the canonical owner and declaration identity when it
		// is publishable; legacy spellings remain only for compatibility shapes.
		const NameMangling::MangledName canonical_static_name =
			NameMangling::tryGenerateCanonicalDataMemberSymbolName(*owner_struct, *static_member);
		std::string_view qualified_name;
		if (!canonical_static_name.empty()) {
			qualified_name = canonical_static_name.view();
		} else {
			StringBuilder qualified_name_sb;
			qualified_name_sb.append(StringTable::getStringView(owner_struct->getName()));
			qualified_name_sb.append("::"sv);
			qualified_name_sb.append(member_name);
			qualified_name = qualified_name_sb.commit();
		}

		FLASH_LOG(Codegen, Debug, "Static member access: ", member_name, " in struct ", struct_name_handle, " owned by ", owner_struct->getName(), " -> qualified_name: ", qualified_name);

		// Create a temporary variable for the result
		TempVar result_var = var_counter.next();

		int sm_size_bits = static_cast<int>(static_member->size * 8);
		if (sm_size_bits == 0) {
			sm_size_bits = queryConcreteAliasResolvedStaticMemberSizeBits(*static_member);
		}

		// An aggregate static object is named by its address; a scalar
		// GlobalLoad would truncate it before the outer member access applies
		// the complete layout.
		if (!static_member->is_reference() && !static_member->is_array && static_member->pointer_depth == 0 &&
			is_struct_type(static_member->memberType())) {
			return makeExprResult(static_member->type_index, SizeInBits{sm_size_bits},
				IrOperand{StringTable::getOrInternStringHandle(qualified_name)}, PointerDepth{}, ValueStorage::ContainsData);
		}

		// Build GlobalLoadOp for the static member
		GlobalLoadOp global_load;
		global_load.result.value = result_var;
		global_load.result.setType(static_member->type_index.category());
		global_load.result.size_in_bits = SizeInBits{static_cast<int>(sm_size_bits)};
		global_load.global_name = StringTable::getOrInternStringHandle(qualified_name);
		global_load.is_array = static_member->is_array;

		ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(global_load), Token()));

		return makeMemberResult(SizeInBits{sm_size_bits}, result_var, static_member->type_index,
								PointerDepth{static_cast<int>(static_member->pointer_depth)}, ValueStorage::ContainsData);
	}

	// Use recursive lookup to find instance members in base classes as well
	auto member_result = FlashCpp::gLazyMemberResolver.resolve(base_type_index, StringTable::getOrInternStringHandle(member_name));

	if (!member_result) {
		std::cerr << "error: member '" << member_name << "' not found in struct '" << struct_name_handle << "'\n";
		std::cerr << "  available members:\n";
		for (const auto& m : struct_info->members) {
			std::cerr << "    - " << StringTable::getStringView(m.getName()) << "\n";
		}
		throw InternalError("Member not found in struct");
	}

	const StructMember* member = member_result.member;

	// A member found through a virtual base needs the complete object's runtime
	// virtual-base adjustment. The resolver's adjusted offset is only valid for a
	// standalone object of the static base type; it is wrong for a pointer to an
	// intermediate subobject of a different most-derived object.
	int resolved_member_offset = static_cast<int>(member_result.adjusted_offset);
	const bool owner_is_virtual_base =
		is_pointer_dereference &&
		member_result.owner_type_index.is_valid() &&
		member_result.owner_type_index != base_type_index &&
		std::any_of(struct_info->virtual_bases.begin(), struct_info->virtual_bases.end(),
			[&](const BaseClassSpecifier& virtual_base) {
				return virtual_base.type_index == member_result.owner_type_index;
			});
	if (owner_is_virtual_base) {
		const IrOperand pointer_value = std::visit([](const auto& value) -> IrOperand { return value; }, base_object);
		ExprResult object_pointer = makeExprResult(base_type_index.withCategory(TypeCategory::Struct), SizeInBits{POINTER_SIZE_BITS},
			pointer_value, PointerDepth{1}, ValueStorage::ContainsData);
		const ExprResult adjusted_pointer = adjustDerivedToBasePointer(std::move(object_pointer), base_type_index.withCategory(TypeCategory::Struct),
			member_result.owner_type_index.withCategory(TypeCategory::Struct), PointerDepth{1}, Token());
		base_object = std::get<TempVar>(adjusted_pointer.value);
		is_pointer_dereference = true;
		resolved_member_offset = static_cast<int>(member->offset);
	}

	// Check if base_object is a TempVar with lvalue metadata
	// If so, we can unwrap it to get the ultimate base and combine offsets
	// This optimization is ONLY applied in LValueAddress context (for stores)
	// In Load context, we keep the chain of member_access instructions
	int accumulated_offset = resolved_member_offset;
	std::variant<StringHandle, TempVar, LocalVarId> ultimate_base = base_object;
	StringHandle ultimate_member_name = StringTable::getOrInternStringHandle(member_name);
	bool did_unwrap = false;

	if (context == ExpressionContext::LValueAddress && std::holds_alternative<TempVar>(base_object)) {
		TempVar base_temp = std::get<TempVar>(base_object);
		auto base_lvalue_info = getTempVarLValueInfo(base_temp);

		if (base_lvalue_info.has_value() && base_lvalue_info->kind == LValueInfo::Kind::Member) {
			// The base is itself a member access
			// Combine the offsets and use the ultimate base (LValueAddress context only)
			accumulated_offset += base_lvalue_info->offset;
			ultimate_base = base_lvalue_info->base;
			is_pointer_dereference = base_lvalue_info->is_pointer_to_member;
			// When unwrapping nested member access, use the first-level member name
			// For example: obj.inner.value -> use "inner" (member of obj), not "value"
			if (base_lvalue_info->member_name.has_value()) {
				ultimate_member_name = base_lvalue_info->member_name.value();
			}
			did_unwrap = true;
		}
	}

	// Create a temporary variable for the result
	TempVar result_var = var_counter.next();

	const int member_size_bits = static_cast<int>(member->size * 8);
	bool member_is_xvalue = false;
	if (!is_pointer_dereference && std::holds_alternative<TempVar>(base_object)) {
		const TempVar base_temp = std::get<TempVar>(base_object);
		const TempVarMetadata base_metadata = getTempVarMetadata(base_temp);
		member_is_xvalue = base_metadata.category == ValueCategory::XValue || base_metadata.category == ValueCategory::PRValue;
	}

	// Track the subobject location so nested member access and reference binding can
	// recover the materialized temporary address when the base is a prvalue/xvalue.
	// Use adjusted_offset from member_result to handle inheritance correctly.
	LValueInfo lvalue_info(
		LValueInfo::Kind::Member,
		did_unwrap ? ultimate_base : base_object,
		did_unwrap ? accumulated_offset : resolved_member_offset);
	// Store member name for unified assignment handler
	lvalue_info.member_name = ultimate_member_name;
	lvalue_info.is_pointer_to_member = is_pointer_dereference; // Mark if accessing through pointer
	lvalue_info.bitfield_width = member->bitfield_width;
	lvalue_info.bitfield_bit_offset = member->bitfield_bit_offset;
	if (member_is_xvalue && !member->is_reference()) {
		setTempVarMetadata(result_var, TempVarMetadata::makeXValue(lvalue_info, member->type_index.category(), member_size_bits));
	} else {
		setTempVarMetadata(result_var, TempVarMetadata::makeLValue(lvalue_info, member->type_index.category(), member_size_bits));
	}

	// Build MemberLoadOp. A pointer member loads the pointer object. The pointee
	// class stays on the ExprResult so the next arrow names that class.
	const MemberValueLoad loaded = classifyMemberValueLoad(*member);
	MemberLoadOp member_load;
	member_load.result.value = result_var;
	if (!loaded.loads_pointer_value) {
		member_load.result.type_index = member->type_index;
	}
	applyMemberValueLoad(member_load, *member, loaded);

	// Set base object, member name, and offset — using unwrapped values when applicable
	auto& effective_base = did_unwrap ? ultimate_base : base_object;
	std::visit([&](auto& base_value) { member_load.object = base_value; }, effective_base);
	member_load.member_name = did_unwrap ? ultimate_member_name : StringTable::getOrInternStringHandle(member_name);
	member_load.offset = did_unwrap ? accumulated_offset : resolved_member_offset;

	// Add reference metadata (required for proper handling of reference members)
	member_load.ref_qualifier = ((member->is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member->is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
	member_load.struct_type_info = nullptr;
	member_load.is_pointer_to_member = is_pointer_dereference; // Mark if accessing through pointer
	member_load.is_array_member = member->is_array;
	member_load.bitfield_width = member->bitfield_width;
	member_load.bitfield_bit_offset = member->bitfield_bit_offset;

	// When context is LValueAddress, skip the load and materialize the member address.
	// Neither an array member nor a scalar member has a value to load here, and every
	// returned temp needs a defining instruction: an address consumer such as a `.*`
	// receiver otherwise adds the member offset to an uninitialized temporary.
	// EXCEPTION: For reference members, we must emit MemberAccess to load the stored address
	// because references store a pointer value that needs to be returned
	if (context == ExpressionContext::LValueAddress && !member->is_reference()) {
		ValueStorage base_storage = ValueStorage::ContainsData;
		if (is_pointer_dereference) {
			base_storage = ValueStorage::ContainsAddress;
		} else if (const auto* base_temp = std::get_if<TempVar>(&effective_base)) {
			const TempVarMetadata base_metadata = getTempVarMetadata(*base_temp);
			if (base_metadata.is_address || base_metadata.holds_address_only ||
				(base_metadata.lvalue_info.has_value() &&
				 (base_metadata.lvalue_info->kind == LValueInfo::Kind::Indirect ||
				  base_metadata.lvalue_info->kind == LValueInfo::Kind::ReferenceDeref))) {
				base_storage = ValueStorage::ContainsAddress;
			}
		}
		const TypeIndex address_type = member->type_index.withCategory(member->memberType());
		const SizeInBits address_size{member_size_bits};
		ComputeAddressOp compute;
		compute.result = result_var;
		compute.base = effective_base;
		compute.base_storage = base_storage;
		compute.total_member_offset = did_unwrap ? accumulated_offset : resolved_member_offset;
		compute.result_type_index = address_type;
		compute.result_size_bits = address_size;
		ir_.addInstruction(IrInstruction(IrOpcode::ComputeAddress, std::move(compute), memberAccessNode.member_token()));
		if (member->is_array) {
			// An array member has no lvalue slot for a member store; the address is
			// the whole result, so it must not be dereferenced like a reference.
			markAddressOnlyResult(result_var, address_type, address_size);
		}
		return makeMemberResult(SizeInBits{member_size_bits}, result_var, member->type_index,
								PointerDepth{member->pointer_depth}, ValueStorage::ContainsAddress);
	}

	// Add the member access instruction (Load context - default)
	ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(member_load), Token()));

	// For reference members in LValueAddress context, the result_var now holds the
	// pointer value loaded from the member slot. Update the LValueInfo to be Kind::Indirect
	// so that assignment goes THROUGH the pointer (dereference store), not to the member slot.
	if (context == ExpressionContext::LValueAddress && member->is_reference()) {
		LValueInfo ref_lvalue_info(
			LValueInfo::Kind::Indirect,
			result_var, // The TempVar holding the loaded pointer
			0 // No offset - the pointer points directly to the target
		);
		setTempVarMetadata(result_var, TempVarMetadata::makeLValue(ref_lvalue_info, TypeCategory::Invalid, 0));
		return makeMemberResult(SizeInBits{member_size_bits}, result_var, member->type_index,
								PointerDepth{member->pointer_depth}, ValueStorage::ContainsAddress);
	}

	// For reference members in Load context (reading the value):
	// The MemberAccess instruction loaded the stored pointer (the reference address).
	// Emit a Dereference to read through that pointer and get the actual value, mirroring
	// the same pattern used for reference identifier variables in IrGenerator_Expr_Primitives.cpp.
	if (member->is_reference()) {
		// referenced_size_bits is the size of the pointed-to type (e.g., 32 for int&, 64 for double&).
		// A zero value indicates missing struct-layout metadata — throw rather than silently use
		// the pointer size (8 bytes = 64 bits), which would produce incorrect codegen.
		if (member->referenced_size_bits == 0)
			throw InternalError("reference member '" + std::string(StringTable::getStringView(member->name)) + "' has referenced_size_bits == 0");
		int pointee_size_bits = static_cast<int>(member->referenced_size_bits);

		// For struct-typed reference members (e.g. Point& p), do NOT dereference here.
		// The loaded pointer IS the address of the referenced struct object. Downstream
		// member access (e.g. wp.p.x) needs this pointer as a base with is_pointer_dereference
		// semantics — just like accessing through a struct pointer (ptr->x). Dereferencing
		// would load the struct's raw bytes into a scalar TempVar, making field access impossible.
		if (isIrStructType(toIrType(member->memberType())) && member->type_index.is_valid()) {
			// Return the loaded pointer directly — the next level of member access will
			// treat it as a pointer-to-struct base (is_pointer_dereference = true).
			return makeMemberResult(SizeInBits{pointee_size_bits}, result_var, member->type_index,
									PointerDepth{member->pointer_depth}, ValueStorage::ContainsAddress);
		}

		TempVar deref_var = emitDereference(member->memberType(), 64, 1, IrValue(result_var), Token());
		// Mark dereferenced value as lvalue via Indirect metadata so that compound
		// assignments on the reference member (e.g. obj.ref_member += 1) go through the pointer.
		LValueInfo ref_lvalue_info(LValueInfo::Kind::Indirect, result_var, 0);
		setTempVarMetadata(deref_var, TempVarMetadata::makeLValue(ref_lvalue_info, TypeCategory::Invalid, 0));
		return makeMemberResult(SizeInBits{pointee_size_bits}, deref_var, member->type_index,
								PointerDepth{member->pointer_depth}, ValueStorage::ContainsData);
	}

	const int result_bits = loaded.loads_pointer_value ? loaded.size_bits : member_size_bits;
	const PointerDepth result_depth = loaded.loads_pointer_value ? loaded.pointer_depth : PointerDepth{member->pointer_depth};
	const TypeIndex result_type = loaded.loads_pointer_value ? loaded.semantic_type : member->type_index;
	return makeMemberResult(SizeInBits{result_bits}, result_var, result_type, result_depth, ValueStorage::ContainsData);
}

ExprResult AstToIr::generateSizeofIr(const SizeofExprNode& sizeofNode) {
	size_t size_in_bytes = 0;

	// The declaration's complete type, including an omitted outer array bound,
	// is the canonical shape for sizeof of an identifier. An unknown bound or
	// another incomplete operand is invalid exactly as in the type-id form.
	auto sizeofDeclarationSize = [&](const DeclarationNode& decl, const Token& sizeof_token) -> size_t {
		ConstExpr::EvaluationContext eval_ctx = makeEvalContext(symbol_table);
		const TypeSpecifierNode declared_type = declaredEntityTypeSpecifier(decl, eval_ctx);
		if (SemanticValidation::findInvalidSizeofTypeOperand(declared_type,
				SemanticValidation::SizeofOperandDependence::Reject)
				.has_value()) {
			throw makeStructuredCompileError(context_->diagnostics(), DiagnosticId::IncompleteSizeofOperand, DiagnosticSeverity::Error,
				SourceLocation::fromToken(sizeof_token), "sizeof operand is an incomplete or invalid type", {});
		}
		const std::optional<size_t> resolved_size = tryGetOrderedAwareTypeSize(declared_type);
		if (!resolved_size.has_value()) {
			throw InternalError("sizeof declaration has no canonical object size");
		}
		return *resolved_size;
	};

	// Helper: look up sizeof a struct member (static or non-static) by qualified name.
	// Returns the member size in bytes, or 0 if not found.
	auto lookupStructMemberSize = [](std::string_view struct_name, std::string_view member_name) -> size_t {
		StringHandle struct_name_handle = StringTable::getOrInternStringHandle(struct_name);
		auto struct_type_it = getTypesByNameMap().find(struct_name_handle);
		if (struct_type_it != getTypesByNameMap().end()) {
			const StructTypeInfo* struct_info = struct_type_it->second->getStructInfo();
			if (struct_info) {
				// Search static members
				StringHandle member_name_handle = StringTable::getOrInternStringHandle(member_name);
				auto [static_member, owner_struct] = struct_info->findStaticMemberRecursive(member_name_handle);
				if (static_member) {
					// sizeof on a reference yields the size of the referenced type
					if (static_member->is_reference()) {
						const int ref_size_bits = queryConcreteAliasResolvedStaticMemberSizeBits(*static_member);
						size_t ref_size = static_cast<size_t>(ref_size_bits) / 8;
						FLASH_LOG(Codegen, Debug, "sizeof(struct_member): found static ref member, referenced type size=", ref_size);
						return ref_size;
					}
					FLASH_LOG(Codegen, Debug, "sizeof(struct_member): found static member, size=", static_member->size);
					return static_member->size;
				}
				// Search non-static members
				for (const auto& member : struct_info->members) {
					if (StringTable::getStringView(member.getName()) == member_name) {
						// sizeof on a reference yields the size of the referenced type
						if (member.is_reference()) {
							size_t ref_size = member.referenced_size_bits / 8;
							FLASH_LOG(Codegen, Debug, "sizeof(struct_member): found ref member, referenced type size=", ref_size);
							return ref_size;
						}
						FLASH_LOG(Codegen, Debug, "sizeof(struct_member): found member, size=", member.size);
						return member.size;
					}
				}
			}
		}
		return 0;
	};

	if (sizeofNode.is_type()) {
		// sizeof(type)
		const ASTNode& type_node = sizeofNode.type_or_expr();
		if (!type_node.is<TypeSpecifierNode>()) {
			throw InternalError("sizeof type argument must be TypeSpecifierNode");
			return ExprResult{};
		}

		const TypeSpecifierNode& type_spec = type_node.as<TypeSpecifierNode>();

		// Workaround for parser limitation: when sizeof(arr) is parsed where arr is an
		// array variable, the parser may incorrectly parse it as a type.
		// Also handles sizeof(Foo::val) where the parser treats Foo::val as a qualified type name.
		// If size_in_bits is 0, try looking up the identifier in the symbol table.
		if (type_spec.size_in_bits() == 0 && type_spec.token().type() == Token::Type::Identifier) {
			StringHandle identifier = StringTable::getOrInternStringHandle(type_spec.token().value());

			// Check if this is a qualified name (e.g., Foo::val) parsed as a type placeholder.
			// The type name in gTypeInfo will contain "::" for qualified names.
			if (const TypeInfo* qualified_type_info = tryGetTypeInfo(type_spec.type_index())) {
				std::string_view type_name = StringTable::getStringView(qualified_type_info->name());
				auto sep_pos = type_name.rfind("::");
				if (sep_pos != std::string_view::npos) {
					std::string_view struct_name = type_name.substr(0, sep_pos);
					std::string_view member_name = type_name.substr(sep_pos + 2);
					FLASH_LOG(Codegen, Debug, "sizeof(qualified_type): struct=", struct_name, " member=", member_name);
					size_t member_size = lookupStructMemberSize(struct_name, member_name);
					if (member_size > 0) {
						return makeSizeTExprResult(member_size);
					}
				}
			}

			// Look up the identifier in the symbol table
			const DeclarationNode* decl = lookupDeclaration(identifier);
			if (decl) {
				return makeSizeTExprResult(sizeofDeclarationSize(*decl, sizeofNode.sizeof_token()));
			}

			// Handle template parameters in member functions with trailing requires clauses
			// When sizeof(T) is used in a template class member function, T is a template parameter
			// that should be resolved from the instantiated class's template arguments
			if (!decl && !lookupSymbol(identifier).has_value() && current_struct_name_.isValid()) {
				// We're in a member function - try to resolve the template parameter
				std::string_view struct_name = StringTable::getStringView(current_struct_name_);
				size_t param_size_bytes = resolveTemplateSizeFromStructName(struct_name);

				if (param_size_bytes > 0) {
					return makeSizeTExprResult(param_size_bytes);
				}
			}
		}

		if (const auto resolved_size = tryGetTypeSizeForSizeof(type_spec)) {
			size_in_bytes = *resolved_size;
		}
	} else {
		// sizeof(expression) - evaluate the type of the expression
		const ASTNode& expr_node = sizeofNode.type_or_expr();
		if (!expr_node.is<ExpressionNode>()) {
			throw InternalError("sizeof expression argument must be ExpressionNode");
			return ExprResult{};
		}

		// Special handling for identifiers: sizeof(x) where x is a variable
		// This path handles cases where the parser correctly identifies x as an expression
		const ExpressionNode& expr = expr_node.as<ExpressionNode>();
		if (std::holds_alternative<IdentifierNode>(expr)) {
			const IdentifierNode& id_node = std::get<IdentifierNode>(expr);

			// Look up the identifier in the codegen's local symbol table first.
			// If not found (e.g., x in "int x = sizeof(x)" — C++20 point-of-declaration),
			// fall back to the parser's global symbol table where the stub was pre-inserted.
			const DeclarationNode* decl = lookupDeclaration(id_node.name());
			if (!decl) {
				auto sym_opt = gSymbolTable.lookup(id_node.name());
				if (sym_opt.has_value()) {
					decl = get_decl_from_symbol(*sym_opt);
				}
			}
			if (decl) {
				return makeSizeTExprResult(sizeofDeclarationSize(*decl, sizeofNode.sizeof_token()));
			}
		}
		// Special handling for member access: sizeof(s.member) where member is an array
		else if (std::holds_alternative<MemberAccessNode>(expr)) {
			const MemberAccessNode& member_access = std::get<MemberAccessNode>(expr);
			const StructTypeInfo* owner_struct_info = nullptr;
			const StructMember* resolved_member = nullptr;
			if (resolveMemberAccessType(member_access, owner_struct_info, resolved_member) &&
				owner_struct_info != nullptr &&
				resolved_member != nullptr) {
				if (resolved_member->is_reference()) {
					return makeSizeTExprResult(resolved_member->referenced_size_bits / 8);
				}
				return makeSizeTExprResult(resolved_member->size);
			}
		}
		// Special handling for array subscript: sizeof(arr[0])
		// This should not generate runtime code - just get the element type
		else if (std::holds_alternative<ArraySubscriptNode>(expr)) {
			if (const auto size = sema_.getExpressionSizeBytes(expr_node)) {
				return makeSizeTExprResult(*size);
			}
			const ArraySubscriptNode& array_subscript = std::get<ArraySubscriptNode>(expr);
			const ASTNode& array_expr_node = array_subscript.array_expr();

			// Check if the array expression is an identifier
			if (array_expr_node.is<ExpressionNode>()) {
				const ExpressionNode& array_expr = array_expr_node.as<ExpressionNode>();
				if (std::holds_alternative<IdentifierNode>(array_expr)) {
					const IdentifierNode& id_node = std::get<IdentifierNode>(array_expr);

					// Look up the array identifier in the symbol table
					const DeclarationNode* decl = lookupDeclaration(id_node.name());
					if (decl) {
						const TypeSpecifierNode& var_type = decl->type_specifier_node();

						// Get the base element type size
						size_t element_size = 0;
						TypeSpecifierNode element_type = var_type;
						element_type.set_array_dimensions({});
						if (std::optional<size_t> resolved_element_size = tryGetTypeSizeForSizeof(element_type)) {
							element_size = *resolved_element_size;
						}

						// For multidimensional arrays, arr[0] should return size of the sub-array
						// e.g., for int arr[3][4], sizeof(arr[0]) = sizeof(int[4]) = 16
						const auto& dims = decl->array_dimensions();
						if (dims.size() > 1) {
							// Calculate sub-array size: element_size * product of all dims except first
							size_t sub_array_count = 1;
							ConstExpr::EvaluationContext ctx = makeEvalContext(symbol_table);

							for (size_t i = 1; i < dims.size(); ++i) {
								auto eval_result = ConstExpr::Evaluator::evaluate(dims[i], ctx);
								if (!eval_result.success()) {
									// Can't evaluate dimension at compile time, fall through to IR generation
									FLASH_LOG(Codegen, Debug, "sizeof(arr[index]): Could not evaluate dimension ", i,
											  " for '", id_node.name(), "', falling back to IR generation");
									goto fallback_to_ir;
								}

								long long dim_size = eval_result.as_int();
								if (dim_size <= 0) {
									FLASH_LOG(Codegen, Debug, "sizeof(arr[index]): Invalid dimension size ", dim_size,
											  " for '", id_node.name(), "'");
									goto fallback_to_ir;
								}

								sub_array_count *= static_cast<size_t>(dim_size);
							}

							size_in_bytes = element_size * sub_array_count;
							FLASH_LOG(Codegen, Debug, "sizeof(arr[index]): multidim array=", id_node.name(),
									  " element_size=", element_size, " sub_array_count=", sub_array_count,
									  " total=", size_in_bytes);
						} else {
							// Single dimension or non-array, just return element size
							size_in_bytes = element_size;
							FLASH_LOG(Codegen, Debug, "sizeof(arr[index]): array=", id_node.name(),
									  " element_size=", size_in_bytes);
						}

						// Return the size without generating runtime IR
						return makeSizeTExprResult(size_in_bytes);
					}

				fallback_to_ir:

					// If we couldn't resolve compile-time, log and fall through
					FLASH_LOG(Codegen, Debug, "sizeof(arr[index]): Could not resolve '", id_node.name(),
							  "' at compile-time, falling back to IR generation");
				}
			}
		}
		// Special handling for qualified identifiers: sizeof(Foo::val) where val is a static member
		else if (std::holds_alternative<QualifiedIdentifierNode>(expr)) {
			const QualifiedIdentifierNode& qual_id = std::get<QualifiedIdentifierNode>(expr);
			std::string_view struct_name = gNamespaceRegistry.getQualifiedName(qual_id.namespace_handle());
			std::string_view member_name = qual_id.name();
			FLASH_LOG(Codegen, Debug, "sizeof(qualified_id): struct=", struct_name, " member=", member_name);

			size_t member_size = lookupStructMemberSize(struct_name, member_name);
			if (member_size > 0) {
				return makeSizeTExprResult(member_size);
			}
		}

		// Fall back to default expression handling
		// Generate IR for the expression to get its type
		ExprResult expr_result = visitExpressionNode(expr_node.as<ExpressionNode>());

		// Extract type and size from the expression result
		TypeCategory expr_type = expr_result.typeEnum();
		int size_in_bits = expr_result.size_in_bits.value;

		// Handle struct types
		if (expr_type == TypeCategory::Struct) {
			// For struct expressions, we need to look up the type index
			// This is a simplification - in a full implementation we'd track type_index through expressions
			throw InternalError("sizeof(struct_expression) not fully implemented yet");
			return ExprResult{};
		} else {
			size_in_bytes = size_in_bits / 8;
		}
	}

	// Safety check: if size_in_bytes is still 0, something went wrong
	// This shouldn't happen, but add a fallback just in case
	if (size_in_bytes == 0) {
		FLASH_LOG(Codegen, Warning, "sizeof returned 0, this indicates a bug in type size tracking");
	}

	// Return sizeof result as a constant unsigned long long (size_t equivalent)
	// Format: [type, size_bits, value]
	return makeSizeTExprResult(size_in_bytes);
}

ExprResult AstToIr::generateAlignofIr(const AlignofExprNode& alignofNode) {
	size_t alignment = 0;

	if (alignofNode.is_type()) {
		// alignof(type)
		const ASTNode& type_node = alignofNode.type_or_expr();
		if (!type_node.is<TypeSpecifierNode>()) {
			throw InternalError("alignof type argument must be TypeSpecifierNode");
			return ExprResult{};
		}

		const TypeSpecifierNode& type_spec = type_node.as<TypeSpecifierNode>();

		if (const auto resolved_alignment = tryGetTypeAlignmentForAlignof(type_spec)) {
			alignment = *resolved_alignment;
		}
	} else {
		// alignof(expression) - determine the alignment of the expression's type
		const ASTNode& expr_node = alignofNode.type_or_expr();
		if (!expr_node.is<ExpressionNode>()) {
			throw InternalError("alignof expression argument must be ExpressionNode");
			return ExprResult{};
		}

		// Special handling for identifiers: alignof(x) where x is a variable
		const ExpressionNode& expr = expr_node.as<ExpressionNode>();
		if (std::holds_alternative<IdentifierNode>(expr)) {
			const IdentifierNode& id_node = std::get<IdentifierNode>(expr);

			// Look up the identifier in the symbol table
			std::optional<ASTNode> symbol = lookupSymbol(id_node.name());

			if (symbol.has_value()) {
				const DeclarationNode* decl = get_decl_from_symbol(*symbol);
				if (decl) {
					// Get the type alignment from the declaration
					const TypeSpecifierNode& var_type = decl->type_specifier_node();
					if (var_type.category() == TypeCategory::Struct) {
						if (const StructTypeInfo* struct_info = tryGetStructTypeInfo(var_type.type_index())) {
							return makeSizeTExprResult(struct_info->alignment);
						}
					} else {
						// Primitive type - use get_type_size_bits to handle cases where size_in_bits wasn't set
						int size_bits = var_type.size_in_bits();
						if (size_bits == 0) {
							size_bits = get_type_size_bits(var_type.category());
						}
						size_t size_in_bytes = size_bits / 8;
						alignment = calculate_alignment_from_size(size_in_bytes, var_type.category());
						return makeSizeTExprResult(alignment);
					}
				}
			}
		}

		// Fall back to default expression handling
		// Generate IR for the expression to get its type
		ExprResult expr_result = visitExpressionNode(expr_node.as<ExpressionNode>());

		// Extract type and size from the expression result
		TypeCategory expr_type = expr_result.typeEnum();
		int size_in_bits = expr_result.size_in_bits.value;

		// Handle struct types
		if (expr_type == TypeCategory::Struct) {
			// For struct expressions, we need to look up the type index
			// This is a simplification - in a full implementation we'd track type_index through expressions
			throw InternalError("alignof(struct_expression) not fully implemented yet");
			return ExprResult{};
		} else {
			// For primitive types
			size_t size_in_bytes = size_in_bits / 8;
			alignment = calculate_alignment_from_size(size_in_bytes, expr_type);
		}
	}

	// Safety check: alignment should never be 0 for valid types
	assert(alignment != 0 && "alignof returned 0, this indicates a bug in type alignment tracking");

	// Return alignof result as a constant unsigned long long (size_t equivalent)
	// Format: [type, size_bits, value]
	return makeSizeTExprResult(alignment);
}

ExprResult AstToIr::generateOffsetofIr(const OffsetofExprNode& offsetofNode) {
	// offsetof(struct_type, member)
	const TypeSpecifierNode& type_spec = offsetofNode.type_node();
	if (type_spec.category() != TypeCategory::Struct) {
		throw InternalError("offsetof requires a struct type");
		return ExprResult{};
	}

	// Get the struct type info
	size_t type_index = type_spec.type_index().index();
	if (type_index >= getTypeInfoCount()) {
		throw InternalError("Invalid type index for struct");
		return ExprResult{};
	}

	auto path_result = FlashCpp::resolveOffsetofMemberPath(TypeIndex{type_index}, offsetofNode.member_path());
	if (!path_result.success()) {
		throw InternalError(path_result.error_message);
		return ExprResult{};
	}

	return makeSizeTExprResult(path_result.total_offset);
}

bool AstToIr::isScalarType(TypeCategory type, bool is_reference, size_t pointer_depth) const {
	if (is_reference)
		return false;
	if (pointer_depth > 0)
		return true; // Pointers are scalar
	return is_standard_arithmetic_type(type) || type == TypeCategory::Enum || type == TypeCategory::Nullptr || type == TypeCategory::MemberObjectPointer || type == TypeCategory::MemberFunctionPointer;
}

bool AstToIr::isArithmeticType(TypeCategory type) const {
	return ::isArithmeticType(type);
}

bool AstToIr::isFundamentalType(TypeCategory type) const {
	return ::isFundamentalType(type);
}

ExprResult AstToIr::generateTypeTraitIr(const TypeTraitExprNode& traitNode) {
	// Type traits evaluate to a compile-time boolean constant
	bool result = false;

	// Handle no-argument traits first (like __is_constant_evaluated)
	if (traitNode.is_no_arg_trait()) {
		switch (traitNode.kind()) {
		case TypeTraitKind::IsConstantEvaluated:
			// __is_constant_evaluated() - returns true if being evaluated at compile time
			// In runtime code, this always returns false
			// In constexpr context, this would return true
			// For now, return false (runtime context)
			result = false;
			break;
		default:
			result = false;
			break;
		}
		// Return result as a bool constant
		return makeExprResult(nativeTypeIndex(TypeCategory::Bool), SizeInBits{8}, IrOperand{static_cast<unsigned long long>(result ? 1ULL : 0ULL)}, PointerDepth{}, ValueStorage::ContainsData);
	}

	// For traits that require type arguments, extract the type information
	const ASTNode& type_node = traitNode.type_node();
	if (!type_node.is<TypeSpecifierNode>()) {
		throw InternalError("Type trait argument must be TypeSpecifierNode");
		return ExprResult{};
	}

	const TypeSpecifierNode& type_spec = type_node.as<TypeSpecifierNode>();
	TypeCategory type = type_spec.type();
	const TypeCategory type_category = type_spec.category();
	bool is_reference = type_spec.is_reference();
	size_t pointer_depth = type_spec.runtime_pointer_depth();
	auto getStructInfoIfPlainObject = [](const TypeSpecifierNode& spec) -> const StructTypeInfo* {
		if (spec.category() != TypeCategory::Struct || spec.is_reference() || spec.runtime_pointer_depth() != 0 ||
			spec.type_index().index() >= getTypeInfoCount()) {
			return nullptr;
		}
		return getTypeInfo(spec.type_index()).getStructInfo();
	};

	auto getStructPairIfPlainObjects = [&](const TypeSpecifierNode& lhs, const TypeSpecifierNode& rhs)
		-> std::pair<const StructTypeInfo*, const StructTypeInfo*> {
		const StructTypeInfo* lhs_struct = getStructInfoIfPlainObject(lhs);
		const StructTypeInfo* rhs_struct = getStructInfoIfPlainObject(rhs);
		return {lhs_struct, rhs_struct};
	};

	// Get TypeInfo and StructTypeInfo for use by shared evaluator and binary traits
	[[maybe_unused]] const TypeInfo* outer_type_info = tryGetTypeInfo(type_spec.type_index());
	[[maybe_unused]] const StructTypeInfo* outer_struct_info = getStructInfoIfPlainObject(type_spec);

	auto makeBoolTraitResult = [&](bool value) {
		return makeExprResult(
			nativeTypeIndex(TypeCategory::Bool),
			SizeInBits{8},
			IrOperand{static_cast<unsigned long long>(value ? 1ULL : 0ULL)},
			PointerDepth{},
			ValueStorage::ContainsData);
	};

	if (isRecordPropertyTraitOwnedBySharedEvaluator(traitNode.kind())) {
		TypeTraitResult eval_result = evaluateTypeTrait(traitNode);
		return makeBoolTraitResult(eval_result.success && eval_result.value);
	}

	// Handle binary traits that require a second type argument
	switch (traitNode.kind()) {
	case TypeTraitKind::IsBaseOf:
		// __is_base_of(Base, Derived) - Check if Base is a base class of Derived
		if (traitNode.has_second_type()) {
			const ASTNode& second_type_node = traitNode.second_type_node();
			if (second_type_node.is<TypeSpecifierNode>()) {
				const TypeSpecifierNode& derived_spec = second_type_node.as<TypeSpecifierNode>();

				// Both types must be class types (not references, not pointers)
				if (auto [base_struct, derived_struct] = getStructPairIfPlainObjects(type_spec, derived_spec);
					base_struct && derived_struct) {
					if (base_struct && derived_struct) {
						// Same type is considered base of itself
						if (type_spec.type_index() == derived_spec.type_index()) {
							result = true;
						} else {
							// Check if base_struct is in derived_struct's base classes
							for (const auto& base_class : derived_struct->base_classes) {
								if (base_class.type_index == type_spec.type_index()) {
									result = true;
									break;
								}
							}
						}
					}
				}
			}
		}
		break;

	case TypeTraitKind::IsSame: {
		// Identity is `TypeId` equality. The shared evaluator decides it from the
		// canonical types and keeps every pointer level's cv; a local flat
		// comparison here answered true for `int* const*` and `int**`.
		const TypeTraitResult eval_result = evaluateTypeTrait(traitNode);
		result = eval_result.success && eval_result.value;
		break;
	}

	case TypeTraitKind::IsConvertible:
		// __is_convertible(From, To) - Check if From can be converted to To
		if (traitNode.has_second_type()) {
			const ASTNode& second_type_node = traitNode.second_type_node();
			if (second_type_node.is<TypeSpecifierNode>()) {
				const TypeSpecifierNode& to_spec = second_type_node.as<TypeSpecifierNode>();
				const TypeSpecifierNode& from_spec = type_spec;

				TypeCategory from_type = from_spec.category();
				TypeCategory to_type = to_spec.category();
				bool from_is_ref = from_spec.is_reference();
				bool to_is_ref = to_spec.is_reference();
				size_t from_ptr_depth = from_spec.runtime_pointer_depth();
				size_t to_ptr_depth = to_spec.runtime_pointer_depth();

				// Same type is always convertible
				if (from_type == to_type && from_is_ref == to_is_ref &&
					from_ptr_depth == to_ptr_depth &&
					from_spec.type_index() == to_spec.type_index()) {
					result = true;
				}
				// Arithmetic types are generally convertible to each other
				else if (isArithmeticType(from_type) && isArithmeticType(to_type) &&
						 !from_is_ref && !to_is_ref &&
						 from_ptr_depth == 0 && to_ptr_depth == 0) {
					result = true;
				}
				// Pointers with same depth and compatible types
				else if (from_ptr_depth > 0 && to_ptr_depth > 0 &&
						 from_ptr_depth == to_ptr_depth && !from_is_ref && !to_is_ref) {
					// Pointer convertibility (same type or derived-to-base)
					result = (from_type == to_type || from_spec.type_index() == to_spec.type_index());
				}
				// nullptr_t is convertible to any pointer type
				else if (from_type == TypeCategory::Nullptr && to_ptr_depth > 0 && !to_is_ref) {
					result = true;
				}
				// Derived to base conversion for class types
				else if (from_spec.category() == TypeCategory::Struct && to_spec.category() == TypeCategory::Struct &&
						 !from_is_ref && !to_is_ref &&
						 from_ptr_depth == 0 && to_ptr_depth == 0 &&
						 from_spec.type_index().is_valid() &&
						 to_spec.type_index().is_valid()) {
					// Check if from_type is derived from to_type
					if (const StructTypeInfo* from_struct = tryGetStructTypeInfo(from_spec.type_index())) {
						for (const auto& base_class : from_struct->base_classes) {
							if (base_class.type_index == to_spec.type_index()) {
								result = true;
								break;
							}
						}
					}
				}
			}
		}
		break;

	case TypeTraitKind::IsNothrowConvertible:
		// __is_nothrow_convertible(From, To) - Same as IsConvertible but for nothrow conversions
		// For now, use the same logic as IsConvertible (conservative approximation)
		if (traitNode.has_second_type()) {
			const ASTNode& second_type_node = traitNode.second_type_node();
			if (second_type_node.is<TypeSpecifierNode>()) {
				const TypeSpecifierNode& to_spec = second_type_node.as<TypeSpecifierNode>();
				const TypeSpecifierNode& from_spec = type_spec;

				TypeCategory from_type = from_spec.category();
				TypeCategory to_type = to_spec.category();
				bool from_is_ref = from_spec.is_reference();
				bool to_is_ref = to_spec.is_reference();
				size_t from_ptr_depth = from_spec.runtime_pointer_depth();
				size_t to_ptr_depth = to_spec.runtime_pointer_depth();

				// Same type is always nothrow convertible
				if (from_type == to_type && from_is_ref == to_is_ref &&
					from_ptr_depth == to_ptr_depth &&
					from_spec.type_index() == to_spec.type_index()) {
					result = true;
				}
				// Arithmetic types are nothrow convertible to each other
				else if (isArithmeticType(from_type) && isArithmeticType(to_type) &&
						 !from_is_ref && !to_is_ref &&
						 from_ptr_depth == 0 && to_ptr_depth == 0) {
					result = true;
				}
				// Pointers with same depth and compatible types
				else if (from_ptr_depth > 0 && to_ptr_depth > 0 &&
						 from_ptr_depth == to_ptr_depth && !from_is_ref && !to_is_ref) {
					result = (from_type == to_type || from_spec.type_index() == to_spec.type_index());
				}
				// nullptr_t is nothrow convertible to any pointer type
				else if (from_type == TypeCategory::Nullptr && to_ptr_depth > 0 && !to_is_ref) {
					result = true;
				}
				// Derived to base conversion for class types (nothrow if no virtual base)
				else if (from_spec.category() == TypeCategory::Struct && to_spec.category() == TypeCategory::Struct &&
						 !from_is_ref && !to_is_ref &&
						 from_ptr_depth == 0 && to_ptr_depth == 0 &&
						 from_spec.type_index().is_valid() &&
						 to_spec.type_index().is_valid()) {
					// Check if from_type is derived from to_type
					if (const StructTypeInfo* from_struct = tryGetStructTypeInfo(from_spec.type_index())) {
						for (const auto& base_class : from_struct->base_classes) {
							if (base_class.type_index == to_spec.type_index()) {
								// Base class found - nothrow if not virtual
								result = !base_class.is_virtual;
								break;
							}
						}
					}
				}
			}
		}
		break;







	case TypeTraitKind::HasUniqueObjectRepresentations:
		// Types with no padding bits have unique object representations
		// Integral types (except bool), and trivially copyable types without padding
		if (is_integer_type(type) && !is_reference && pointer_depth == 0) {
			result = true;
		}
		// Note: float/double may have padding or non-unique representations
		break;




	case TypeTraitKind::IsLiteralType:
		// __is_literal_type - deprecated in C++17, removed in C++20
		FLASH_LOG(Codegen, Warning, "__is_literal_type is deprecated in C++17 and removed in C++20. "
									"This trait is likely being invoked from a standard library header (e.g., <type_traits>) "
									"that hasn't been fully updated for C++20. In modern C++, use std::is_constant_evaluated() "
									"to check for compile-time contexts, or use other appropriate type traits.");
		// A literal type is one that can be used in constexpr context:
		// - Scalar types
		// - References
		// - Arrays of literal types
		// - Class types that have all of:
		//   - Trivial destructor
		//   - Aggregate type OR has at least one constexpr constructor
		//   - All non-static data members are literal types
		if (isScalarType(type_category, is_reference, pointer_depth) || is_reference) {
			result = true;
		} else if (type_category == TypeCategory::Struct && pointer_depth == 0 && type_spec.type_index().is_valid()) {
			if (const StructTypeInfo* struct_info = tryGetStructTypeInfo(type_spec.type_index())) {
				// Simplified check: assume literal if trivially copyable
				result = !struct_info->has_vtable && !struct_info->hasUserDefinedConstructor();
			}
		}
		break;

	case TypeTraitKind::IsConst:
		// __is_const - checks if type has const qualifier
		result = type_spec.is_const();
		break;

	case TypeTraitKind::IsVolatile:
		// __is_volatile - checks if type has volatile qualifier
		result = type_spec.is_volatile();
		break;

	case TypeTraitKind::IsSigned:
		// __is_signed - checks if integral type is signed
		result = is_signed_integer_type(type) & !is_reference & (pointer_depth == 0);
		break;

	case TypeTraitKind::IsUnsigned:
		// __is_unsigned - checks if integral type is unsigned
		result = (type == TypeCategory::Bool || is_unsigned_integer_type(type)) & !is_reference & (pointer_depth == 0);
		break;

	case TypeTraitKind::IsLayoutCompatible:
		// __is_layout_compatible(T, U) - Check if T and U have the same layout
		if (traitNode.has_second_type()) {
			const ASTNode& second_node = traitNode.second_type_node();
			if (second_node.is<TypeSpecifierNode>()) {
				const TypeSpecifierNode& second_spec = second_node.as<TypeSpecifierNode>();

				// Same type is always layout compatible with itself
				if (type_category == second_spec.category() &&
					pointer_depth == second_spec.runtime_pointer_depth() &&
					is_reference == second_spec.is_reference()) {
					if (type_category == TypeCategory::Struct) {
						result = (type_spec.type_index() == second_spec.type_index());
					} else {
						result = true;
					}
				}
				// Different standard layout types with same size
				else if (isScalarType(type_category, is_reference, pointer_depth) &&
						 isScalarType(second_spec.category(), second_spec.is_reference(), second_spec.runtime_pointer_depth())) {
					result = (type_spec.size_in_bits() == second_spec.size_in_bits());
				}
			}
		}
		break;

	case TypeTraitKind::IsPointerInterconvertibleBaseOf:
		// __is_pointer_interconvertible_base_of(Base, Derived)
		// Check if Base is pointer-interconvertible with Derived
		// According to C++20: requires both to be standard-layout types and
		// Base is either the first base class or shares address with Derived
		if (traitNode.has_second_type()) {
			const ASTNode& derived_node = traitNode.second_type_node();
			if (derived_node.is<TypeSpecifierNode>()) {
				const TypeSpecifierNode& derived_spec = derived_node.as<TypeSpecifierNode>();

				// Both must be class types (not references, not pointers)
				if (auto [base_struct, derived_struct] = getStructPairIfPlainObjects(type_spec, derived_spec);
					base_struct && derived_struct) {
					if (base_struct && derived_struct) {
						// Same type is pointer interconvertible with itself
						if (type_spec.type_index() == derived_spec.type_index()) {
							result = true;
						} else {
							// Both types must be standard-layout for pointer interconvertibility
							bool base_is_standard_layout = base_struct->isStandardLayout();
							bool derived_is_standard_layout = derived_struct->isStandardLayout();

							if (base_is_standard_layout && derived_is_standard_layout) {
								// Check if Base is the first base class at offset 0
								for (size_t i = 0; i < derived_struct->base_classes.size(); ++i) {
									if (derived_struct->base_classes[i].type_index == type_spec.type_index()) {
										// First base class at offset 0 is pointer interconvertible
										result = (i == 0);
										break;
									}
								}
							}
						}
					}
				}
			}
		}
		break;

	case TypeTraitKind::UnderlyingType:
		// __underlying_type(T) returns the underlying type of an enum
		// This is a type query, not a bool result - handle specially
		if (type == TypeCategory::Enum && !is_reference && pointer_depth == 0 &&
			type_spec.type_index().is_valid()) {
			if (const TypeInfo* type_info = tryGetTypeInfo(type_spec.type_index())) {
				const EnumTypeInfo* enum_info = type_info->getEnumInfo();
				if (enum_info) {
					// Return the enum's declared underlying type
					return makeExprResult(nativeTypeIndex(enum_info->underlying_type), enum_info->underlying_size, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
				}
			}
			// Fallback to int if no enum info
			return makeExprResult(nativeTypeIndex(TypeCategory::Int), SizeInBits{32}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
		}
		// For non-enums, this is an error - return false/0
		result = false;
		break;

	default:
		// For all other unary type traits, use the shared evaluator from TypeTraitEvaluator.h
		{
			TypeTraitResult eval_result = evaluateTypeTrait(traitNode.kind(), type_spec, outer_struct_info);
			if (eval_result.success) {
				result = eval_result.value;
			} else {
				result = false;
			}
		}
		break;
	}

	// Return result as a bool constant
	// Format: [type, size_bits, value]
	return makeExprResult(nativeTypeIndex(TypeCategory::Bool), SizeInBits{8}, IrOperand{static_cast<unsigned long long>(result ? 1ULL : 0ULL)}, PointerDepth{}, ValueStorage::ContainsData);
}

// Helper: check if two structs are the same class, including template
// instantiations. A missing type identity cannot grant access.
bool AstToIr::isSameClassOrInstantiation(const StructTypeInfo* a, const StructTypeInfo* b) const {
	if (a == b)
		return true;
	if (!a || !b)
		return false;
	return a->own_type_index_.has_value() &&
		b->own_type_index_.has_value() &&
		*a->own_type_index_ == *b->own_type_index_;
}

// Helper function to check if a variable is a reference by looking it up in the symbol table
// Returns true if the variable is declared as a reference (&  or &&)
bool AstToIr::isVariableReference(std::string_view var_name) const {
	const std::optional<ASTNode> symbol = symbol_table.lookup(var_name);

	if (symbol.has_value() && symbol->is<DeclarationNode>()) {
		const auto& decl = symbol->as<DeclarationNode>();
		const auto& type_spec = decl.type_specifier_node();
		return type_spec.is_lvalue_reference() || type_spec.is_rvalue_reference();
	}

	return false;
}

// Helper function to resolve the struct type and member info for a member access chain
// Handles nested member access like o.inner.callback by recursively resolving types
// Returns true if successfully resolved, with the struct_info and member populated
bool AstToIr::resolveMemberAccessType(const MemberAccessNode& member_access,
									  const StructTypeInfo*& out_struct_info,
									  const StructMember*& out_member) const {
	const ResolvedMemberAccessQueryResult member_access_query = sema_.getResolvedMemberAccessQuery(&member_access);
	if (member_access_query.hasValue()) {
		out_struct_info = member_access_query.owner_struct_info;
		out_member = member_access_query.member;
		return true;
	}
	if (sema_normalized_current_function_ &&
		member_access_query.state == ResolvedMemberAccessQueryResult::State::NotYetAnalyzed) {
		throw InternalError(std::string(StringBuilder()
			.append("Missing sema-owned member access resolution in sema-normalized body for member '")
			.append(member_access.member_name())
			.append("'")
			.commit()));
	}
	if (sema_normalized_current_function_) {
		return false;
	}
	if (!sema_normalized_current_function_ &&
		member_access_query.state == ResolvedMemberAccessQueryResult::State::NotYetAnalyzed) {
		if (sema_.resolveOrGetMemberAccess(member_access, out_struct_info, out_member)) {
			return true;
		}
	}

	// Get the base object expression
	const ASTNode& base_node = member_access.object();
	auto base_type_opt = buildCodegenOverloadResolutionArgType(base_node);
	if (!base_type_opt.has_value()) {
		return false;
	}
	TypeSpecifierNode base_type = *base_type_opt;
	base_type.set_reference_qualifier(ReferenceQualifier::None);

	// If the base type is a pointer, dereference it through its published shape
	if (!projectCanonicalPointee(base_type, base_type)) {
		// Missing canonical shape: UnmigratedNominal or UnmigratedCallable base.
		// The flat peel remains until flat-projection-field-deletion.
		if (base_type.pointer_levels().size() > 0) {
			base_type.remove_pointer_level();
		}
	}

	// The base type should now be a struct type
	if (!isIrStructType(toIrType(base_type.type()))) {
		return false;
	}

	// Look up the struct info
	size_t struct_type_index = base_type.type_index().index();
	if (struct_type_index >= getTypeInfoCount()) {
		return false;
	}
	const TypeInfo& struct_type_info = getTypeInfo(TypeIndex{struct_type_index});
	const StructTypeInfo* struct_info = struct_type_info.getStructInfo();
	if (!struct_info) {
		return false;
	}

	// Find the member in the struct
	std::string_view member_name = member_access.member_name();
	StringHandle member_name_handle = StringTable::getOrInternStringHandle(member_name);
	for (const auto& member : struct_info->members) {
		if (member.getName() == member_name_handle) {
			out_struct_info = struct_info;
			out_member = &member;
			return true;
		}
	}

	return false;
}

// Emit a call to a user-defined conversion operator and return the converted ExprResult.
// Sema-selected conversion paths share this implementation.
std::optional<ExprResult> AstToIr::emitConversionOperatorCall(
	const ExprResult& source, const TypeInfo& source_type_info, const FunctionDeclarationNode& func_decl,
	TypeIndex target_type_index, int target_size_bits, const Token& token, ExpressionContext return_context,
	std::optional<LocalVarId> result_destination, StandardConversionKind trailing_conversion) {
	const TypeSpecifierNode& conversion_return_type = func_decl.decl_node().type_specifier_node();
	const bool decays_array = trailing_conversion == StandardConversionKind::ArrayToPointer;

	// ODR-use: a conversion operator defined in class is inline; this call needs
	// its body even though the source never names the operator.
	requestInlineFunctionEmission(func_decl);

	// Phase 5 Slice K: historical lazy-conversion-operator materialize-and-queue
	// fallback removed. Sema's `tryAnnotateConversion` now eagerly materializes the
	// matching conversion-operator lazy stub through `ensureMemberFunctionMaterialized`
	// at sema time, and the end-of-normalization drain covers any residuals. An audit
	// across the full 2201-test corpus confirmed 0 first-materializer hits here.

	std::string_view struct_name = StringTable::getStringView(source_type_info.name());

	std::string_view mangled_name;
	if (func_decl.has_mangled_name()) {
		mangled_name = func_decl.mangled_name();
	} else {
		// Use the function's parent struct name (handles inherited conversion operators)
		StringHandle operator_struct_name = StringTable::getOrInternStringHandle(func_decl.parent_struct_name());
		if (!operator_struct_name.isValid()) {
			operator_struct_name = StringTable::getOrInternStringHandle(struct_name);
		}
		mangled_name = generateMangledNameForCall(func_decl, operator_struct_name, {});
	}

	TempVar result_var = var_counter.next();

	CallOp call_op = createCallOp(
		result_var,
		StringTable::getOrInternStringHandle(mangled_name),
		target_type_index,
		SizeInBits{target_size_bits},
		true,
		false);
	call_op.applyFunctionControlFlow(func_decl);
	call_op.result_destination = result_destination;
	// Array decay uses the returned address as a by-value pointer in the same
	// ABI register. Describe it that way so consumers do not load the array.
	call_op.returns_pointer = decays_array || conversion_return_type.runtime_pointer_depth() > 0 || isAbiMemberPointerType(conversion_return_type);
	if (call_op.returns_pointer) {
		call_op.return_size_in_bits = SizeInBits{POINTER_SIZE_BITS};
	}
	const bool conversion_returns_reference = !decays_array && (conversion_return_type.is_reference() || conversion_return_type.is_rvalue_reference());
	if (conversion_returns_reference) {
		populateReferenceReturnInfo(call_op, conversion_return_type);
		call_op.return_size_in_bits = SizeInBits{POINTER_SIZE_BITS};
	}
	if (needsHiddenReturnParam(conversion_return_type, context_->isLLP64())) {
		call_op.return_slot = result_var;
	}

	const TypeIndex source_type_index = source_type_info.registeredTypeIndex();
	const TypeIndex owner_type_index = func_decl.access_owner_type_index();
	if (!owner_type_index.is_valid()) {
		throw InternalError("Conversion operator is missing its declaring class");
	}

	// Recover the object address from a pre-evaluated receiver.
	IrValue source_value = toIrValue(source.value);
	std::optional<TempVar> object_address;

	if (const auto* source_temp = std::get_if<TempVar>(&source.value)) {
		TempVar current = *source_temp;
		while (true) {
			auto lvalue_info = getTempVarLValueInfo(current);
			if (!lvalue_info || lvalue_info->offset != 0) {
				break;
			}
			if (lvalue_info->kind == LValueInfo::Kind::Indirect || lvalue_info->kind == LValueInfo::Kind::ReferenceDeref) {
				if (source.storage == ValueStorage::ContainsData) {
					// A load through a pointer or reference made a copy of the object.
					// The lvalue base still holds the original object's address.
					ComputeAddressOp op;
					op.result = var_counter.next();
					op.base = lvalue_info->base;
					op.base_storage = ValueStorage::ContainsAddress;
					op.result_type_index = source_type_index;
					op.result_size_bits = source.size_in_bits;
					object_address = op.result;
					ir_.addInstruction(IrInstruction(IrOpcode::ComputeAddress, std::move(op), token));
				}
				break;
			}
			if (lvalue_info->kind != LValueInfo::Kind::Direct) {
				break;
			}
			if (const auto* base_name = std::get_if<StringHandle>(&lvalue_info->base)) {
				source_value = *base_name;
				break;
			}
			if (const auto* base_local = std::get_if<LocalVarId>(&lvalue_info->base)) {
				source_value = *base_local;
				break;
			}
			if (const auto* base_temp = std::get_if<TempVar>(&lvalue_info->base)) {
				source_value = *base_temp;
				current = *base_temp;
				continue;
			}
			break;
		}
	}

	if (!object_address) {
		const auto* source_temp = std::get_if<TempVar>(&source_value);
		if (source_temp == nullptr && !std::holds_alternative<LocalVarId>(source_value) && !std::holds_alternative<StringHandle>(source_value)) {
			throw InternalError("Conversion operator requires an addressable source object");
		}
		const auto* original_temp = std::get_if<TempVar>(&source.value);
		const bool holds_address = source_temp != nullptr && original_temp != nullptr && source_temp->var_number == original_temp->var_number &&
			source.storage == ValueStorage::ContainsAddress;
		object_address = holds_address ? *source_temp : emitAddressOf(source.category(), source.size_in_bits.value, source_value, token);
	}
	TempVar this_address = *object_address;
	if (source_type_index != owner_type_index) {
		this_address = adjustConversionOperatorReceiver(this_address, source_type_info, owner_type_index, token);
	}
	call_op.args.push_back(makeMemberThisCallArgument(owner_type_index, IrValue(this_address)));

	ir_.addInstruction(IrInstruction(IrOpcode::FunctionCall, std::move(call_op), token));

	if (conversion_returns_reference && !result_destination.has_value()) {
		// A reference-returning conversion call produced a 64-bit object address in
		// RAX. Keep it as an lvalue address instead of treating the pointer bits as
		// the referred-to object value.
		return buildCallReturnResult(conversion_return_type, result_var, return_context, token);
	}
	const IrOperand result_value = result_destination.has_value() ? IrOperand{*result_destination} : IrOperand{result_var};
	return makeExprResult(target_type_index, SizeInBits{target_size_bits}, result_value, PointerDepth{}, ValueStorage::ContainsData);
}

TempVar AstToIr::adjustConversionOperatorReceiver(TempVar address, const TypeInfo& source_type, TypeIndex owner_type_index, const Token& token) {
	const TypeInfo* owner_type = tryGetTypeInfo(owner_type_index);
	const StructTypeInfo* owner = owner_type ? owner_type->getStructInfo() : nullptr;
	if (owner == nullptr || !owner->sizeInBits().is_set()) {
		throw InternalError("Conversion operator receiver is missing its declaring class layout");
	}
	CanonicalTypeTable& types = requireFrontendContext().canonicalTypes();
	const CanonicalTypeImport source = importCanonicalClassTypeInfo(types, source_type);
	const CanonicalTypeImport target = importCanonicalClassTypeInfo(types, *owner_type);
	if (source.status != CanonicalTypeImportStatus::Supported || target.status != CanonicalTypeImportStatus::Supported) {
		throw InternalError("Conversion operator receiver is missing its canonical class identity");
	}
	// [expr.call] adjusts the receiver to the selected member's declaring
	// subobject. The layout adjustment itself does not apply access rules.
	const auto kind = classifyCanonicalDerivedBaseConversion(types, source.type, target.type, BaseSubobjectAccess::IgnoreAccess);
	if (kind == DerivedBaseConversionKind::PublicVirtual) {
		const auto index = types.findVirtualBaseIndex(source.type, target.type);
		if (!index) {
			throw InternalError("Conversion operator receiver is missing its virtual base ABI index");
		}
		VirtualBaseAdjustOp op;
		op.result = var_counter.next();
		op.source = address;
		op.source_is_address = true;
		op.source_type_index = source_type.registeredTypeIndex();
		op.target_type_index = owner_type_index;
		op.virtual_base_index = *index;
		op.base_resolution = VirtualBaseAdjustOp::BaseResolution::MemberReceiver;
		const TempVar result = op.result;
		ir_.addInstruction(IrInstruction(IrOpcode::VirtualBaseAdjust, std::move(op), token));
		return result;
	}
	const auto offset = findCanonicalNonVirtualBaseOffset(types, source.type, target.type, BaseSubobjectAccess::IgnoreAccess);
	if (!offset || *offset > std::numeric_limits<int>::max()) {
		throw InternalError("Conversion operator receiver has no unique base offset");
	}
	if (*offset == 0) {
		return address;
	}
	ComputeAddressOp op;
	op.result = var_counter.next();
	op.base = address;
	op.base_storage = ValueStorage::ContainsAddress;
	op.total_member_offset = static_cast<int>(*offset);
	op.result_type_index = owner_type_index;
	op.result_size_bits = owner->sizeInBits();
	const TempVar result = op.result;
	ir_.addInstruction(IrInstruction(IrOpcode::ComputeAddress, std::move(op), token));
	return result;
}

std::optional<ExprResult> AstToIr::emitSemaSelectedConversionOperatorCall(
	const ExprResult& source, const TypeInfo& source_type_info, const ImplicitCastInfo& cast_info,
	TypeCategory destination_type_category, const Token& token, ExpressionContext return_context) {
	return emitSemaSelectedConversionOperatorCallInternal(source, source_type_info, cast_info, destination_type_category, token,
		return_context, std::nullopt);
}

std::optional<ExprResult> AstToIr::emitSemaSelectedConversionOperatorCall(
	const ExprResult& source, const TypeInfo& source_type_info, const ImplicitCastInfo& cast_info,
	TypeCategory destination_type_category, const Token& token, LocalVarId result_destination) {
	return emitSemaSelectedConversionOperatorCallInternal(source, source_type_info, cast_info, destination_type_category, token,
		ExpressionContext::Load, result_destination);
}

std::optional<ExprResult> AstToIr::emitSemaSelectedConversionOperatorCallInternal(
	const ExprResult& source, const TypeInfo& source_type_info, const ImplicitCastInfo& cast_info,
	TypeCategory destination_type_category, const Token& token,
	ExpressionContext return_context, std::optional<LocalVarId> result_destination) {
	if (cast_info.selected_conversion_function == nullptr) {
		return std::nullopt;
	}
	const FunctionDeclarationNode& conversion_function = *cast_info.selected_conversion_function;
	const TypeSpecifierNode& conversion_return_type = conversion_function.decl_node().type_specifier_node();
	if (conversion_return_type.has_function_signature()) {
		// The implicit closure-to-function-pointer conversion ignores the closure
		// object and yields the address of the generated __invoke function.
		if (auto decayed = tryDecayLambdaClosureToFunctionPointer(source, conversion_return_type, token)) {
			return decayed;
		}
	}
	TypeIndex conversion_return_type_index = conversion_return_type.type_index();
	if (!conversion_return_type_index.is_valid()) {
		conversion_return_type_index = nativeTypeIndex(conversion_return_type.category());
	}
	const CanonicalTypeId conversion_return_type_id = sema_.canonicalizeTypeForImplicitConversion(conversion_return_type);
	const bool conversion_returns_reference = conversion_return_type.is_reference() || conversion_return_type.is_rvalue_reference();
	const bool conversion_returns_member_object_pointer = sema_.isMemberObjectPointerType(conversion_return_type_id);
	const TypeIndex conversion_result_type_index = conversion_returns_member_object_pointer
		? conversion_return_type_index.withCategory(TypeCategory::MemberObjectPointer) : conversion_return_type_index;
	const int conversion_result_size_bits = conversion_returns_member_object_pointer ? POINTER_SIZE_BITS
		: static_cast<int>(conversion_return_type.size_in_bits());
	std::optional<ExprResult> result = emitConversionOperatorCall(source, source_type_info, conversion_function, conversion_result_type_index,
		conversion_result_size_bits, token, return_context, result_destination, cast_info.trailing_standard_conversion);
	if (result && cast_info.trailing_standard_conversion == StandardConversionKind::ArrayToPointer) {
		const CanonicalTypeDesc& destination_desc = sema_.typeContext().get(cast_info.target_type_id);
		const auto pointer_depth = PointerDepth{static_cast<int>(materializeCanonicalTypeSpecifier(destination_desc).runtime_pointer_depth())};
		return makeExprResult(destination_desc.type_index.withCategory(destination_type_category), SizeInBits{POINTER_SIZE_BITS},
			std::move(result->value), pointer_depth, ValueStorage::ContainsData);
	}
	if (result.has_value()) {
		result->pointer_depth = conversion_returns_member_object_pointer ? PointerDepth{}
			: PointerDepth{static_cast<int>(conversion_return_type.runtime_pointer_depth())};
		if (conversion_returns_member_object_pointer) {
			result->ir_type = IrType::MemberObjectPointer;
		}
	}
	if (!result.has_value() || cast_info.trailing_standard_conversion == StandardConversionKind::None) {
		return result;
	}
	if (result->category() == TypeCategory::FunctionPointer && destination_type_category == TypeCategory::FunctionPointer) {
		return result;
	}
	const CanonicalTypeDesc& destination_desc = sema_.typeContext().get(cast_info.target_type_id);
	const bool target_is_reference = destination_desc.ref_qualifier != ReferenceQualifier::None;
	if (cast_info.trailing_standard_conversion == StandardConversionKind::DerivedToBase &&
		!target_is_reference && conversion_return_type.category() == TypeCategory::Struct &&
		destination_desc.category() == TypeCategory::Struct && destination_desc.pointer_levels.empty() &&
		cast_info.trailing_constructor != nullptr) {
		TypeSpecifierNode target_object_type = materializeCanonicalTypeSpecifier(destination_desc);
		target_object_type.set_reference_qualifier(ReferenceQualifier::None);
		ExprResult source_object = *result;
		const CanonicalTypeDesc& conversion_return_desc = sema_.typeContext().get(conversion_return_type_id);
		if (conversion_return_desc.type_index.is_valid()) {
			source_object.type_index = conversion_return_desc.type_index.withCategory(conversion_return_desc.category());
		}
		ASTNode no_source_expression = ASTNode::emplace_node<TypeSpecifierNode>(target_object_type);
		auto materialized = materializeSelectedConvertingConstructor(std::move(source_object), no_source_expression,
			target_object_type, *cast_info.trailing_constructor, token, false, std::nullopt);
		if (!materialized) {
			throw InternalError("Failed to materialize conversion-operator base value tail");
		}
		return *materialized;
	}
	if (cast_info.trailing_standard_conversion == StandardConversionKind::DerivedToBase &&
		target_is_reference && conversion_returns_reference &&
		conversion_return_type.category() == TypeCategory::Struct &&
		result->storage == ValueStorage::ContainsAddress) {
		int target_size_bits = 0;
		if (const TypeInfo* target_info = destination_desc.type_index.is_valid() ? tryGetTypeInfo(destination_desc.type_index) : nullptr) {
			if (const StructTypeInfo* target_struct_info = target_info->getStructInfo();
				target_struct_info != nullptr && target_struct_info->sizeInBits().is_set()) {
				target_size_bits = static_cast<int>(target_struct_info->sizeInBits().value);
			}
		}
		if (target_size_bits <= 0) {
			throw InternalError("Reference conversion tail is missing the target object size");
		}
		return adjustDerivedToBaseAddress(std::move(*result), conversion_return_type_index, destination_desc.type_index,
			SizeInBits{target_size_bits}, token);
	}
	if (cast_info.trailing_standard_conversion == StandardConversionKind::DerivedToBase &&
		conversion_return_type.runtime_pointer_depth() == 1 && destination_desc.pointer_levels.size() == 1 &&
		conversion_return_type.category() == TypeCategory::Struct && destination_desc.category() == TypeCategory::Struct) {
		return adjustDerivedToBasePointer(std::move(*result), conversion_return_type_index,
			destination_desc.type_index, PointerDepth{static_cast<int>(destination_desc.pointer_levels.size())}, token);
	}
	if (cast_info.trailing_standard_conversion == StandardConversionKind::PointerConversion) {
		const CanonicalTypeDesc& conversion_return_desc = sema_.typeContext().get(conversion_return_type_id);
		if (sema_.isMemberObjectPointerType(conversion_return_type_id) && sema_.isMemberObjectPointerType(cast_info.target_type_id)) {
			if (!conversion_return_desc.structural_type_id || !destination_desc.structural_type_id) {
				throw InternalError("Sema-selected member-object-pointer conversion has no canonical types");
			}

			CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
			const TypeId source_member_pointer = canonical_types.withoutTopLevelQualifiers(conversion_return_desc.structural_type_id);
			const TypeId target_member_pointer = canonical_types.withoutTopLevelQualifiers(destination_desc.structural_type_id);
			// One qualifier layer is stripped above. A reference to a data-member pointer is not an adjustment operand.
			if (canonical_types.node(source_member_pointer).kind != CanonicalTypeKind::MemberObjectPointer ||
				canonical_types.node(target_member_pointer).kind != CanonicalTypeKind::MemberObjectPointer) {
				throw InternalError("Sema-selected data-member-pointer conversion has a non-member-pointer shape");
			}
			const TypeId source_owner = canonical_types.memberPointerOwner(source_member_pointer);
			const TypeId target_owner = canonical_types.memberPointerOwner(target_member_pointer);
			if (source_owner != target_owner) {
				return adjustMemberObjectPointerForCanonicalBaseConversion(std::move(*result), source_member_pointer, target_member_pointer, token);
			}
		}
	}
	return generateTypeConversion(*result, conversion_return_type.category(), destination_type_category, cast_info.trailing_standard_conversion, token);
}

bool AstToIr::tryAdjustMemberObjectPointerTypes(TypeId source_member_pointer, TypeId target_member_pointer,
	ExprResult& result, const Token& token) {
	CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
	source_member_pointer = canonical_types.withoutTopLevelQualifiers(canonicalTypeWithoutReference(canonical_types, source_member_pointer));
	target_member_pointer = canonical_types.withoutTopLevelQualifiers(canonicalTypeWithoutReference(canonical_types, target_member_pointer));
	if (canonical_types.node(source_member_pointer).kind != CanonicalTypeKind::MemberObjectPointer ||
		canonical_types.node(target_member_pointer).kind != CanonicalTypeKind::MemberObjectPointer) {
		return false;
	}
	result = adjustMemberObjectPointerForCanonicalBaseConversion(
		std::move(result), source_member_pointer, target_member_pointer, token);
	return true;
}

bool AstToIr::tryAdjustMemberObjectPointerCast(const ImplicitCastInfo& cast_info, ExprResult& result, const Token& token) {
	if (cast_info.cast_kind != StandardConversionKind::PointerConversion ||
		!sema_.isMemberObjectPointerType(cast_info.source_type_id) ||
		!sema_.isMemberObjectPointerType(cast_info.target_type_id)) {
		return false;
	}
	const CanonicalTypeDesc& source_desc = sema_.typeContext().get(cast_info.source_type_id);
	const CanonicalTypeDesc& target_desc = sema_.typeContext().get(cast_info.target_type_id);
	if (!source_desc.structural_type_id || !target_desc.structural_type_id) {
		return false;
	}
	return tryAdjustMemberObjectPointerTypes(
		source_desc.structural_type_id, target_desc.structural_type_id, result, token);
}

ExprResult AstToIr::adjustMemberObjectPointerForCanonicalBaseConversion(
	ExprResult source_member_pointer,
	TypeId source_member_pointer_type,
	TypeId target_member_pointer_type,
	const Token& source_token) {
	CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
	if (canonical_types.node(source_member_pointer_type).kind !=
			CanonicalTypeKind::MemberObjectPointer ||
		canonical_types.node(target_member_pointer_type).kind !=
			CanonicalTypeKind::MemberObjectPointer) {
		throw InternalError(
			"Member-object-pointer base conversion requires canonical member pointer types");
	}
	const TypeId base_owner =
		canonical_types.memberPointerOwner(source_member_pointer_type);
	const TypeId derived_owner =
		canonical_types.memberPointerOwner(target_member_pointer_type);
	const auto base_offset = findCanonicalNonVirtualBaseOffset(canonical_types, derived_owner, base_owner, BaseSubobjectAccess::PublicOnly);
	if (!base_offset.has_value() || *base_offset < 0 ||
		*base_offset > std::numeric_limits<int32_t>::max()) {
		throw InternalError(
			"Sema-selected member-object-pointer conversion has no usable base offset");
	}
	if (*base_offset == 0) {
		return source_member_pointer;
	}

	const SizeInBits member_pointer_size{POINTER_SIZE_BITS};
	const TypedValue source_value = makeTypedValue(
		TypeCategory::MemberObjectPointer,
		member_pointer_size,
		toIrValue(source_member_pointer.value));
	const TempVar adjusted_value = var_counter.next();
	BinaryOp add_offset;
	add_offset.lhs = source_value;
	add_offset.rhs = makeTypedValue(
		TypeCategory::UnsignedLongLong,
		member_pointer_size,
		static_cast<unsigned long long>(*base_offset));
	add_offset.result = adjusted_value;
	ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(add_offset), source_token));

	// A null data-member pointer is all-bits-one in the current x64 target ABI.
	// Preserve it instead of adding the base subobject offset to the sentinel.
	const TempVar is_null_value = var_counter.next();
	BinaryOp compare_null;
	compare_null.lhs = source_value;
	compare_null.rhs = makeTypedValue(
		TypeCategory::UnsignedLongLong,
		member_pointer_size,
		kNullMemberObjectPointerRepresentation);
	compare_null.result = is_null_value;
	ir_.addInstruction(IrInstruction(
		IrOpcode::Equal, std::move(compare_null), source_token));

	const uint32_t label_id = var_counter.next().var_number;
	const StringHandle null_label = StringTable::createStringHandle(
		StringBuilder().append("member_object_pointer_null_").append(
			static_cast<uint64_t>(label_id)));
	const StringHandle end_label = StringTable::createStringHandle(
		StringBuilder().append("member_object_pointer_adjusted_").append(
			static_cast<uint64_t>(label_id)));
	CondBranchOp branch;
	branch.label_true = null_label;
	branch.label_false = end_label;
	branch.condition = makeTypedValue(
		TypeCategory::Bool,
		SizeInBits{8},
		IrValue(is_null_value));
	ir_.addInstruction(IrInstruction(
		IrOpcode::ConditionalBranch, std::move(branch), source_token));

	ir_.addInstruction(IrInstruction(
		IrOpcode::Label, LabelOp{.label_name = null_label}, source_token));
	AssignmentOp preserve_null;
	preserve_null.result = adjusted_value;
	preserve_null.lhs = makeTypedValue(
		TypeCategory::MemberObjectPointer,
		member_pointer_size,
		IrValue(adjusted_value));
	preserve_null.rhs = source_value;
	ir_.addInstruction(IrInstruction(
		IrOpcode::Assignment, std::move(preserve_null), source_token));
	ir_.addInstruction(IrInstruction(
		IrOpcode::Label, LabelOp{.label_name = end_label}, source_token));

	return makeExprResult(
		nativeTypeIndex(TypeCategory::MemberObjectPointer),
		member_pointer_size,
		IrOperand{adjusted_value},
		PointerDepth{},
		ValueStorage::ContainsData);
}
