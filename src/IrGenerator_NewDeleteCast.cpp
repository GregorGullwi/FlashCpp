#include <limits>

#include "Parser.h"
#include "IrGenerator.h"
#include "BuiltinListInitNarrowing.h"
#include "CanonicalShapeQueries.h"
#include "SemanticAnalysis.h"

namespace {

constexpr bool isIntegralConversionType(TypeCategory category) {
	// bool is integral for standard conversions, even though is_integer_type()
	// deliberately excludes types without an integer rank or signedness.
	return is_integer_type(category) || is_bool_type(category);
}

[[noreturn]] void throwNarrowingNewBraceInitDiagnostic(
	CompileContext& context,
	const Token& token,
	TypeCategory source,
	TypeCategory target) {
	std::string_view source_name = getTypeName(source);
	if (source_name.empty()) {
		source_name = "expression";
	}
	std::string_view target_name = getTypeName(target);
	if (target_name.empty()) {
		target_name = "target type";
	}
	const std::string message = std::string(
		StringBuilder()
			.append("Narrowing conversion from '")
			.append(source_name)
			.append("' to '")
			.append(target_name)
			.append("' in direct-list-initialization")
			.commit());
	throw makeStructuredCompileError(
		context.diagnostics(),
		DiagnosticId::NarrowingConversionInListInitialization,
		DiagnosticSeverity::Error,
		SourceLocation::fromToken(token),
		message,
		{});
}

bool heapArrayNeedsCookie(const StructTypeInfo& record) {
	if (NameMangling::g_mangling_style != NameMangling::ManglingStyle::MSVC) {
		return record.hasDestructor();
	}
	return (record.has_vtable && hasStructVirtualDestructor(&record)) || (record.hasDestructor() && !hasStructTrivialDestructor(&record));
}

// [expr.new]: a new-type-id can denote an array through an alias, e.g.
// `using Row = int[4]; new Row[2]` allocates Row[2], not int[2]. Legacy alias
// type specifiers keep the extents in `array_dimensions()` while `size_in_bits()`
// still describes the element type. Ordered declarators already fold every
// extent into getTypeSpecSizeBits(), so only the legacy shape has a multiplier.
unsigned long long newArrayAliasExtentCount(const TypeSpecifierNode& type_spec) {
	if (type_spec.has_ordered_declarator() || !type_spec.is_array_object()) {
		return 1;
	}
	unsigned long long count = 1;
	for (const size_t extent : type_spec.array_dimensions()) {
		if (extent == 0 || count > std::numeric_limits<unsigned long long>::max() / extent) {
			throw InternalError("new-expression array alias extent is not representable");
		}
		count *= static_cast<unsigned long long>(extent);
	}
	return count;
}

// Point initializer diagnostics at the clause that triggered them when the AST
// kept a token; a braced clause inherits the token of its first nested clause.
std::optional<Token> initializerClauseToken(const ASTNode& clause) {
	if (clause.is<ExpressionNode>()) {
		const ExpressionNode& expression = clause.as<ExpressionNode>();
		if (const auto* numeric = std::get_if<NumericLiteralNode>(&expression)) {
			return numeric->source_token();
		}
		if (const auto* identifier = std::get_if<IdentifierNode>(&expression)) {
			return identifier->identifier_token();
		}
		if (const auto* string_literal = std::get_if<StringLiteralNode>(&expression)) {
			return string_literal->source_token();
		}
		if (const auto* constructor_call = std::get_if<ConstructorCallNode>(&expression)) {
			return constructor_call->called_from();
		}
	}
	if (clause.is<InitializerListNode>()) {
		const std::span<const ASTNode> nested = clause.as<InitializerListNode>().initializers();
		if (!nested.empty()) {
			return initializerClauseToken(nested.front());
		}
	}
	return std::nullopt;
}

int newAllocatedObjectSizeBits(const TypeSpecifierNode& type_spec) {
	if (type_spec.has_ordered_declarator()) {
		return getTypeSpecSizeBits(type_spec);
	}
	int size_bits = type_spec.runtime_pointer_depth() > 0 ? POINTER_SIZE_BITS : getTypeSpecSizeBits(type_spec);
	if (!type_spec.is_array_object()) {
		return size_bits;
	}
	const unsigned long long extent_count = newArrayAliasExtentCount(type_spec);
	if (size_bits <= 0 || static_cast<unsigned long long>(size_bits) > static_cast<unsigned long long>(std::numeric_limits<int>::max()) / extent_count) {
		throw InternalError("new-expression array object size is not representable");
	}
	return size_bits * static_cast<int>(extent_count);
}

} // namespace

ExprResult AstToIr::generateNewExpressionIr(const NewExpressionNode& newExpr) {
	if (!newExpr.type_node().is<TypeSpecifierNode>()) {
		FLASH_LOG(Codegen, Error, "New expression type node is not a TypeSpecifierNode");
		return ExprResult{};
	}

	const TypeSpecifierNode& type_spec = newExpr.type_node().as<TypeSpecifierNode>();
	const TypeCategory allocated_type_enum = type_spec.type();
	const int pointer_depth = static_cast<int>(type_spec.runtime_pointer_depth());
	const int size_in_bits = newAllocatedObjectSizeBits(type_spec);
	const bool constructs_record = type_spec.category() == TypeCategory::Struct && pointer_depth == 0;

	// Create a temporary variable for the result (pointer to allocated memory)
	TempVar result_var = var_counter.next();
	auto emit_scalar_new_initializer = [&](TempVar pointer_var) {
		if (constructs_record) {
			return;
		}

		const auto& ctor_args = newExpr.constructor_args();
		if (ctor_args.empty()) {
			if (!newExpr.has_value_init()) {
				return;
			}

			TypedValue zero_init = makeTypedValue(allocated_type_enum, SizeInBits{size_in_bits}, 0ULL);
			emitDereferenceStore(zero_init, allocated_type_enum, size_in_bits, pointer_var, Token());
			return;
		}

		if (ctor_args.size() > 1) {
			FLASH_LOG(Codegen, Warning, "Scalar new initializer has extra arguments; using first");
		}

		ExprResult init_operands = visitExpressionNode(ctor_args[0].as<ExpressionNode>());
		if (newExpr.is_brace_init()) {
			std::optional<ConstExpr::EvalResult> constant_value;
			ConstExpr::EvaluationContext ctx = makeEvalContext(symbol_table);
			if (global_symbol_table_) {
				ctx.global_symbols = global_symbol_table_;
			}
			if (current_struct_name_.isValid()) {
				auto struct_type_it = getTypesByNameMap().find(current_struct_name_);
				if (struct_type_it != getTypesByNameMap().end()) {
					const TypeInfo* struct_type_info = struct_type_it->second;
					ctx.struct_info = struct_type_info->getStructInfo();
				}
			}
			if (ConstExpr::EvalResult eval_result = ConstExpr::Evaluator::evaluate(ctor_args[0], ctx);
				eval_result.success()) {
				constant_value = std::move(eval_result);
			}

			TypeCategory source_category = BuiltinListInitNarrowing::effectiveScalarCategory(init_operands.category(), init_operands.type_index);
			TypeCategory target_category = BuiltinListInitNarrowing::effectiveScalarCategory(type_spec.category(), type_spec.type_index());
			if (BuiltinListInitNarrowing::isNarrowingConversion(source_category, target_category, constant_value)) {
				throwNarrowingNewBraceInitDiagnostic(*context_, type_spec.token(), source_category, target_category);
			}
		}
		init_operands = generateTypeConversion(init_operands, init_operands.category(), allocated_type_enum, Token());
		TypedValue init_value = toTypedValue(init_operands);
		emitDereferenceStore(init_value, allocated_type_enum, size_in_bits, pointer_var, Token());
	};
	auto is_aggregate_for_new_initialization = [](const StructTypeInfo& struct_info) {
		for (const auto& func : struct_info.member_functions) {
			if (func.is_constructor &&
				func.function_decl.is<ConstructorDeclarationNode>() &&
				!func.function_decl.as<ConstructorDeclarationNode>().is_implicit()) {
				return false;
			}
		}
		return true;
	};
	auto emit_new_aggregate_member_stores = [&](TempVar pointer_var, const StructTypeInfo& struct_info) -> bool {
		const auto& ctor_args = newExpr.constructor_args();
		if (ctor_args.empty() ||
			!is_aggregate_for_new_initialization(struct_info)) {
			return false;
		}
		if (ctor_args.size() > struct_info.members.size()) {
			throw makeStructuredCompileError(
				context_->diagnostics(),
				DiagnosticId::TooManyInitializers,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(type_spec.token()),
				"Too many initializers for aggregate type in new-expression",
				{});
		}

		InitializerListNode aggregate_init_list;
		for (size_t member_idx = 0; member_idx < ctor_args.size(); ++member_idx) {
			const ASTNode& argument = ctor_args[member_idx];
			const StructMember& member = struct_info.members[member_idx];
			if (!argument.is<ExpressionNode>() && !argument.is<InitializerListNode>()) {
				throw InternalError("Unsupported aggregate new initializer shape for member '" +
								   std::string(StringTable::getStringView(member.getName())) + "'");
			}
			aggregate_init_list.add_initializer(argument);
		}
		generateNestedMemberStores(
			struct_info,
			aggregate_init_list,
			std::variant<StringHandle, TempVar, LocalVarId>{pointer_var},
			0,
			true,
			Token());

		return true;
	};
	auto emit_struct_new_initializer = [&](TempVar pointer_var, const StructTypeInfo& struct_info) {
		const auto& ctor_args = newExpr.constructor_args();
		if (ctor_args.empty()) {
			if (!struct_info.hasAnyConstructor()) {
				return;
			}

			ConstructorCallOp ctor_op;
			ctor_op.object = pointer_var;
			ctor_op.is_heap_allocated = true;
			fillInDefaultConstructorArguments(ctor_op, struct_info);
			finalizeConstructorCallOp(ctor_op, struct_info, Token());
			ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), Token()));
			return;
		}

		if (!struct_info.hasUserDefinedConstructor()) {
			if (emit_new_aggregate_member_stores(pointer_var, struct_info)) {
				return;
			}
		}

		const ConstructorDeclarationNode* resolved_ctor = nullptr;
		if (ctor_args.size() == 1 && ctor_args[0].is<ExpressionNode>()) {
			resolved_ctor = sema_.getPublishedInitializerConstructor(ctor_args[0]);
		}
		if (!resolved_ctor) {
			resolved_ctor = resolveCodegenConstructorFromArgs(struct_info, ctor_args);
		}
		if (resolved_ctor) {
			ConstructorCallOp ctor_op;
			ctor_op.object = pointer_var;
			ctor_op.is_heap_allocated = true;
			ctor_op.resolved_constructor = resolved_ctor;
			appendConstructorCallArguments(ctor_op, resolved_ctor, ctor_args, Token(), &newExpr);
			finalizeConstructorCallOp(ctor_op, struct_info, Token());
			ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), Token()));
			return;
		}

		if (emit_new_aggregate_member_stores(pointer_var, struct_info)) {
			return;
		}

		throw makeStructuredCompileError(
			context_->diagnostics(),
			DiagnosticId::NoMatchingConstructor,
			DiagnosticSeverity::Error,
			SourceLocation::fromToken(type_spec.token()),
			"No matching constructor found for new-expression",
			{});
	};

	// Check if this is an array allocation (with or without placement)
	if (newExpr.is_array()) {
		// Array allocation: new Type[size] or placement array: new (addr) Type[size]
		// Evaluate the size expression
		if (!newExpr.size_expr().has_value()) {
			FLASH_LOG(Codegen, Error, "Array new without size expression");
			return ExprResult{};
		}
		if (!newExpr.size_expr()->is<ExpressionNode>()) {
			FLASH_LOG(Codegen, Error, "Array size is not an ExpressionNode");
			return ExprResult{};
		}

		ExprResult size_operands = visitExpressionNode(newExpr.size_expr()->as<ExpressionNode>());

		// Check if this is placement array new
		if (newExpr.placement_address().has_value()) {
			// Placement array new: new (address) Type[size]
			// Check that placement_address is an ExpressionNode
			if (!newExpr.placement_address()->is<ExpressionNode>()) {
				FLASH_LOG(Codegen, Error, "Placement address is not an ExpressionNode");
				return ExprResult{};
			}

			ExprResult address_operands = visitExpressionNode(newExpr.placement_address()->as<ExpressionNode>());

			// Create PlacementNewOp for array
			PlacementNewOp op;
			op.result = result_var;
			op.type_index = TypeIndex(type_spec.type_index().index(), allocated_type_enum);
			op.size_in_bytes = size_in_bits / 8;
			op.pointer_depth = PointerDepth{pointer_depth};
			// Convert IrOperand to IrValue
			op.address = toIrValue(address_operands.value);

			ir_.addInstruction(IrInstruction(IrOpcode::PlacementNew, std::move(op), Token()));

			// Handle array initializers for placement new arrays
			// Initialize each array element with the provided initializers
			const auto& array_inits = newExpr.constructor_args();
			if (array_inits.size() > 0) {
				// For struct types, call constructor for each element
				if (constructs_record) {
					TypeIndex type_index = type_spec.type_index();
					if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
						if (type_info->getStructInfo()) {
							const StructTypeInfo* struct_info = type_info->getStructInfo();
							size_t element_size = toSizeT(struct_info->sizeInBytes());

							// Generate initialization for each element
							for (size_t i = 0; i < array_inits.size(); ++i) {
								const ASTNode& init = array_inits[i];

								// Skip if the initializer is not supported
								if (!init.is<InitializerListNode>() && !init.is<ExpressionNode>()) {
									FLASH_LOG(Codegen, Warning, "Unsupported array initializer type, skipping element ", i);
									continue;
								}

								// Calculate offset for this element: base_pointer + i * element_size
								TempVar element_ptr = var_counter.next();

								// Generate: element_ptr = result_var + (i * element_size)
								BinaryOp offset_op{
									.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, result_var),
									.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, static_cast<unsigned long long>(i * element_size)),
									.result = element_ptr,
								};
								ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(offset_op), Token()));

								// Check if initializer is a brace initializer list
								if (init.is<InitializerListNode>()) {
									const InitializerListNode& init_list = init.as<InitializerListNode>();

									// If struct has a constructor, call it with initializer list elements
									if (struct_info->hasAnyConstructor()) {
										ConstructorCallOp ctor_op;
										ctor_op.object = element_ptr;
										ctor_op.is_heap_allocated = true;
										if (init_list.initializers().empty()) {
											fillInDefaultConstructorArguments(ctor_op, *struct_info);
										} else {
											const ConstructorDeclarationNode* resolved_ctor =
												resolveCodegenConstructorFromArgs(*struct_info, init_list.initializers());
											appendConstructorCallArguments(ctor_op, resolved_ctor, init_list.initializers(), Token());
										}
										finalizeConstructorCallOp(ctor_op, *struct_info, Token());

										ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), Token()));
									}
								} else if (init.is<ExpressionNode>()) {
									// Handle direct expression initializer
									FLASH_LOG(Codegen, Warning, "Array element initialized with expression, not initializer list");
								} else {
									FLASH_LOG(Codegen, Warning, "Unexpected array initializer type");
								}
							}
						}
					}
				} else {
					// For primitive types, initialize each element
					size_t element_size = size_in_bits / 8;

					for (size_t i = 0; i < array_inits.size(); ++i) {
						const ASTNode& init = array_inits[i];

						if (init.is<ExpressionNode>()) {
							// Calculate offset for this element
							TempVar element_ptr = var_counter.next();

							// Generate: element_ptr = result_var + (i * element_size)
							BinaryOp offset_op{
								.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, result_var),
								.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, static_cast<unsigned long long>(i * element_size)),
								.result = element_ptr,
							};
							ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(offset_op), Token()));

							// Evaluate the initializer expression
							ExprResult init_operands = visitExpressionNode(init.as<ExpressionNode>());
							TypedValue init_value = toTypedValue(init_operands);
							emitDereferenceStore(init_value, allocated_type_enum, size_in_bits, element_ptr, Token());
						}
					}
				}
			}
		} else {
			// Regular heap-allocated array: new Type[size]
			// Emit a default-constructor loop over [start_index, end_index) with the
			// given stride. The no-initializer path uses start_index == 0; the
			// alias initializer path uses the number of leaves already initialized.
			auto emit_array_default_ctor_loop = [&](TempVar base_ptr, const TypedValue& start_index, const IrValue& end_index, size_t element_size,
				const StructTypeInfo& struct_info) {
				static size_t new_array_counter = 0;
				size_t loop_id = new_array_counter++;
				auto loop_start = StringTable::createStringHandle(StringBuilder().append("new_arr_start_").append(loop_id));
				auto loop_end = StringTable::createStringHandle(StringBuilder().append("new_arr_end_").append(loop_id));

				TempVar i_var = var_counter.next();
				ir_.addInstruction(IrInstruction(IrOpcode::Assignment, AssignmentOp{
																			   .result = i_var,
																			   .lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, i_var),
																			   .rhs = start_index,
																		   },
												 Token()));

				ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = loop_start}, Token()));

				TempVar cmp_var = var_counter.next();
				ir_.addInstruction(IrInstruction(IrOpcode::UnsignedLessThan, BinaryOp{
																					 .lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, i_var),
																					 .rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, end_index),
																					 .result = cmp_var,
																				 },
												 Token()));

				CondBranchOp cond;
				cond.label_true = loop_start;
				cond.label_false = loop_end;
				cond.condition = makeTypedValue(TypeCategory::Bool, SizeInBits{1}, cmp_var);
				auto loop_body = StringTable::createStringHandle(StringBuilder().append("new_arr_body_").append(loop_id));
				cond.label_true = loop_body;
				ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, std::move(cond), Token()));

				ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = loop_body}, Token()));

				TempVar offset_var = var_counter.next();
				ir_.addInstruction(IrInstruction(IrOpcode::Multiply, BinaryOp{
																		 .lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, i_var),
																		 .rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, static_cast<unsigned long long>(element_size)),
																		 .result = offset_var,
																	 },
												 Token()));

				TempVar elem_ptr = var_counter.next();
				ir_.addInstruction(IrInstruction(IrOpcode::Add, BinaryOp{
																	.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, base_ptr),
																	.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, offset_var),
																	.result = elem_ptr,
																},
												 Token()));

				ConstructorCallOp ctor_op;
				ctor_op.object = elem_ptr;
				ctor_op.is_heap_allocated = true;
				fillInDefaultConstructorArguments(ctor_op, struct_info);
				finalizeConstructorCallOp(ctor_op, struct_info, Token());
				ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), Token()));

				ir_.addInstruction(IrInstruction(IrOpcode::Add, BinaryOp{
																	.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, i_var),
																	.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, 1ULL),
																	.result = i_var,
																},
												 Token()));

				ir_.addInstruction(IrInstruction(IrOpcode::Branch, BranchOp{.target_label = loop_start}, Token()));
				ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = loop_end}, Token()));
			};

			// Construct one leaf at leaf_index with the supplied constructor arguments.
			// An empty argument span value-initializes the leaf with its default ctor.
			// Aggregate leaves without a constructor are left alone, matching the
			// non-alias path, instead of finalizing an op with a null ctor.
			auto emit_array_alias_leaf_ctor = [&](TempVar base_ptr, unsigned long long leaf_index, std::span<const ASTNode> ctor_args, size_t leaf_size,
				const StructTypeInfo& struct_info, const Token& source_token) {
				if (!struct_info.hasAnyConstructor()) {
					return;
				}
				TempVar element_ptr = var_counter.next();
				BinaryOp offset_op{
					.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, base_ptr),
					.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, leaf_index * static_cast<unsigned long long>(leaf_size)),
					.result = element_ptr,
				};
				ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(offset_op), Token()));

				ConstructorCallOp ctor_op;
				ctor_op.object = element_ptr;
				ctor_op.is_heap_allocated = true;
				if (ctor_args.empty()) {
					fillInDefaultConstructorArguments(ctor_op, struct_info);
				} else {
					const ConstructorDeclarationNode* resolved_ctor = resolveCodegenConstructorFromArgs(struct_info, ctor_args);
					if (!resolved_ctor) {
						return;
					}
					appendConstructorCallArguments(ctor_op, resolved_ctor, ctor_args, source_token);
				}
				finalizeConstructorCallOp(ctor_op, struct_info, source_token);
				ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), source_token));
			};

			// Create HeapAllocArrayOp
			HeapAllocArrayOp op;
			op.result = result_var;
			op.type_index = TypeIndex(type_spec.type_index().index(), allocated_type_enum);
			op.size_in_bytes = size_in_bits / 8;
			op.pointer_depth = PointerDepth{pointer_depth};
			// Convert IrOperand to IrValue for count
			const auto count = generateTypeConversion(size_operands, size_operands.category(), TypeCategory::UnsignedLongLong, Token());
			IrValue count_value = op.count = toIrValue(count.value);

			// Alias initializer stores land at compile-time leaf indices, so their
			// bound must be known while lowering. Prefer the folded IR value and
			// fall back to constexpr evaluation of the source size expression.
			std::optional<unsigned long long> constant_array_size;
			if (const auto* literal = std::get_if<unsigned long long>(&count_value)) {
				constant_array_size = *literal;
			} else if (newExpr.size_expr().has_value()) {
				ConstExpr::EvaluationContext ctx = makeEvalContext(symbol_table);
				if (global_symbol_table_) {
					ctx.global_symbols = global_symbol_table_;
				}
				const ConstExpr::EvalResult eval_result = ConstExpr::Evaluator::evaluate(*newExpr.size_expr(), ctx);
				if (eval_result.success() && eval_result.as_int() > 0) {
					constant_array_size = static_cast<unsigned long long>(eval_result.as_int());
				}
			}

			// Check if struct type needs a cookie (has destructor)
			bool needs_ctor_loop = false;
			const StructTypeInfo* array_struct_info = nullptr;
			if (constructs_record) {
				TypeIndex type_index = type_spec.type_index();
				if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
					if (const auto* record = type_info->getStructInfo()) {
						array_struct_info = record;
						needs_ctor_loop = record->hasAnyConstructor();
						op.needs_cookie = heapArrayNeedsCookie(*record) || requestImplicitDestructor(*record);
					}
				}
			}

			const auto& array_inits = newExpr.constructor_args();
			// A class-type array alias denotes N arrays of E leaf objects. Keep the
			// allocation bytes unchanged but describe them as N*E leaf elements so
			// the constructor loop, the delete[] cookie and the sized delete all
			// walk the same objects with the leaf stride. Initializer clauses are
			// mapped to those leaves below, so every leaf is constructed exactly
			// once and the cookie never outlives the objects it destroys.
			IrValue element_count_value = count_value;
			const unsigned long long alias_extent_count = constructs_record ? newArrayAliasExtentCount(type_spec) : 1;
			if (alias_extent_count > 1) {
				const TempVar element_count = var_counter.next();
				ir_.addInstruction(IrInstruction(IrOpcode::Multiply, BinaryOp{
					.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, count_value),
					.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, alias_extent_count),
					.result = element_count,
				}, Token()));
				element_count_value = element_count;
				op.count = element_count_value;
				op.size_in_bytes = static_cast<int>(size_in_bits / static_cast<int>(alias_extent_count) / 8);
			}

			ir_.addInstruction(IrInstruction(IrOpcode::HeapAllocArray, std::move(op), Token()));

			// Handle array initializers for heap-allocated arrays
			if (array_inits.size() > 0) {
				// For struct types, call constructor for each element
				if (constructs_record) {
					TypeIndex type_index = type_spec.type_index();
					if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
						if (type_info->getStructInfo()) {
							const StructTypeInfo* struct_info = type_info->getStructInfo();
							size_t element_size = toSizeT(struct_info->sizeInBytes());

							if (alias_extent_count > 1) {
								// [dcl.init.aggr] brace elision: a braced clause explicitly initializes
								// one A = T[E] element, while an unbraced expression initializes one leaf
								// and later unbraced clauses keep filling that element's leaves. Leaves a
								// clause does not cover are value-initialized; the trailing loop fills any
								// alias element left without a clause.
								if (!constant_array_size.has_value()) {
									throw CompileError("Brace-initialized array alias in new-expression requires a constant array size to bound initializer stores");
								}
								const unsigned long long total_leaves = [&]() {
									if (*constant_array_size > std::numeric_limits<unsigned long long>::max() / alias_extent_count) {
										throw InternalError("new-expression array alias leaf count is not representable");
									}
									return *constant_array_size * alias_extent_count;
								}();
								const auto throwTooManyInitializers = [&](const ASTNode& clause, std::string_view message) {
									const Token token = initializerClauseToken(clause).value_or(type_spec.token());
									throw makeStructuredCompileError(
										context_->diagnostics(),
										DiagnosticId::TooManyInitializers,
										DiagnosticSeverity::Error,
										SourceLocation::fromToken(token),
										message,
										{});
								};
								// Check every leaf index before emitting its store. This covers both
								// excessive alias elements and brace-elided leaves past N*E.
								const auto checkLeafIndex = [&](unsigned long long leaf_index, unsigned long long offset, const ASTNode& clause) {
									if (leaf_index >= total_leaves || offset >= total_leaves - leaf_index) {
										throwTooManyInitializers(clause, "Too many initializers for array alias");
									}
								};
								unsigned long long leaf_cursor = 0;
								size_t clause_index = 0;
								bool elision_active = false;
								while (clause_index < array_inits.size()) {
									const ASTNode& clause = array_inits[clause_index];
									const Token clause_token = initializerClauseToken(clause).value_or(type_spec.token());
									if (!elision_active && clause.is<InitializerListNode>()) {
										const std::span<const ASTNode> nested = clause.as<InitializerListNode>().initializers();
										if (static_cast<unsigned long long>(nested.size()) > alias_extent_count) {
											throwTooManyInitializers(nested[static_cast<size_t>(alias_extent_count)], "Too many initializers for array alias element");
										}
										for (size_t j = 0; j < nested.size(); ++j) {
											checkLeafIndex(leaf_cursor, j, nested[j]);
											const ASTNode& leaf_init = nested[j];
											const Token leaf_token = initializerClauseToken(leaf_init).value_or(clause_token);
											if (leaf_init.is<InitializerListNode>()) {
												emit_array_alias_leaf_ctor(result_var, leaf_cursor + j, leaf_init.as<InitializerListNode>().initializers(),
													element_size, *struct_info, leaf_token);
											} else if (leaf_init.is<ExpressionNode>()) {
												emit_array_alias_leaf_ctor(result_var, leaf_cursor + j, std::span<const ASTNode>(&leaf_init, 1),
													element_size, *struct_info, leaf_token);
											} else {
												throw InternalError("Unsupported array alias element initializer");
											}
										}
										for (size_t j = nested.size(); static_cast<unsigned long long>(j) < alias_extent_count; ++j) {
											checkLeafIndex(leaf_cursor, j, clause);
											emit_array_alias_leaf_ctor(result_var, leaf_cursor + j, std::span<const ASTNode>(), element_size, *struct_info, clause_token);
										}
										leaf_cursor += alias_extent_count;
										++clause_index;
										elision_active = false;
										continue;
									}
									// Brace elision: this clause initializes exactly one leaf.
									checkLeafIndex(leaf_cursor, 0, clause);
									if (clause.is<InitializerListNode>()) {
										emit_array_alias_leaf_ctor(result_var, leaf_cursor, clause.as<InitializerListNode>().initializers(),
											element_size, *struct_info, clause_token);
									} else if (clause.is<ExpressionNode>()) {
										emit_array_alias_leaf_ctor(result_var, leaf_cursor, std::span<const ASTNode>(&clause, 1), element_size, *struct_info, clause_token);
									} else {
										throw InternalError("Unsupported array alias initializer");
									}
									++leaf_cursor;
									++clause_index;
									elision_active = (leaf_cursor % alias_extent_count) != 0;
								}
								emit_array_default_ctor_loop(result_var, makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, leaf_cursor),
									element_count_value, element_size, *struct_info);
							} else {
								for (size_t i = 0; i < array_inits.size(); ++i) {
									const ASTNode& init = array_inits[i];

									// Skip if the initializer is not supported
									if (!init.is<InitializerListNode>() && !init.is<ExpressionNode>()) {
										FLASH_LOG(Codegen, Warning, "Unsupported array initializer type in heap array, skipping element ", i);
										continue;
									}

									TempVar element_ptr = var_counter.next();
									BinaryOp offset_op{
										.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, result_var),
										.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, static_cast<unsigned long long>(i * element_size)),
										.result = element_ptr,
									};
									ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(offset_op), Token()));

									if (init.is<InitializerListNode>() && struct_info->hasAnyConstructor()) {
										const InitializerListNode& init_list = init.as<InitializerListNode>();
										ConstructorCallOp ctor_op;
										ctor_op.object = element_ptr;
										ctor_op.is_heap_allocated = true;
										if (init_list.initializers().empty()) {
											fillInDefaultConstructorArguments(ctor_op, *struct_info);
										} else {
											const ConstructorDeclarationNode* resolved_ctor =
												resolveCodegenConstructorFromArgs(*struct_info, init_list.initializers());
											appendConstructorCallArguments(ctor_op, resolved_ctor, init_list.initializers(), Token());
										}
										finalizeConstructorCallOp(ctor_op, *struct_info, Token());

										ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), Token()));
									}
								}
							}
						}
					}
				} else {
					// For primitive types, initialize each element
					size_t element_size = size_in_bits / 8;
					for (size_t i = 0; i < array_inits.size(); ++i) {
						const ASTNode& init = array_inits[i];
						if (init.is<ExpressionNode>()) {
							TempVar element_ptr = var_counter.next();
							BinaryOp offset_op{
								.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, result_var),
								.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, static_cast<unsigned long long>(i * element_size)),
								.result = element_ptr,
							};
							ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(offset_op), Token()));

							ExprResult init_operands = visitExpressionNode(init.as<ExpressionNode>());
							TypedValue init_value = toTypedValue(init_operands);
							emitDereferenceStore(init_value, allocated_type_enum, size_in_bits, element_ptr, Token());
						}
					}
				}
			} else if (needs_ctor_loop && array_struct_info) {
				// No explicit initializers: emit a loop calling the default constructor for each element
				emit_array_default_ctor_loop(result_var, makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, 0ULL),
					element_count_value, toSizeT(array_struct_info->sizeInBytes()), *array_struct_info);
			}
		}
	} else if (newExpr.placement_address().has_value()) {
		// Single object placement new: new (address) Type or new (address) Type(args)
		// Evaluate the placement address expression
		ExprResult address_operands = visitExpressionNode(newExpr.placement_address()->as<ExpressionNode>());

		// Create PlacementNewOp
		PlacementNewOp op;
		op.result = result_var;
		op.type_index = TypeIndex(type_spec.type_index().index(), allocated_type_enum);
		op.size_in_bytes = size_in_bits / 8;
		op.pointer_depth = PointerDepth{pointer_depth};
		// Convert IrOperand to IrValue
		op.address = toIrValue(address_operands.value);

		ir_.addInstruction(IrInstruction(IrOpcode::PlacementNew, std::move(op), Token()));

		// If this is a struct type with a constructor, generate constructor call
		if (constructs_record) {
			TypeIndex type_index = type_spec.type_index();
			if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
					if (type_info->getStructInfo()) {
					// Check if this is an abstract class
					if (type_info->getStructInfo()->is_abstract) {
						throw makeStructuredCompileError(
							context_->diagnostics(),
							DiagnosticId::AbstractClassInstantiation,
							DiagnosticSeverity::Error,
							SourceLocation::fromToken(type_spec.token()),
							std::string("Cannot instantiate abstract class '") + std::string(StringTable::getStringView(type_info->name())) + "'",
							{});
					}

					emit_struct_new_initializer(result_var, *type_info->getStructInfo());
				}
			}
		}

		emit_scalar_new_initializer(result_var);
	} else {
		// Single object allocation: new Type or new Type(args)
		HeapAllocOp op;
		op.result = result_var;
		op.type_index = TypeIndex(type_spec.type_index().index(), allocated_type_enum);
		op.size_in_bytes = size_in_bits / 8;
		op.pointer_depth = PointerDepth{pointer_depth};

		ir_.addInstruction(IrInstruction(IrOpcode::HeapAlloc, std::move(op), Token()));

		// If this is a struct type with a constructor, generate constructor call
		if (constructs_record) {
			TypeIndex type_index = type_spec.type_index();
			if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
				if (type_info->getStructInfo()) {
					// Check if this is an abstract class
					if (type_info->getStructInfo()->is_abstract) {
						throw makeStructuredCompileError(
							context_->diagnostics(),
							DiagnosticId::AbstractClassInstantiation,
							DiagnosticSeverity::Error,
							SourceLocation::fromToken(type_spec.token()),
							std::string("Cannot instantiate abstract class '") + std::string(StringTable::getStringView(type_info->name())) + "'",
							{});
					}

					emit_struct_new_initializer(result_var, *type_info->getStructInfo());
				}
			}
		}

		emit_scalar_new_initializer(result_var);
	}

	// Return the pointer value produced by operator new / placement new.
	// Preserve the pointee type identity (including struct type_index) and add
	// one level of indirection to the allocated type's existing pointer depth.
	return makeExprResult(
		type_spec.type_index().withCategory(allocated_type_enum),
		SizeInBits{POINTER_SIZE_BITS},
		IrOperand{result_var},
		PointerDepth{pointer_depth + 1},
		ValueStorage::ContainsData);
}

void AstToIr::emitReverseArrayDestructors(IrValue pointer, IrValue count, StringHandle struct_name, size_t element_size, const Token& token) {
	auto sizeValue = [](IrValue value) {
		return makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, value);
	};
	const TempVar index = var_counter.next();
	ir_.addInstruction(IrInstruction(IrOpcode::Assignment, AssignmentOp{.result = index, .lhs = sizeValue(index), .rhs = sizeValue(count)}, token));

	const auto loop_start = StringTable::getOrInternStringHandle(StringBuilder().append("__delete_array_start_").append(index.var_number));
	const auto loop_body = StringTable::getOrInternStringHandle(StringBuilder().append("__delete_array_body_").append(index.var_number));
	const auto loop_end = StringTable::getOrInternStringHandle(StringBuilder().append("__delete_array_end_").append(index.var_number));
	// Spill values from the entry path before the label shared with the backedge.
	ir_.addInstruction(IrInstruction(IrOpcode::Branch, BranchOp{.target_label = loop_start}, token));
	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = loop_start}, token));
	ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, CondBranchOp{
		.label_true = loop_body, .label_false = loop_end, .condition = sizeValue(index)}, token));

	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = loop_body}, token));
	ir_.addInstruction(IrInstruction(IrOpcode::Subtract, BinaryOp{.lhs = sizeValue(index), .rhs = sizeValue(1ULL), .result = index}, token));
	const TempVar offset = var_counter.next();
	const auto stride = sizeValue(static_cast<unsigned long long>(element_size));
	ir_.addInstruction(IrInstruction(IrOpcode::Multiply, BinaryOp{.lhs = sizeValue(index), .rhs = stride, .result = offset}, token));
	const TempVar element = var_counter.next();
	ir_.addInstruction(IrInstruction(IrOpcode::Add, BinaryOp{.lhs = sizeValue(pointer), .rhs = sizeValue(offset), .result = element}, token));
	DestructorCallOp destructor;
	destructor.struct_name = struct_name;
	destructor.object = element;
	destructor.object_is_pointer = true;
	ir_.addInstruction(IrInstruction(IrOpcode::DestructorCall, std::move(destructor), token));
	ir_.addInstruction(IrInstruction(IrOpcode::Branch, BranchOp{.target_label = loop_start}, token));

	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = loop_end}, token));
}

void AstToIr::emitArrayDestructionAndDeallocation(IrValue pointer, StringHandle struct_name, size_t element_size, const Token& token) {
	auto sizeValue = [](IrValue value) {
		return makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, value);
	};
	const TempVar raw_pointer = var_counter.next();
	const auto cookie_size = sizeValue(static_cast<unsigned long long>(kArrayAllocationCookieSize));
	ir_.addInstruction(IrInstruction(IrOpcode::Subtract, BinaryOp{.lhs = sizeValue(pointer), .rhs = cookie_size, .result = raw_pointer}, token));
	const TempVar count = emitDereference(TypeCategory::UnsignedLongLong, 64, 1, raw_pointer, token);
	emitReverseArrayDestructors(pointer, count, struct_name, element_size, token);

	HeapFreeOp deallocation{.pointer = raw_pointer, .form = HeapAllocationForm::Array};
	if (NameMangling::g_mangling_style == NameMangling::ManglingStyle::MSVC) {
		const TempVar size = var_counter.next();
		const auto stride = sizeValue(static_cast<unsigned long long>(element_size));
		ir_.addInstruction(IrInstruction(IrOpcode::Multiply, BinaryOp{.lhs = sizeValue(count), .rhs = stride, .result = size}, token));
		ir_.addInstruction(IrInstruction(IrOpcode::Add, BinaryOp{.lhs = sizeValue(size), .rhs = cookie_size, .result = size}, token));
		deallocation.allocation_size = size;
	}
	ir_.addInstruction(IrInstruction(IrOpcode::HeapFree, std::move(deallocation), token));
}

ExprResult AstToIr::generateDeleteExpressionIr(const DeleteExpressionNode& deleteExpr) {
	const Token token;
	const ASTNode& expression = deleteExpr.expr();
	const ExprResult operand = visitExpressionNode(expression.as<ExpressionNode>());
	const IrValue operand_value = toIrValue(operand.value);
	if (const auto* immediate = std::get_if<unsigned long long>(&operand_value); immediate != nullptr && *immediate == 0) {
		return ExprResult{};
	}

	auto& canonical_types = requireFrontendContext().canonicalTypes();
	const TypeId pointer_type = sema_.getExpressionStructuralTypeId(expression);
	const auto pointee = pointer_type ? canonicalPointee(canonical_types, pointer_type) : std::nullopt;
	const bool points_to_pointer = pointee ? canonicalIsPointer(canonical_types, *pointee) : operand.pointer_depth.value > 1;
	const TypeInfo* type = points_to_pointer ? nullptr : tryGetTypeInfo(operand.type_index);
	const StructTypeInfo* record = type != nullptr ? type->getStructInfo() : nullptr;
	const bool uses_msvc_abi = NameMangling::g_mangling_style == NameMangling::ManglingStyle::MSVC;
	const bool is_array = deleteExpr.is_array();

	// Keep the evaluated pointer across destructor calls, which can mutate its source.
	TempVar pointer;
	if (operand.storage == ValueStorage::ContainsAddress) {
		pointer = emitDereference(TypeCategory::UnsignedLongLong, 64, 1, operand_value, token);
	} else if (const auto* temporary = std::get_if<TempVar>(&operand_value)) {
		pointer = *temporary;
	} else {
		pointer = var_counter.next();
		const auto erased_pointer_type = nativeTypeIndex(TypeCategory::Void);
		const auto lhs = makeTypedValue(erased_pointer_type, SizeInBits{64}, pointer, PointerDepth{1});
		const auto rhs = makeTypedValue(erased_pointer_type, SizeInBits{64}, operand_value, PointerDepth{1});
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, AssignmentOp{.result = pointer, .lhs = lhs, .rhs = rhs}, token));
	}

	const auto label_id = var_counter.next().var_number;
	const auto destroy = StringTable::getOrInternStringHandle(StringBuilder().append("__delete_nonnull_").append(label_id));
	const auto done = StringTable::getOrInternStringHandle(StringBuilder().append("__delete_done_").append(label_id));
	ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, CondBranchOp{
		.label_true = destroy, .label_false = done, .condition = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, pointer)}, token));
	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = destroy}, token));

	auto findDestructorSlot = [](const StructTypeInfo& owner) {
		const auto slot = std::ranges::find_if(owner.vtable, [](const StructMemberFunction* member) { return member && member->is_destructor; });
		return slot != owner.vtable.end() ? static_cast<int>(slot - owner.vtable.begin()) : -1;
	};
	int deleting_destructor_slot = -1;
	const BaseClassSpecifier* receiver_base = nullptr;
	if (uses_msvc_abi && record != nullptr && record->has_vtable) {
		deleting_destructor_slot = findDestructorSlot(*record);
		auto findBaseSlot = [&](const auto& bases, bool is_virtual) {
			for (const BaseClassSpecifier& base : bases) {
				if (base.is_virtual != is_virtual || base.is_deferred) {
					continue;
				}
				const StructTypeInfo* base_record = tryGetStructTypeInfo(base.type_index);
				if (base_record != nullptr && (deleting_destructor_slot = findDestructorSlot(*base_record)) >= 0) {
					receiver_base = &base;
					return;
				}
			}
		};
		if (deleting_destructor_slot < 0) {
			findBaseSlot(record->base_classes, false);
		}
		if (deleting_destructor_slot < 0) {
			findBaseSlot(record->virtual_bases, true);
		}
	}

	if (deleting_destructor_slot >= 0) {
		VirtualCallOp call;
		call.object = pointer;
		call.is_pointer_access = true;
		call.object_type_index = operand.type_index;
		if (receiver_base != nullptr) {
			call.object_type_index = receiver_base->type_index;
			if (receiver_base->is_virtual) {
				const auto index = tryFindPublishedVirtualBaseIndex(canonical_types, operand.type_index, receiver_base->type_index);
				if (!index) {
					throw InternalError("Virtual deleting destructor requires a published base offset");
				}
				const TempVar adjusted = var_counter.next();
				VirtualBaseAdjustOp adjust;
				adjust.result = adjusted;
				adjust.source = pointer;
				adjust.source_type_index = operand.type_index;
				adjust.target_type_index = receiver_base->type_index;
				adjust.virtual_base_index = *index;
				adjust.base_resolution = VirtualBaseAdjustOp::BaseResolution::MemberReceiver;
				ir_.addInstruction(IrInstruction(IrOpcode::VirtualBaseAdjust, std::move(adjust), token));
				call.object = adjusted;
			} else if (receiver_base->offset != 0) {
				const TempVar adjusted = var_counter.next();
				const auto address = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, pointer);
				const auto offset = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, static_cast<unsigned long long>(receiver_base->offset));
				ir_.addInstruction(IrInstruction(IrOpcode::Add, BinaryOp{.lhs = address, .rhs = offset, .result = adjusted}, token));
				call.object = adjusted;
			}
		}
		call.object_size = static_cast<int>(record->sizeInBytes().value);
		call.vtable_index = deleting_destructor_slot;
		call.result = makeTypedValue(TypeCategory::Void, SizeInBits{0}, var_counter.next());
		call.arguments.push_back(makeTypedValue(TypeCategory::Int, SizeInBits{32}, is_array ? 3ULL : 1ULL));
		ir_.addInstruction(IrInstruction(IrOpcode::VirtualCall, std::move(call), token));
	} else {
		const bool implicit_destructor = record != nullptr && requestImplicitDestructor(*record);
		if (is_array && record != nullptr && (implicit_destructor || heapArrayNeedsCookie(*record))) {
			emitArrayDestructionAndDeallocation(pointer, type->name(), toSizeT(record->sizeInBytes()), token);
			ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = done}, token));
			return ExprResult{};
		}
		if (!is_array && record != nullptr && (implicit_destructor || record->hasDestructor())) {
			DestructorCallOp destructor;
			destructor.struct_name = type->name();
			destructor.object = pointer;
			destructor.object_is_pointer = true;
			ir_.addInstruction(IrInstruction(IrOpcode::DestructorCall, std::move(destructor), token));
		}
		HeapFreeOp deallocation{.pointer = pointer, .form = is_array ? HeapAllocationForm::Array : HeapAllocationForm::Scalar};
		if (uses_msvc_abi && !is_array) {
			if (record != nullptr && record->hasCompleteObjectLayout()) {
				deallocation.allocation_size = static_cast<unsigned long long>(record->sizeInBytes().value);
			} else if (pointee) {
				deallocation.allocation_size = static_cast<unsigned long long>(tryGetCanonicalObjectSizeBytes(canonical_types, *pointee).value_or(0));
			}
		}
		ir_.addInstruction(IrInstruction(IrOpcode::HeapFree, std::move(deallocation), token));
	}
	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = done}, token));
	return ExprResult{};
}

std::variant<StringHandle, TempVar, LocalVarId> AstToIr::extractBaseOperand(
	const ExprResult& expr_operands,
	TempVar fallback_var,
	const char* cast_name) {

	std::variant<StringHandle, TempVar, LocalVarId> base;
	if (const auto* string = std::get_if<StringHandle>(&expr_operands.value)) {
		base = *string;
	} else if (const auto* local_id = std::get_if<LocalVarId>(&expr_operands.value)) {
		base = *local_id;
	} else if (const auto* temp_var = std::get_if<TempVar>(&expr_operands.value)) {
			// If the TempVar came from a GlobalLoad (its LValueInfo says Kind::Global),
			// use the global name directly so generateAddressOfForReference emits
			// AddressOfOp (RIP-relative LEA) instead of AssignmentOp (copies VALUE, not address).
		auto lv_info = getTempVarLValueInfo(*temp_var);
		if (lv_info.has_value() && lv_info->kind == LValueInfo::Kind::Global) {
			base = std::get<StringHandle>(lv_info->base);
		} else {
			base = *temp_var;
		}
	} else {
		FLASH_LOG_FORMAT(Codegen, Warning, "{}: unexpected value type in ExprResult.value", cast_name);
		base = fallback_var;
	}
	return base;
}

void AstToIr::markReferenceMetadata(
	const ExprResult& expr_operands,
	TempVar result_var,
	TypeCategory target_type,
	int target_size,
	bool is_rvalue_ref,
	const char* cast_name) {

	auto base = extractBaseOperand(expr_operands, result_var, cast_name);
	LValueInfo lvalue_info(LValueInfo::Kind::Direct, base, 0);

	if (is_rvalue_ref) {
		FLASH_LOG_FORMAT(Codegen, Debug, "{} to rvalue reference: marking as xvalue", cast_name);
		setTempVarMetadata(result_var, TempVarMetadata::makeXValue(lvalue_info, target_type, target_size));
	} else {
		FLASH_LOG_FORMAT(Codegen, Debug, "{} to lvalue reference: marking as lvalue", cast_name);
		setTempVarMetadata(result_var, TempVarMetadata::makeLValue(lvalue_info, target_type, target_size));
	}
}

void AstToIr::generateAddressOfForReference(
	const std::variant<StringHandle, TempVar, LocalVarId>& base,
	TempVar result_var,
	TypeCategory target_type,
	int target_size,
	const Token& token,
	const char* cast_name) {

	if (std::holds_alternative<StringHandle>(base) || std::holds_alternative<LocalVarId>(base)) {
		AddressOfOp addr_op;
		addr_op.result = result_var;
		addr_op.operand.setType(target_type);
		addr_op.operand.size_in_bits = SizeInBits{static_cast<int>(target_size)};
		addr_op.operand.pointer_depth = PointerDepth{};
		if (const auto* string = std::get_if<StringHandle>(&base)) {
			addr_op.operand.value = *string;
		} else {
			addr_op.operand.value = std::get<LocalVarId>(base);
		}
		ir_.addInstruction(IrInstruction(IrOpcode::AddressOf, std::move(addr_op), token));
	} else {
			// source is TempVar - it already holds an address, copy it to result_var
		FLASH_LOG_FORMAT(Codegen, Debug, "{}: source is TempVar (address already computed), copying to result", cast_name);
		const TempVar& source_var = std::get<TempVar>(base);
		AssignmentOp assign_op;
		assign_op.result = result_var;
		assign_op.lhs = withStorage(
			makeTypedValue(target_type, SizeInBits{64}, result_var),
			ValueStorage::ContainsAddress);
		assign_op.rhs = withStorage(
			makeTypedValue(target_type, SizeInBits{64}, source_var),
			ValueStorage::ContainsAddress);
		assign_op.is_pointer_store = false;
		assign_op.dereference_rhs_references = false;  // Don't dereference - just copy the pointer!
		assign_op.propagate_rhs_address_metadata = true;
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), token));
	}
}

ExprResult AstToIr::handleRValueReferenceCast(
	const ExprResult& expr_operands,
	int target_size,
	TypeIndex target_type_index,
	const Token& token,
	const char* cast_name) {

		// Create a new TempVar to hold the xvalue result
	TempVar result_var = var_counter.next();

		// Extract base operand and mark as xvalue
	auto base = extractBaseOperand(expr_operands, result_var, cast_name);
	LValueInfo lvalue_info(LValueInfo::Kind::Direct, base, 0);
	FLASH_LOG_FORMAT(Codegen, Debug, "{} to rvalue reference: marking as xvalue", cast_name);
	TypeIndex result_type_index = target_type_index.is_valid() ? target_type_index : expr_operands.type_index;
	TypeCategory result_category = target_type_index.category();
	if (result_category == TypeCategory::Invalid) {
		result_category = expr_operands.typeEnum();
	}
	TempVarMetadata metadata = TempVarMetadata::makeReference(
		result_type_index.withCategory(result_category),
		SizeInBits{target_size},
		ValueCategory::XValue);
	metadata.lvalue_info = lvalue_info;
	setTempVarMetadata(result_var, std::move(metadata));

		// Generate AddressOf operation if needed
	generateAddressOfForReference(base, result_var, result_category, target_size, token, cast_name);

		// Return the xvalue with reference semantics (64-bit pointer size).
		// Use the target type's TypeIndex for struct/enum-to-struct/enum casts
		// (e.g., static_cast<Base&&>(derived)) so downstream conversion-operator
		// lookup sees the cast target's semantic identity, not the source's.
		// Primitive/reference-only targets have no semantic TypeIndex, so keep the
		// source TypeIndex in that case.
	return makeExprResult(result_type_index.withCategory(result_category), SizeInBits{64}, result_var, PointerDepth{}, ValueStorage::ContainsAddress);
}

ExprResult AstToIr::handleLValueReferenceCast(
	const ExprResult& expr_operands,
	int target_size,
	TypeIndex target_type_index,
	const Token& token,
	const char* cast_name) {

		// Create a new TempVar to hold the lvalue result
	TempVar result_var = var_counter.next();

		// Extract base operand and mark as lvalue
	auto base = extractBaseOperand(expr_operands, result_var, cast_name);
	LValueInfo lvalue_info(LValueInfo::Kind::Direct, base, 0);
	FLASH_LOG_FORMAT(Codegen, Debug, "{} to lvalue reference", cast_name);
	TypeIndex result_type_index = target_type_index.is_valid() ? target_type_index : expr_operands.type_index;
	TypeCategory result_category = target_type_index.category();
	if (result_category == TypeCategory::Invalid) {
		result_category = expr_operands.typeEnum();
	}
	TempVarMetadata metadata = TempVarMetadata::makeReference(
		result_type_index.withCategory(result_category),
		SizeInBits{target_size},
		ValueCategory::LValue);
	metadata.lvalue_info = lvalue_info;
	setTempVarMetadata(result_var, std::move(metadata));

		// Generate AddressOf operation if needed
	generateAddressOfForReference(base, result_var, result_category, target_size, token, cast_name);

		// Return the lvalue with reference semantics (64-bit pointer size).
		// Use the target type's TypeIndex for struct-to-struct casts (e.g., static_cast<Base&>(derived))
		// so downstream conversion-operator lookup finds Base's operators, not Derived's.
		// Fall back to the source type_index for non-struct targets (primitives have no TypeIndex).
	return makeExprResult(result_type_index.withCategory(result_category), SizeInBits{64}, result_var, PointerDepth{}, ValueStorage::ContainsAddress);
}

ExprResult AstToIr::generateStaticCastIr(const StaticCastNode& staticCastNode) {
	// A class-to-target static_cast is lowered by the conversion operator sema
	// selected and recorded on the operand expression; consume that annotation
	// rather than re-running lookup. The operand's own slot holds the conversion
	// to the cast target, leaving the cast expression's slot for an enclosing
	// conversion (for example the return type).
	const ASTNode& operand_node = staticCastNode.expr();
	if (operand_node.is<ExpressionNode>()) {
		const auto slot = sema_.getSlot(&operand_node.as<ExpressionNode>());
		if (slot.has_value() && slot->has_cast()) {
			const ImplicitCastInfo& cast_info = sema_.castInfoTable()[slot->cast_info_index.value - 1];
			if (cast_info.cast_kind == StandardConversionKind::UserDefined &&
				cast_info.selected_conversion_function != nullptr) {
				ExprResult operand = visitExpressionNode(operand_node.as<ExpressionNode>(), ExpressionContext::Load);
				const TypeIndex source_type_index = sema_.typeContext().get(cast_info.source_type_id).type_index;
				const TypeInfo* source_type_info = source_type_index.is_valid() ? tryGetTypeInfo(source_type_index) : nullptr;
				if (source_type_info != nullptr) {
					std::optional<ExprResult> converted = emitSemaSelectedConversionOperatorCall(
						operand, *source_type_info, cast_info, sema_.typeContext().get(cast_info.target_type_id).category(), staticCastNode.cast_token(),
						(staticCastNode.target_type().is_reference() || staticCastNode.target_type().is_rvalue_reference())
							? ExpressionContext::LValueAddress : ExpressionContext::Load);
					if (converted.has_value()) {
						return *converted;
					}
				}
			}
		}
	}

		// Get the target type from the type specifier first
	const auto& target_type_node = staticCastNode.target_type();
	TypeCategory target_type = target_type_node.type();
	// A reference's stored size is the pointer size, but the xvalue produced by
	// a reference cast denotes the referred-to object.  Keep the object size in
	// the reference metadata so later loads use the referred type's width.
	int target_size = target_type_node.is_reference()
		? getTypeSpecSizeBits(target_type_node)
		: static_cast<int>(target_type_node.size_in_bits());
	size_t target_pointer_depth = target_type_node.runtime_pointer_depth();
	TypeIndex target_type_index = canonicalize_conversion_target_type(target_type_node.type_index(), target_type);

		// For reference casts (both lvalue and rvalue), we need the address of the expression,
		// not its loaded value. Use LValueAddress context to get the address without dereferencing.
	ExpressionContext eval_context = ExpressionContext::Load;
	if (target_type_node.is_reference()) {
		eval_context = ExpressionContext::LValueAddress;
	}

		// Evaluate the expression to cast
	ExprResult expr_operands = visitExpressionNode(staticCastNode.expr().as<ExpressionNode>(), eval_context);

		// Get the source type
	TypeCategory source_type = expr_operands.typeEnum();
	int source_size = expr_operands.size_in_bits.value;
	TypeIndex source_type_index = expr_operands.type_index;
	// An explicit member-object-pointer cast adjusts the value through the same
	// published base-subobject relation as implicit conversions.
	const TypeId cast_source_member_pointer = sema_.getExpressionStructuralTypeId(staticCastNode.expr());
	const TypeId cast_target_member_pointer = sema_.canonicalStructuralTypeId(target_type_node);
	if (cast_source_member_pointer && cast_target_member_pointer) {
		(void)tryAdjustMemberObjectPointerTypes(
			cast_source_member_pointer, cast_target_member_pointer, expr_operands, staticCastNode.cast_token());
	}
	// Fail closed: a class operand cast to a non-class, non-void, non-reference
	// target must be lowered by the sema-selected conversion operator above.
	// Reaching here means no conversion was recorded, so the reinterpretation
	// below would silently miscompile instead of reporting the missing annotation.
	if (source_type == TypeCategory::Struct && target_type != TypeCategory::Struct &&
		target_type != TypeCategory::Void && !target_type_node.is_reference() &&
		!target_type_node.is_rvalue_reference()) {
		throw InternalError("sema must annotate a class-to-non-class static_cast conversion");
	}
	// The operand's IR type already carries its ABI representation, so a
	// member-pointer source is tested against its null sentinel without
	// re-inferring the semantic type here.
	if (target_type == TypeCategory::Bool &&
		(expr_operands.effectiveIrType() == IrType::MemberObjectPointer ||
		 expr_operands.effectiveIrType() == IrType::MemberFunctionPointer)) {
		return emitNonZeroBoolValue(expr_operands, staticCastNode.cast_token());
	}
	auto source_has_semantic_identity = [&]() {
		if (!source_type_index.is_valid() || source_type_index.index() >= getTypeInfoCount()) {
			return false;
		}
		TypeCategory semantic_type = resolve_type_alias(source_type_index);
		if (!carriesSemanticTypeIndex(semantic_type)) {
			semantic_type = resolve_type_alias(source_type_index);
		}
		return carriesSemanticTypeIndex(semantic_type);
	};
	auto adjustStaticCastDerivedReference = [&]() {
		if (!source_type_index.isStruct() || !target_type_index.isStruct() ||
			source_type_index == target_type_index) {
			return;
		}
		const DerivedBaseConversionInfo base_conversion =
			classifyDerivedBaseConversion(source_type_index, target_type_index);
		if (base_conversion.kind == DerivedBaseConversionKind::Ambiguous)
			throw InternalError("Ambiguous derived-to-base reference cast");
		if (base_conversion.kind == DerivedBaseConversionKind::Inaccessible)
			throw InternalError("Cannot cast to an inaccessible base class");
		if (base_conversion.kind == DerivedBaseConversionKind::UniquePublicNonVirtual ||
			base_conversion.kind == DerivedBaseConversionKind::PublicVirtual) {
			expr_operands = adjustDerivedToBaseAddress(
				std::move(expr_operands),
				source_type_index,
				target_type_index,
				SizeInBits{target_size},
				staticCastNode.cast_token());
		}
	};

	// static_cast of a null pointer constant to a data-member pointer is null
	// member-pointer initialization, so it uses the same sentinel a direct
	// initialization does. A member-pointer source such as &D::first is not a
	// null pointer constant even when its own representation is zero.
	if ((target_type_node.is_member_object_pointer_type() || target_type == TypeCategory::MemberObjectPointer) && isNullPointerConstantExpr(
		expr_operands, staticCastNode.expr())) {
		ExprResult result = makeExprResult(target_type_index, SizeInBits{64}, IrOperand{kNullMemberObjectPointerRepresentation},
			PointerDepth{static_cast<int>(target_pointer_depth)}, ValueStorage::ContainsData);
		result.ir_type = IrType::MemberObjectPointer;
		return result;
	}

	// Special handling for rvalue reference casts: static_cast<T&&>(expr)
	// This produces an xvalue - has identity but can be moved from
	// Equivalent to std::move
	if (target_type_node.is_rvalue_reference()) {
		adjustStaticCastDerivedReference();
		return handleRValueReferenceCast(expr_operands, target_size, target_type_index, staticCastNode.cast_token(), "static_cast");
	}

	// Special handling for lvalue reference casts: static_cast<T&>(expr)
	// This produces an lvalue
	if (target_type_node.is_lvalue_reference()) {
		adjustStaticCastDerivedReference();
		return handleLValueReferenceCast(expr_operands, target_size, target_type_index, staticCastNode.cast_token(), "static_cast");
	}

		// Special handling for pointer casts (e.g., char* to double*, int* to void*, etc.)
		// Pointer casts should NOT generate type conversions - they're just reinterpretations
	if (target_pointer_depth > 0) {
			// Target is a pointer type - this is a pointer cast, not a value conversion
			// Pointer casts are bitcasts - the value stays the same, only the type changes
		// Return the expression with the target pointer type (char64, int64, etc.)
		// All pointers are 64-bit on x64, so size should be 64
		FLASH_LOG_FORMAT(Codegen, Debug, "[PTR_CAST_DEBUG] Pointer cast: source={}, target={}, target_ptr_depth={}",
						 static_cast<int>(source_type), static_cast<int>(target_type), target_pointer_depth);
		if (source_type_index.isStruct() && target_type_index.isStruct() && source_type_index != target_type_index) {
			const DerivedBaseConversionInfo base_conversion =
				classifyDerivedBaseConversion(source_type_index, target_type_index);
			if (base_conversion.kind == DerivedBaseConversionKind::Ambiguous)
				throw InternalError("Ambiguous derived-to-base pointer cast");
			if (base_conversion.kind == DerivedBaseConversionKind::Inaccessible)
				throw InternalError("Cannot cast to an inaccessible base class");
			if ((base_conversion.kind == DerivedBaseConversionKind::UniquePublicNonVirtual ||
				 base_conversion.kind == DerivedBaseConversionKind::PublicVirtual) &&
				target_pointer_depth != 1) {
				throw makeStructuredCompileError(
					context_->diagnostics(),
					DiagnosticId::DerivedToBasePointerCastDepthUnsupported,
					DiagnosticSeverity::Error,
					SourceLocation::fromToken(staticCastNode.cast_token()),
					"Derived-to-base pointer casts require a single pointer level",
					{});
			}
			if (base_conversion.kind == DerivedBaseConversionKind::PublicVirtual) {
				const std::optional<uint32_t> published_virtual_base_index = tryFindPublishedVirtualBaseIndex(
					requireFrontendContext().canonicalTypes(), source_type_index, target_type_index);
				if (!published_virtual_base_index.has_value()) {
					throw InternalError("Finalized virtual-base pointer cast is missing its published ABI index");
				}
				if (!std::holds_alternative<TempVar>(expr_operands.value) &&
					!std::holds_alternative<StringHandle>(expr_operands.value) &&
					!std::holds_alternative<LocalVarId>(expr_operands.value)) {
					throw InternalError("Virtual-base pointer cast requires a pointer value");
				}
				TempVar adjusted_ptr = var_counter.next();
				VirtualBaseAdjustOp adjust_op;
				adjust_op.result = adjusted_ptr;
				adjust_op.source = std::visit(
					[](const auto& value) -> std::variant<StringHandle, TempVar, LocalVarId> {
						using Value = std::decay_t<decltype(value)>;
						if constexpr (std::is_same_v<Value, TempVar> || std::is_same_v<Value, StringHandle> || std::is_same_v<Value, LocalVarId>) {
							return value;
						}
						throw InternalError("Unsupported virtual-base pointer cast operand");
					},
					expr_operands.value);
				adjust_op.source_is_address = false;
				adjust_op.source_type_index = source_type_index;
				adjust_op.target_type_index = target_type_index;
				adjust_op.virtual_base_index = *published_virtual_base_index;
				ir_.addInstruction(IrInstruction(IrOpcode::VirtualBaseAdjust, std::move(adjust_op), staticCastNode.cast_token()));
				return makeExprResult(target_type_index, SizeInBits{64}, IrOperand{adjusted_ptr}, PointerDepth{static_cast<int>(target_pointer_depth)}, ValueStorage::ContainsData);
			}
			if (base_conversion.kind == DerivedBaseConversionKind::UniquePublicNonVirtual) {
				const std::optional<int64_t> published_offset = tryFindPublishedDerivedBaseOffset(requireFrontendContext().canonicalTypes(),
					source_type_index, target_type_index);
				if (!published_offset.has_value()) {
					throw InternalError("Finalized derived-to-base pointer cast is missing its published offset");
				}
				if (*published_offset > 0) {
					TempVar adjusted_ptr = var_counter.next();
					BinaryOp add_offset;
					add_offset.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, toIrValue(expr_operands.value));
					add_offset.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, static_cast<unsigned long long>(*published_offset));
					add_offset.result = adjusted_ptr;
					ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(add_offset), staticCastNode.cast_token()));
					return makeExprResult(target_type_index, SizeInBits{64}, IrOperand{adjusted_ptr},
						PointerDepth{static_cast<int>(target_pointer_depth)}, ValueStorage::ContainsData);
				}
			}
		}
		return makeExprResult(target_type_index, SizeInBits{64}, expr_operands.value, PointerDepth{static_cast<int>(target_pointer_depth)}, ValueStorage::ContainsData);
	}

		// For now, static_cast just changes the type metadata
		// The actual value remains the same (this works for enum to int, int to enum, etc.)
		// More complex casts (e.g., pointer casts, numeric conversions) would need additional logic

		// If the types are the same, just return the expression as-is
	if (source_type == target_type && source_size == target_size) {
		if (source_has_semantic_identity() && !carriesSemanticTypeIndex(target_type)) {
			return makeExprResult(nativeTypeIndex(target_type), SizeInBits{static_cast<int>(target_size)}, expr_operands.value, PointerDepth{}, ValueStorage::ContainsData);
		}
		return expr_operands;
	}

		// Enum/integer static_casts must honor enum underlying size/sign.  Simply
		// retagging metadata makes later integer loads read with the wrong width.
		if (source_type == TypeCategory::Enum && is_integer_type(target_type)) {
			return generateTypeConversion(expr_operands, source_type, target_type, staticCastNode.cast_token());
		}
		if (isIntegralConversionType(source_type) && target_type == TypeCategory::Enum) {
			const TypeCategory target_underlying = resolveEnumUnderlyingTypeCategory(target_type_index);
			if (target_underlying != TypeCategory::Invalid) {
				ExprResult converted = generateTypeConversion(expr_operands, source_type, target_underlying, staticCastNode.cast_token());
				return makeExprResult(target_type_index.withCategory(TypeCategory::Enum),
									  SizeInBits{target_size},
									  converted.value,
									  PointerDepth{},
									  ValueStorage::ContainsData);
			}
		}

		// For float-to-int conversions, generate FloatToInt IR
	if (is_floating_point_type(source_type) && is_integer_type(target_type)) {
		TempVar result_temp = var_counter.next();
			// Extract IrValue from IrOperand - visitExpressionNode returns [type, size, value]
			// where value is TempVar, string_view, unsigned long long, or double
		IrValue from_value = std::visit([](auto&& arg) -> IrValue {
			using T = std::decay_t<decltype(arg)>;
			if constexpr (std::is_same_v<T, TempVar> || std::is_same_v<T, StringHandle> ||
						  std::is_same_v<T, LocalVarId> ||
						  std::is_same_v<T, unsigned long long> || std::is_same_v<T, double>) {
				return arg;
			} else {
					// This shouldn't happen for expression values, but default to 0
				throw InternalError("Couldn't match IrValue to a known type");
				return 0ULL;
			}
		},
										expr_operands.value);

		TypeConversionOp op{
			.result = result_temp,
			.from = makeTypedValue(source_type, SizeInBits{static_cast<int>(source_size)}, from_value),
			.to_type_index = target_type_node.type_index(),
			.to_size_in_bits = SizeInBits{target_size}};
		ir_.addInstruction(IrOpcode::FloatToInt, std::move(op), staticCastNode.cast_token());
		return makeExprResult(nativeTypeIndex(target_type), SizeInBits{static_cast<int>(target_size)}, IrOperand{result_temp}, PointerDepth{}, ValueStorage::ContainsData);
	}

		// For int-to-float conversions, generate IntToFloat IR
	if (isIntegralConversionType(source_type) && is_floating_point_type(target_type)) {
		TempVar result_temp = var_counter.next();
		IrValue from_value = std::visit([](auto&& arg) -> IrValue {
			using T = std::decay_t<decltype(arg)>;
			if constexpr (std::is_same_v<T, TempVar> || std::is_same_v<T, StringHandle> ||
						  std::is_same_v<T, LocalVarId> ||
						  std::is_same_v<T, unsigned long long> || std::is_same_v<T, double>) {
				return arg;
			} else {
				throw InternalError("Couldn't match IrValue to a known type");
				return 0ULL;
			}
		},
										expr_operands.value);

		TypeConversionOp op{
			.result = result_temp,
			.from = makeTypedValue(source_type, SizeInBits{static_cast<int>(source_size)}, from_value),
			.to_type_index = target_type_node.type_index(),
			.to_size_in_bits = SizeInBits{target_size}};
		ir_.addInstruction(IrOpcode::IntToFloat, std::move(op), staticCastNode.cast_token());
		return makeExprResult(nativeTypeIndex(target_type), SizeInBits{static_cast<int>(target_size)}, IrOperand{result_temp}, PointerDepth{}, ValueStorage::ContainsData);
	}

		// For float-to-float conversions (float <-> double), generate FloatToFloat IR
	if (is_floating_point_type(source_type) && is_floating_point_type(target_type) && source_type != target_type) {
		TempVar result_temp = var_counter.next();
		IrValue from_value = std::visit([](auto&& arg) -> IrValue {
			using T = std::decay_t<decltype(arg)>;
			if constexpr (std::is_same_v<T, TempVar> || std::is_same_v<T, StringHandle> ||
						  std::is_same_v<T, LocalVarId> ||
						  std::is_same_v<T, unsigned long long> || std::is_same_v<T, double>) {
				return arg;
			} else {
				throw InternalError("Couldn't match IrValue to a known type");
				return 0ULL;
			}
		},
										expr_operands.value);

		TypeConversionOp op{
			.result = result_temp,
			.from = makeTypedValue(source_type, SizeInBits{static_cast<int>(source_size)}, from_value),
			.to_type_index = target_type_node.type_index(),
			.to_size_in_bits = SizeInBits{target_size}};
		ir_.addInstruction(IrOpcode::FloatToFloat, std::move(op), staticCastNode.cast_token());
		return makeExprResult(nativeTypeIndex(target_type), SizeInBits{static_cast<int>(target_size)}, IrOperand{result_temp}, PointerDepth{}, ValueStorage::ContainsData);
	}

		// For integer-to-bool conversions, normalize to 0 or 1 via != 0
		// e.g. static_cast<bool>(42) must produce 1, not 42
	if (is_integer_type(source_type) && target_type == TypeCategory::Bool) {
		TempVar result_temp = var_counter.next();
		BinaryOp bin_op{
			.lhs = toTypedValue(expr_operands),
			.rhs = makeTypedValue(source_type, SizeInBits{static_cast<int>(source_size)}, 0ULL),
			.result = result_temp,
		};
		ir_.addInstruction(IrInstruction(IrOpcode::NotEqual, std::move(bin_op), staticCastNode.cast_token()));
		return makeExprResult(nativeTypeIndex(TypeCategory::Bool), SizeInBits{8}, IrOperand{result_temp}, PointerDepth{}, ValueStorage::ContainsData);
	}

		// For float-to-bool conversions, normalize to 0 or 1 via != 0.0
	if (is_floating_point_type(source_type) && target_type == TypeCategory::Bool) {
		TempVar result_temp = var_counter.next();
		BinaryOp bin_op{
			.lhs = toTypedValue(expr_operands),
			.rhs = makeTypedValue(source_type, SizeInBits{static_cast<int>(source_size)}, 0.0),
			.result = result_temp,
		};
		ir_.addInstruction(IrInstruction(IrOpcode::FloatNotEqual, std::move(bin_op), staticCastNode.cast_token()));
		return makeExprResult(nativeTypeIndex(TypeCategory::Bool), SizeInBits{8}, IrOperand{result_temp}, PointerDepth{}, ValueStorage::ContainsData);
	}

	// static_cast to actual comparison category types should preserve the wrapper
	// identity instead of treating every struct cast as a raw reinterpretation.
	if (target_type == TypeCategory::Struct && isExactComparisonCategoryType(target_type_node.type_index())) {
		const TypeInfo* target_type_info = tryGetTypeInfo(target_type_node.type_index());
		if (target_type_info && target_type_info->getStructInfo()) {
			return makeExprResult(target_type_node.type_index(),
								  SizeInBits{static_cast<int>(target_type_info->getStructInfo()->sizeInBits().value)},
								  expr_operands.value, PointerDepth{}, ValueStorage::ContainsData);
		}
	}

		// For integer-to-integer conversions where sizes differ, we must emit a
		// proper extension (sign/zero) or truncation IR instruction.  Simply
		// changing the type metadata leaves the underlying storage at the source
		// size, so later reads can include adjacent uninitialized bytes. Delegate
		// to generateTypeConversion, which selects SignExtend/ZeroExtend/Truncate
		// based on signedness and size.
	if (isIntegralConversionType(source_type) && is_integer_type(target_type) && source_size != target_size) {
		return generateTypeConversion(expr_operands, source_type, target_type, staticCastNode.cast_token());
	}

		// For numeric conversions, we might need to generate a conversion instruction
		// For now, just change the type metadata (works for most cases)
	return makeExprResult(nativeTypeIndex(target_type), SizeInBits{static_cast<int>(target_size)}, expr_operands.value, PointerDepth{}, ValueStorage::ContainsData);
}

ExprResult AstToIr::generateTypeidIr(const TypeidNode& typeidNode) {
		// typeid returns a reference to const std::type_info
		// For polymorphic types, we need to get RTTI from the vtable
		// For non-polymorphic types, we return a compile-time constant

	TempVar result_temp = var_counter.next();
	// A pointer or member pointer keeps its pointee and owner only in the
	// canonical shape, and a class may carry only a legacy nominal spelling.
	// Resolve the canonical identity here so codegen emits the type_info for
	// exactly this type instead of the pointee or the registry spelling.
	auto tryResolveCanonicalTypeidType = [](const TypeSpecifierNode& type_node) -> TypeId {
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		CanonicalTypeTransaction transaction(table);
		CanonicalTypeImport imported = importCanonicalType(table, type_node);
		if (imported.status != CanonicalTypeImportStatus::Supported) {
			// A class operand may only carry a legacy nominal spelling. Recover
			// the published class TypeId and reapply this specifier's shape, so
			// a pointer or array to that class keeps its own canonical identity.
			imported = importCanonicalNominalComponent(table, type_node, CanonicalTypeImportContext::Exact);
		}
		if (imported.status != CanonicalTypeImportStatus::Supported) {
			return {};
		}
		TypeId stripped = imported.type;
		const CanonicalTypeNode outer = table.node(stripped);
		if (outer.kind == CanonicalTypeKind::LValueReference || outer.kind == CanonicalTypeKind::RValueReference) {
			stripped = outer.child;
		}
		stripped = table.withoutTopLevelQualifiers(stripped);
		const CanonicalTypeKind kind = table.node(stripped).kind;
		const bool supported_kind = isCanonicalClassTypeKind(kind) || kind == CanonicalTypeKind::Pointer || kind == CanonicalTypeKind::MemberObjectPointer ||
			kind == CanonicalTypeKind::MemberFunctionPointer;
		if (!supported_kind) {
			return {};
		}
		transaction.commit();
		return stripped;
	};
	auto getStructTypeName = [&](TypeIndex type_index) -> StringHandle {
		if (type_index.category() != TypeCategory::Struct || !type_index.is_valid()) {
			return {};
		}
		if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
			if (const StructTypeInfo* struct_info = type_info->getStructInfo()) {
				return struct_info->getName();
			}
		}
		return {};
	};

	if (typeidNode.is_type() || typeidNode.operand().is<TypeSpecifierNode>()) {
			// typeid(Type) - compile-time constant. Instantiation may promote a
			// dependent identifier operand to a TypeSpecifierNode.
		const auto& type_node = typeidNode.operand().as<TypeSpecifierNode>();

			// Get type information
		StringHandle type_name = getStructTypeName(type_node.type_index());

			// Generate IR to get compile-time type_info
		TypeidOp op{
			.result = result_temp,
			.operand = type_name,  // Type name for RTTI lookup
			.type_index = type_node.type_index(),
			.canonical_type = tryResolveCanonicalTypeidType(type_node),
			.is_type = true};
		ir_.addInstruction(IrOpcode::Typeid, std::move(op), typeidNode.typeid_token());
	} else {
		const ASTNode& operand_node = typeidNode.operand();
		const ExpressionNode& operand_expr = operand_node.as<ExpressionNode>();
		TypeSpecifierQueryResult static_expr_type_query =
			sema_.parserSemanticServices().getExpressionTypeQuery(operand_node);
		std::optional<TypeSpecifierNode> static_expr_type =
			static_expr_type_query.state == TypeSpecifierQueryResult::State::Available
				? static_expr_type_query.type
				: std::nullopt;
		if (sema_normalized_current_function_ &&
			static_expr_type_query.state == TypeSpecifierQueryResult::State::NotYetAnalyzed) {
			throw InternalError("Normalized typeid(expr) operand type query remained NotYetAnalyzed");
		}
		auto resolveExprTypeIndex = [&](const ExpressionNode& expr, TypeIndex fallback_type_index) -> TypeIndex {
			if (fallback_type_index.category() == TypeCategory::Struct && fallback_type_index.is_valid()) {
				return fallback_type_index;
			}
			if (sema_normalized_current_function_) {
				return fallback_type_index;
			}

			if (const auto* identifier = std::get_if<IdentifierNode>(&expr)) {
				std::optional<ASTNode> symbol = symbol_table.lookup(identifier->name());
				if (!symbol.has_value() && global_symbol_table_) {
					symbol = global_symbol_table_->lookup(identifier->name());
				}
				if (symbol.has_value()) {
					const auto tryResolveTypeNode = [&](const TypeSpecifierNode& type_node) -> TypeIndex {
						if (type_node.category() == TypeCategory::Struct && type_node.type_index().is_valid()) {
							return type_node.type_index();
						}
						if (type_node.category() == TypeCategory::UserDefined) {
							StringHandle type_name_handle = StringTable::getOrInternStringHandle(type_node.token().value());
							auto it = getTypesByNameMap().find(type_name_handle);
							if (it != getTypesByNameMap().end() && it->second && it->second->getStructInfo() &&
								it->second->getStructInfo()->own_type_index_.has_value()) {
								return *it->second->getStructInfo()->own_type_index_;
							}
						}
						return {};
					};

					if (symbol->is<VariableDeclarationNode>()) {
						return tryResolveTypeNode(symbol->as<VariableDeclarationNode>().declaration().type_specifier_node());
					}
					if (symbol->is<DeclarationNode>()) {
						return tryResolveTypeNode(symbol->as<DeclarationNode>().type_specifier_node());
					}
				}
			}

			return fallback_type_index;
		};
		auto resolveExprIsReference = [&](const ExpressionNode& expr) -> bool {
			if (static_expr_type.has_value() && static_expr_type->is_reference()) {
				return true;
			}
			if (sema_normalized_current_function_) {
				return false;
			}
			if (const auto* identifier = std::get_if<IdentifierNode>(&expr)) {
				std::optional<ASTNode> symbol = symbol_table.lookup(identifier->name());
				if (!symbol.has_value() && global_symbol_table_) {
					symbol = global_symbol_table_->lookup(identifier->name());
				}
				if (symbol.has_value()) {
					if (symbol->is<VariableDeclarationNode>()) {
						return symbol->as<VariableDeclarationNode>().declaration().type_specifier_node().is_reference();
					}
					if (symbol->is<DeclarationNode>()) {
						return symbol->as<DeclarationNode>().type_specifier_node().is_reference();
					}
				}
			}
			return false;
		};
		auto isRuntimeTypeidExpression = [](const ExpressionNode& expr) {
			return std::visit([](const auto& node) -> bool {
				using T = std::decay_t<decltype(node)>;
				if constexpr (std::is_same_v<T, IdentifierNode> ||
							  std::is_same_v<T, QualifiedIdentifierNode> ||
							  std::is_same_v<T, MemberAccessNode> ||
							  std::is_same_v<T, ArraySubscriptNode> ||
							  std::is_same_v<T, PointerToMemberAccessNode>) {
					return true;
				} else if constexpr (std::is_same_v<T, UnaryOperatorNode>) {
					return node.op() == "*";
				} else {
					return false;
				}
			}, expr);
		};
		TypeIndex static_expr_type_index = static_expr_type.has_value() ? static_expr_type->type_index() : TypeIndex{};
		TypeIndex resolved_expr_type_index = resolveExprTypeIndex(operand_expr, static_expr_type_index);
		bool expr_is_reference_object = resolveExprIsReference(operand_expr);
		bool runtime_typeid_candidate = expr_is_reference_object || isRuntimeTypeidExpression(operand_expr);
		bool type_is_polymorphic = false;
		if (resolved_expr_type_index.category() == TypeCategory::Struct && resolved_expr_type_index.is_valid()) {
			if (const TypeInfo* type_info = tryGetTypeInfo(resolved_expr_type_index)) {
				if (const StructTypeInfo* struct_info = type_info->getStructInfo()) {
					type_is_polymorphic = struct_info->has_vtable;
				}
			}
		}
		bool is_runtime_polymorphic_object = runtime_typeid_candidate && type_is_polymorphic;
		ExpressionContext expr_context =
			(is_runtime_polymorphic_object && expr_is_reference_object) ? ExpressionContext::LValueAddress : ExpressionContext::Load;
		ExprResult expr_operands = visitExpressionNode(operand_expr, expr_context);
		if (is_runtime_polymorphic_object) {
			if (!expr_is_reference_object) {
				expr_operands = materializeAddressResult(
					operand_expr,
					std::move(expr_operands),
					typeidNode.typeid_token());
			}

				// typeid(expr) on a polymorphic class expression needs runtime RTTI from the object.
			std::variant<StringHandle, TempVar, LocalVarId> operand_value;
			if (const auto* temp_var = std::get_if<TempVar>(&expr_operands.value)) {
				operand_value = *temp_var;
			} else if (const auto* string_ptr = std::get_if<StringHandle>(&expr_operands.value)) {
				operand_value = *string_ptr;
			} else if (const auto* local_id = std::get_if<LocalVarId>(&expr_operands.value)) {
				operand_value = *local_id;
			} else {
				operand_value = TempVar{0};
			}

			TypeidOp op{
				.result = result_temp,
				.operand = operand_value,
				.type_index = resolved_expr_type_index,
				.is_type = false};
			ir_.addInstruction(IrOpcode::Typeid, std::move(op), typeidNode.typeid_token());

			return makeExprResult(nativeTypeIndex(TypeCategory::Void), SizeInBits{64}, IrOperand{result_temp}, PointerDepth{}, ValueStorage::ContainsData);
		}

		if (static_expr_type.has_value()) {
			TypeidOp op{
				.result = result_temp,
				.operand = getStructTypeName(static_expr_type->type_index()),
				.type_index = static_expr_type->type_index(),
				.canonical_type = tryResolveCanonicalTypeidType(*static_expr_type),
				.is_type = true};
			ir_.addInstruction(IrOpcode::Typeid, std::move(op), typeidNode.typeid_token());

			return makeExprResult(nativeTypeIndex(TypeCategory::Void), SizeInBits{64}, IrOperand{result_temp}, PointerDepth{}, ValueStorage::ContainsData);
		}

		if (sema_normalized_current_function_) {
			throw InternalError("Normalized typeid(expr) is missing a sema-owned operand type");
		}

			// Fallback when semantic typing is unavailable.
			// Extract IrValue from expression result
		std::variant<StringHandle, TempVar, LocalVarId> operand_value;
		if (const auto* temp_var = std::get_if<TempVar>(&expr_operands.value)) {
			operand_value = *temp_var;
		} else if (const auto* string_ptr = std::get_if<StringHandle>(&expr_operands.value)) {
			operand_value = *string_ptr;
		} else if (const auto* local_id = std::get_if<LocalVarId>(&expr_operands.value)) {
			operand_value = *local_id;
		} else {
				// Shouldn't happen - typeid operand should be a variable
			operand_value = TempVar{0};
		}

		TypeidOp op{
			.result = result_temp,
			.operand = operand_value,  // Expression result
			.type_index = expr_operands.type_index,
			.is_type = false};
		ir_.addInstruction(IrOpcode::Typeid, std::move(op), typeidNode.typeid_token());
	}

		// Return pointer to type_info (64-bit pointer)
		// Use void* type for now (Type::Void with pointer depth)
	return makeExprResult(nativeTypeIndex(TypeCategory::Void), SizeInBits{64}, IrOperand{result_temp}, PointerDepth{}, ValueStorage::ContainsData);
}

ExprResult AstToIr::generateDynamicCastIr(const DynamicCastNode& dynamicCastNode) {
		// dynamic_cast<Type>(expr) performs runtime type checking
		// Returns nullptr (for pointers) or throws bad_cast (for references) on failure

		// Get the target type first to determine evaluation context
	const auto& target_type_node = dynamicCastNode.target_type();

		// For reference casts (both lvalue and rvalue), we need the address of the expression,
		// not its loaded value. Use LValueAddress context to get the address without dereferencing.
	ExpressionContext eval_context = ExpressionContext::Load;
	if (target_type_node.is_reference()) {
		eval_context = ExpressionContext::LValueAddress;
	}

		// Evaluate the expression to cast
	ExprResult expr_operands = visitExpressionNode(dynamicCastNode.expr().as<ExpressionNode>(), eval_context);

	const TypeIndex target_type_index = target_type_node.type_index();
	TempVar result_temp = var_counter.next();

		// Extract source pointer from expression result
	TempVar source_ptr;
	if (const auto* temp_var = std::get_if<TempVar>(&expr_operands.value)) {
		source_ptr = *temp_var;
	} else if (std::holds_alternative<StringHandle>(expr_operands.value) || std::holds_alternative<LocalVarId>(expr_operands.value)) {
			// For a named variable, load it into a temp first
		source_ptr = var_counter.next();

			// Generate assignment to load the variable into the temp
		AssignmentOp load_op;
		load_op.result = source_ptr;
		load_op.lhs = makeTypedValue(expr_operands.typeEnum(), expr_operands.size_in_bits, source_ptr);
		load_op.rhs = makeTypedValue(expr_operands.typeEnum(), expr_operands.size_in_bits, toIrValue(expr_operands.value));
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(load_op), dynamicCastNode.cast_token()));
	} else {
		source_ptr = TempVar{0};
	}

	// Generate dynamic_cast IR.
	DynamicCastOp op{
		.result = result_temp,
		.source = source_ptr,
		.source_type_index = expr_operands.type_index,
		.target_type_index = target_type_index,
		.is_reference = target_type_node.is_reference()};
	ir_.addInstruction(IrOpcode::DynamicCast, std::move(op), dynamicCastNode.cast_token());

	// Get result type and size for metadata and return value.
	TypeCategory result_type = target_type_index.category();
	int result_size = static_cast<int>(target_type_node.size_in_bits());
	PointerDepth result_pointer_depth{static_cast<int>(target_type_node.runtime_pointer_depth())};

		// For reference types, the result is a pointer (64 bits), not the struct size
	bool is_reference_cast = target_type_node.is_reference() || target_type_node.is_rvalue_reference();
	if (is_reference_cast) {
		result_size = 64;  // Reference is represented as a pointer
	}

		// Mark value category for reference types
	if (target_type_node.is_rvalue_reference()) {
		markReferenceMetadata(expr_operands, result_temp, result_type, result_size, true, "dynamic_cast");
	} else if (target_type_node.is_lvalue_reference()) {
		markReferenceMetadata(expr_operands, result_temp, result_type, result_size, false, "dynamic_cast");
	}

	// Keep the target class index so another cast can use this result as its source.
	ValueStorage result_storage = is_reference_cast ? ValueStorage::ContainsAddress : ValueStorage::ContainsData;
	return makeExprResult(target_type_index, SizeInBits{result_size}, IrOperand{result_temp}, result_pointer_depth, result_storage);
}

ExprResult AstToIr::generateConstCastIr(const ConstCastNode& constCastNode) {
		// const_cast<Type>(expr) adds or removes const/volatile qualifiers
		// It doesn't change the actual value, just the type metadata

	// Get the target type from the type specifier
	const auto& target_type_node = constCastNode.target_type();
	TypeCategory target_type = target_type_node.type();
	int target_size = static_cast<int>(target_type_node.size_in_bits());
	size_t target_pointer_depth = target_type_node.runtime_pointer_depth();
	TypeIndex target_type_index = canonicalize_conversion_target_type(target_type_node.type_index(), target_type);

		// Reference casts operate on the referred-to object, not a loaded copy.
	ExpressionContext eval_context = ExpressionContext::Load;
	if (target_type_node.is_reference() || target_type_node.is_rvalue_reference()) {
		eval_context = ExpressionContext::LValueAddress;
	}

		// Evaluate the expression to cast
	ExprResult expr_operands = visitExpressionNode(constCastNode.expr().as<ExpressionNode>(), eval_context);

	// Special handling for rvalue reference casts: const_cast<T&&>(expr)
	if (target_type_node.is_rvalue_reference()) {
		return handleRValueReferenceCast(expr_operands, target_size, target_type_index, constCastNode.cast_token(), "const_cast");
	}

	// Special handling for lvalue reference casts: const_cast<T&>(expr)
	if (target_type_node.is_lvalue_reference()) {
		return handleLValueReferenceCast(expr_operands, target_size, target_type_index, constCastNode.cast_token(), "const_cast");
	}

	// const_cast doesn't modify the value, only the type's const/volatile qualifiers
	// For code generation purposes, we just return the expression with the new type metadata
	// The actual value/address remains the same
	return makeExprResult(target_type_index, SizeInBits{static_cast<int>(target_size)}, expr_operands.value, PointerDepth{static_cast<int>(target_pointer_depth)}, ValueStorage::ContainsData);
}

ExprResult AstToIr::generateReinterpretCastIr(const ReinterpretCastNode& reinterpretCastNode) {
		// reinterpret_cast<Type>(expr) reinterprets the bit pattern as a different type
		// It doesn't change the actual bits, just the type interpretation

	// Get the target type from the type specifier
	const auto& target_type_node = reinterpretCastNode.target_type();
	TypeCategory target_type = target_type_node.type();
	int target_size = static_cast<int>(target_type_node.size_in_bits());
	int target_pointer_depth = static_cast<int>(target_type_node.runtime_pointer_depth());
	TypeIndex target_type_index = canonicalize_conversion_target_type(target_type_node.type_index(), target_type);

		// Reference casts need the operand address instead of an already-loaded value.
	ExpressionContext eval_context = ExpressionContext::Load;
	if (target_type_node.is_reference() || target_type_node.is_rvalue_reference()) {
		eval_context = ExpressionContext::LValueAddress;
	}

		// Evaluate the expression to cast
	ExprResult expr_operands = visitExpressionNode(reinterpretCastNode.expr().as<ExpressionNode>(), eval_context);

	// Special handling for rvalue reference casts: reinterpret_cast<T&&>(expr)
	if (target_type_node.is_rvalue_reference()) {
		return handleRValueReferenceCast(expr_operands, target_size, target_type_index, reinterpretCastNode.cast_token(), "reinterpret_cast");
	}

	// Special handling for lvalue reference casts: reinterpret_cast<T&>(expr)
	if (target_type_node.is_lvalue_reference()) {
		return handleLValueReferenceCast(expr_operands, target_size, target_type_index, reinterpretCastNode.cast_token(), "reinterpret_cast");
	}

	// reinterpret_cast of a null pointer constant to a data-member pointer is
	// null member-pointer initialization, so it uses the same sentinel.
	if ((target_type_node.is_member_object_pointer_type() || target_type == TypeCategory::MemberObjectPointer) && isNullPointerConstantExpr(
		expr_operands, reinterpretCastNode.expr())) {
		ExprResult result = makeExprResult(target_type_index, SizeInBits{64}, IrOperand{kNullMemberObjectPointerRepresentation},
			PointerDepth{target_pointer_depth}, ValueStorage::ContainsData);
		result.ir_type = IrType::MemberObjectPointer;
		return result;
	}

	// reinterpret_cast reinterprets the bits without conversion
	// For code generation purposes, we just return the expression with the new type metadata
	// The actual bit pattern remains unchanged
	int result_size = (target_pointer_depth > 0) ? 64 : target_size;
	return makeExprResult(target_type_index, SizeInBits{static_cast<int>(result_size)}, expr_operands.value, PointerDepth{target_pointer_depth}, ValueStorage::ContainsData);
}
