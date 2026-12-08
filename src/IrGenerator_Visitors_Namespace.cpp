#include "Parser.h"
#include "IrGenerator.h"
#include "SemanticAnalysis.h"

bool AstToIr::isNullPointerConstantExpr(const ExprResult& expr_result, const ASTNode& node) {
	if (expr_result.category() == TypeCategory::Nullptr) {
		return true;
	}
	// A pointer-to-member expression is never a null pointer constant, even
	// when its object representation is zero: an offset-zero member address is
	// a valid non-null pointer-to-member.
	const IrType runtime_type = expr_result.effectiveIrType();
	if (runtime_type == IrType::MemberObjectPointer || runtime_type == IrType::MemberFunctionPointer) {
		return false;
	}
	if (const auto* ull_value = std::get_if<unsigned long long>(&expr_result.value)) {
		return *ull_value == 0;
	}
	if (const auto* int_value = std::get_if<int>(&expr_result.value)) {
		return *int_value == 0;
	}
	if (node.is<ExpressionNode>()) {
		if (const auto* identifier = std::get_if<IdentifierNode>(&node.as<ExpressionNode>())) {
			return identifier->name() == "nullptr";
		}
	}
	return false;
}

void AstToIr::visitNamespaceDeclarationNode(const NamespaceDeclarationNode& node) {
	// Namespace declarations themselves don't generate IR - they just provide scope
	// Track the current namespace for proper name mangling
	// For anonymous namespaces, push empty string which will be handled specially by mangling
	current_namespace_stack_.push_back(std::string(node.name()));

	// Visit all declarations within the namespace
	for (const auto& decl : node.declarations()) {
		visit(decl);
	}

		// Pop the namespace from the stack
	current_namespace_stack_.pop_back();
}

void AstToIr::visitUsingDirectiveNode(const UsingDirectiveNode& node) {
	// Using directives don't generate IR - they affect name lookup in the symbol table
	// Add the namespace to the current scope's using directives in the local symbol table
	// (not gSymbolTable, which is the parser's symbol table and has different scope management)
	symbol_table.add_using_directive(node.namespace_handle());
}

void AstToIr::visitUsingDeclarationNode(const UsingDeclarationNode& node) {
	// Using declarations don't generate IR - they import a specific name into the current scope
	// Add the using declaration to the local symbol table (not gSymbolTable)
	FLASH_LOG(Codegen, Debug, "Adding using declaration: ", node.identifier_name(), " from namespace handle=", node.namespace_handle().index);
	symbol_table.add_using_declaration(
		node.identifier_name(),
		node.namespace_handle(),
		node.identifier_name());
}

void AstToIr::visitUsingEnumNode(const UsingEnumNode& node) {
	// C++20 using enum - brings all enumerators of a scoped enum into the current scope
	// Look up the enum type and add all enumerators to the local symbol table
	StringHandle enum_name = node.enum_type_name();

	auto type_it = getTypesByNameMap().find(enum_name);
	if (type_it != getTypesByNameMap().end() && type_it->second->getEnumInfo()) {
		const EnumTypeInfo* enum_info = type_it->second->getEnumInfo();
		TypeIndex enum_type_index = type_it->second->type_index_;

		// Add each enumerator to the local symbol table
		for (const auto& enumerator : enum_info->enumerators) {
			// Create a type node for the enum type
			Token enum_type_token(Token::Type::Identifier,
								  StringTable::getStringView(enum_name), 0, 0, 0);
			auto enum_type_node = ASTNode::emplace_node<TypeSpecifierNode>(
				enum_type_index.withCategory(TypeCategory::Enum), enum_info->sizeInBits().value, enum_type_token,
				CVQualifier::None, ReferenceQualifier::None);

			// Create a declaration node for the enumerator
			Token enumerator_token(Token::Type::Identifier,
								   StringTable::getStringView(enumerator.getName()), 0, 0, 0);
			auto enumerator_decl = ASTNode::emplace_node<DeclarationNode>(enum_type_node, enumerator_token);

			// Insert into local symbol table
			symbol_table.insert(StringTable::getStringView(enumerator.getName()), enumerator_decl);
		}

		FLASH_LOG(Codegen, Debug, "Using enum '", StringTable::getStringView(enum_name),
				  "' - added ", enum_info->enumerators.size(), " enumerators to local scope");
	} else {
		FLASH_LOG(General, Error, "Enum type '", StringTable::getStringView(enum_name),
				  "' not found for 'using enum' declaration");
	}
}

void AstToIr::visitNamespaceAliasNode(const NamespaceAliasNode& node) {
	// Namespace aliases don't generate IR - they create an alias for a namespace
	// Add the alias to the local symbol table (not gSymbolTable)
	symbol_table.add_namespace_alias(node.alias_name(), node.target_namespace());
}

void AstToIr::visitReturnStatementNode(const ReturnStatementNode& node) {
	if (node.expression()) {
		const auto& expr_opt = node.expression();

		// Handle InitializerListNode for braced initializers in return statements
		if (expr_opt->is<InitializerListNode>()) {
			// Create a temporary variable to hold the initialized struct
			TempVar temp_var = var_counter.next();

			// Generate initialization code similar to variable declarations
			const InitializerListNode& init_list = expr_opt->as<InitializerListNode>();

			// Braced return of an aggregate is aggregate initialization. The return
			// type index is the class being initialized; matching another class by
			// size drops nested braces and leaves the result zero.
			if (current_function_return_type_index_.category() == TypeCategory::Struct) {
				const StructTypeInfo* return_struct = tryGetStructTypeInfo(current_function_return_type_index_);
				if (return_struct && return_struct->isAggregate()) {
					generateNestedMemberStores(*return_struct, init_list, temp_var, 0, false, node.return_token());
					emitSehFinallyCallsBeforeReturn(node.return_token());
					emitAndClearFullExpressionTempDestructors();
					emitDestructorsForNonLocalExit(0, DestructorSkip::None);
					emitReturn(temp_var, currentFunctionReturnTypeIndex(), current_function_return_size_, node.return_token(), ValueStorage::ContainsData);
					return;
				}
			}

			// Get struct type information
			TypeCategory return_category = current_function_return_type_index_.category();
			int return_size = current_function_return_size_;

			if (return_category != TypeCategory::Struct) {
				FLASH_LOG(Codegen, Error, "InitializerListNode in return statement for non-struct type");
				return;
			}

			// Find the struct info
			const StructTypeInfo* struct_info = nullptr;

			// Look up the struct by return type index or name
			for (size_t i = 0; i < getTypeInfoCount(); ++i) {
				if (getTypeInfo(TypeIndex{i}).getStructInfo() &&
					static_cast<int>(getTypeInfo(TypeIndex{i}).getStructInfo()->sizeInBits().value) == return_size) {
					struct_info = getTypeInfo(TypeIndex{i}).getStructInfo();
					break;
				}
			}

			if (!struct_info) {
				FLASH_LOG(Codegen, Error, "Could not find struct type info for return type");
				return;
			}

			// Process initializer list to generate member stores
			const auto& initializers = init_list.initializers();
			std::unordered_map<StringHandle, const ASTNode*> member_values;
			size_t positional_index = 0;

			for (size_t i = 0; i < initializers.size(); ++i) {
				if (init_list.is_designated(i)) {
						// Designated initializer - use member name
					StringHandle member_name = init_list.member_name(i);
					member_values[member_name] = &initializers[i];
				} else {
						// Positional initializer - map to member by index
					if (positional_index < struct_info->members.size()) {
						StringHandle member_name = struct_info->members[positional_index].getName();
						member_values[member_name] = &initializers[i];
						positional_index++;
					}
				}
			}

			// Generate member stores for each initialized member
			for (const StructMember& member : struct_info->members) {
				StringHandle member_name_handle = member.getName();
				auto it = member_values.find(member_name_handle);

				if (it != member_values.end()) {
						// Evaluate the initializer expression
					const ASTNode* init_expr = it->second;
					if (init_expr->is<ExpressionNode>()) {
						ExprResult init_result = visitExpressionNode(init_expr->as<ExpressionNode>());
							// Generate member store
						MemberStoreOp store_op;
						store_op.object = temp_var;
						store_op.member_name = member.getName();
						store_op.offset = static_cast<int>(member.offset);
						// Create TypedValue from result
						store_op.value = toTypedValue(init_result);
						store_op.ref_qualifier = CVReferenceQualifier::None;
						ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(store_op), node.return_token()));
					}
				}
			}

			// Call any enclosing __finally funclets before returning
			emitSehFinallyCallsBeforeReturn(node.return_token());
			emitAndClearFullExpressionTempDestructors();

			// Emit destructor calls for all local variables before returning
			emitDestructorsForNonLocalExit(0, DestructorSkip::None);

			// Now return the temporary variable
			emitReturn(
				temp_var,
				currentFunctionReturnTypeIndex(),
				return_size,
				node.return_token(),
				ValueStorage::ContainsData);
			return;
		}

		// Original handling for ExpressionNode
		assert(expr_opt->is<ExpressionNode>());
		bool returns_nrvo_candidate = false;
		if (current_function_has_hidden_return_param_) {
			const auto* identifier = std::get_if<IdentifierNode>(&expr_opt->as<ExpressionNode>());
			if (identifier != nullptr) {
				const std::optional<ASTNode> symbol = lookupSymbol(identifier->nameHandle());
				const LocalVarId local_id = symbol.has_value() ? localVarIdFor(*symbol, identifier->nameHandle()) : LocalVarId{};
				returns_nrvo_candidate = local_id.value != 0 && nrvo_candidate_declarations_.has_value() && local_id == *nrvo_candidate_declarations_;
			}
		}

		// The expression that constructs the result gets the hidden return slot as
		// its destination. Nested receivers and arguments are lowered separately and
		// keep their own storage.
		std::optional<ResultDestination> result_destination;
		if (current_function_has_hidden_return_param_ && !currentFunctionReturnsReference()) {
			TypeSpecifierNode return_type_spec(
				current_function_return_type_index_,
				current_function_return_size_,
				node.return_token(),
				CVQualifier::None,
				ReferenceQualifier::None);
			result_destination = ResultDestination{
				ResultDestination::Kind::HiddenReturnSlot,
				LocalVarId{},
				canonicalResultTypeId(return_type_spec)};
		}

		// Fast path: reference return of '*this' can directly return the this pointer
		if (currentFunctionReturnsReference() && expr_opt->is<ExpressionNode>()) {
			const auto& ret_expr = expr_opt->as<ExpressionNode>();
			if (std::holds_alternative<UnaryOperatorNode>(ret_expr)) {
				const auto& unary = std::get<UnaryOperatorNode>(ret_expr);
				if (unary.op() == "*" && unary.get_operand().is<ExpressionNode>()) {
					const auto& operand_expr = unary.get_operand().as<ExpressionNode>();
					if (std::holds_alternative<IdentifierNode>(operand_expr)) {
						const auto& ident = std::get<IdentifierNode>(operand_expr);
						if (ident.name() == "this") {
							emitSehFinallyCallsBeforeReturn(node.return_token());
							emitAndClearFullExpressionTempDestructors();
							emitDestructorsForNonLocalExit(0, DestructorSkip::None);
							emitReturn(StringTable::getOrInternStringHandle("this"),
									   currentFunctionReturnTypeIndex(), current_function_return_size_,
									   node.return_token(), ValueStorage::ContainsAddress);
							return;
						}
					}
				}
			}
		}

		// For reference return types, use LValueAddress context to get the address instead of the value
		// This ensures "return *this" returns the address (this pointer), not the dereferenced value
		ExpressionContext return_context = currentFunctionReturnsReference()
											   ? ExpressionContext::LValueAddress
											   : ExpressionContext::Load;
		// A reference-returning function can return a user-defined conversion that
		// denotes a reference. Lower that conversion as an address-producing call
		// instead of asking the generic temporary-construction path for a value.
		ExprResult operands;
		bool reference_conversion_applied = false;
		if (currentFunctionReturnsReference() && expr_opt->is<ExpressionNode>()) {
			const auto slot = sema_.getSlot(&expr_opt->as<ExpressionNode>());
			if (slot.has_value() && slot->has_cast()) {
				const ImplicitCastInfo& cast_info = sema_.castInfoTable()[slot->cast_info_index.value - 1];
				if (cast_info.cast_kind == StandardConversionKind::UserDefined && cast_info.selected_conversion_function != nullptr) {
					const TypeSpecifierNode& conversion_return_type = cast_info.selected_conversion_function->decl_node().type_specifier_node();
					if (conversion_return_type.is_reference() || conversion_return_type.is_rvalue_reference()) {
						const TypeIndex source_type_index = sema_.typeContext().get(cast_info.source_type_id).type_index;
						const TypeInfo* const source_type_info = source_type_index.is_valid() ? tryGetTypeInfo(source_type_index) : nullptr;
						if (source_type_info == nullptr) {
							throw InternalError("Selected reference-return conversion has no source class declaration");
						}
						ExprResult source = visitExpressionNode(expr_opt->as<ExpressionNode>(), ExpressionContext::LValueAddress);
						std::optional<ExprResult> converted = emitSemaSelectedConversionOperatorCall(
							source, *source_type_info, cast_info, current_function_return_type_index_.category(), node.return_token(), ExpressionContext::LValueAddress);
						if (!converted.has_value()) {
							throw InternalError("Sema-selected conversion operator failed to lower a reference return");
						}
						operands = *converted;
						reference_conversion_applied = true;
					}
				}
			}
		}
		if (!reference_conversion_applied) {
			operands = visitExpressionNodeWithDestination(expr_opt->as<ExpressionNode>(), return_context, result_destination);
		}

		// Direct member-object-pointer returns need the same base-subobject
		// adjustment as conversion-operator tails.
		if (expr_opt->is<ExpressionNode>()) {
			const auto return_slot = sema_.getSlot(&expr_opt->as<ExpressionNode>());
			if (return_slot.has_value() && return_slot->has_cast()) {
				const ImplicitCastInfo& cast_info =
					sema_.castInfoTable()[return_slot->cast_info_index.value - 1];
				(void)tryAdjustMemberObjectPointerCast(cast_info, operands, node.return_token());
			}
		}

		// Check if this is a void return with a void expression (e.g., return void_func();)
		{
			TypeCategory expr_category = operands.category();

			// TypeCategory records the base type, so void* also has category Void.
			// Only discard the expression when both sides are truly valueless void
			// types; a void pointer return still carries its 64-bit value in RAX.
			const bool is_void_expression =
				expr_category == TypeCategory::Void && operands.pointer_depth.value == 0;
			const bool function_returns_void =
				current_function_return_type_index_.category() == TypeCategory::Void &&
				!currentFunctionReturnsPointer();
			if (is_void_expression && function_returns_void) {
				emitSehFinallyCallsBeforeReturn(node.return_token());
				emitAndClearFullExpressionTempDestructors();
				emitDestructorsForNonLocalExit(0, DestructorSkip::None);
				emitVoidReturn(node.return_token());
				return;
			}
		}

		if (isPlaceholderAutoType(current_function_return_type_index_.category())) {
			throw InternalError("Unresolved placeholder return type reached IR return lowering");
		}

		// Convert to the function's return type if necessary
		// Skip type conversion for reference returns - the expression already has the correct representation
		if (!currentFunctionReturnsReference()) {
			TypeCategory expr_type = operands.typeEnum();
			TypeCategory expr_category = operands.category();
			int expr_size = operands.size_in_bits.value;

				// Get the current function's return type
			TypeCategory return_category = current_function_return_type_index_.category();
			TypeCategory return_type = currentFunctionReturnType();
			int return_size = current_function_return_size_;
			const TypeIndex return_type_index = is_struct_type(return_category)
				? current_function_return_type_index_
				: nativeTypeIndex(return_type);
			TypeSpecifierNode return_type_spec(
				return_type_index,
				return_size,
				node.return_token(),
				CVQualifier::None,
				ReferenceQualifier::None);
			const bool use_return_slot_for_ctor = current_function_has_hidden_return_param_;
			bool return_requires_ctor_resolution = false;
			bool return_ctor_no_match = false;
			std::string_view return_ctor_target_name;
			// Check whether the semantic pass has already computed a cast annotation.
			// When present for a non-struct conversion, apply it and skip the local policy.
			// When present as UserDefined, the source is a struct with a conversion operator.
			bool sema_applied_conversion = false;
			const auto apply_member_array_to_pointer_decay = [&]() -> bool {
				const auto* source_temp = std::get_if<TempVar>(&operands.value);
				if (source_temp == nullptr || !current_struct_name_.isValid()) {
					return false;
				}
				const auto lvalue_info = getTempVarLValueInfo(*source_temp);
				if (!lvalue_info.has_value() || lvalue_info->kind != LValueInfo::Kind::Member || !lvalue_info->member_name.has_value()) {
					return false;
				}
				const auto current_struct_it = getTypesByNameMap().find(current_struct_name_);
				if (current_struct_it == getTypesByNameMap().end() || !current_struct_it->second->getStructInfo()) {
					return false;
				}
				const StructMember* member = current_struct_it->second->getStructInfo()->findMember(*lvalue_info->member_name);
				if (member == nullptr || !member->is_array) {
					return false;
				}
				TempVar address_temp = var_counter.next();
				if (std::holds_alternative<StringHandle>(lvalue_info->base)) {
					AddressOfMemberOp addr_member_op;
					addr_member_op.result = address_temp;
					addr_member_op.base_object = std::get<StringHandle>(lvalue_info->base);
					addr_member_op.member_offset = lvalue_info->offset;
					addr_member_op.member_type_index = return_type_index;
					addr_member_op.member_size_in_bits = return_size;
					ir_.addInstruction(IrInstruction(IrOpcode::AddressOfMember, std::move(addr_member_op), node.return_token()));
				} else if (std::holds_alternative<LocalVarId>(lvalue_info->base)) {
					ComputeAddressOp address_op;
					address_op.result = address_temp;
					address_op.base = std::get<LocalVarId>(lvalue_info->base);
					address_op.base_storage = lvalue_info->is_pointer_to_member ? ValueStorage::ContainsAddress : ValueStorage::ContainsData;
					address_op.total_member_offset = lvalue_info->offset;
					address_op.result_type_index = return_type_index;
					address_op.result_size_bits = SizeInBits{return_size};
					ir_.addInstruction(IrInstruction(IrOpcode::ComputeAddress, std::move(address_op), node.return_token()));
				} else {
					return false;
				}
				operands = makeExprResult(return_type_index, SizeInBits{return_size}, IrOperand{address_temp}, PointerDepth{1}, ValueStorage::ContainsData);
				return true;
			};
			if (!sema_applied_conversion && currentFunctionReturnsPointer() && apply_member_array_to_pointer_decay()) {
				sema_applied_conversion = true;
			}
			if (auto materialized = tryMaterializeSemaSelectedConvertingConstructor(
					operands, *expr_opt, return_type_spec, node.return_token(), use_return_slot_for_ctor)) {
				operands = *materialized;
				expr_type = operands.typeEnum();
				expr_category = operands.category();
				expr_size = operands.size_in_bits.value;
				sema_applied_conversion = true;
			}
			if (!sema_applied_conversion &&
				is_struct_type(return_category) &&
				!currentFunctionReturnsPointer() &&
				return_type_spec.type_index().is_valid() &&
				(!is_struct_type(expr_category) || operands.type_index != return_type_spec.type_index())) {
				if (const TypeInfo* target_type_info = tryGetTypeInfo(return_type_spec.type_index())) {
					if (const StructTypeInfo* target_struct_info = target_type_info->getStructInfo()) {
						return_requires_ctor_resolution = true;
						return_ctor_target_name = StringTable::getStringView(target_type_info->name());
						auto tryMaterializeReturnCtor = [&](const ConstructorDeclarationNode* ctor) {
							if (!ctor) {
								return false;
							}
							if (auto materialized = materializeSelectedConvertingConstructor(
									operands, *expr_opt, return_type_spec, *ctor,
									node.return_token(), use_return_slot_for_ctor, std::nullopt)) {
								operands = *materialized;
								expr_type = operands.typeEnum();
								expr_category = operands.category();
								expr_size = operands.size_in_bits.value;
								sema_applied_conversion = true;
								return true;
							}
							return false;
						};
						if (auto arg_type_opt = buildCodegenOverloadResolutionArgType(*expr_opt)) {
							std::vector<TypeSpecifierNode> arg_types;
							arg_types.push_back(*arg_type_opt);
							auto resolution = resolve_constructor_overload(*target_struct_info, arg_types, true);
							if (resolution.is_ambiguous) {
								// Sema owns ambiguous return-construction
								// (AmbiguousConstructorCall); codegen must not re-decide it.
								throw InternalError(std::string(StringBuilder()
									.append("Sema must reject ambiguous return construction of '")
									.append(return_ctor_target_name)
									.append("'")
									.commit()));
							}
							if (resolution.has_match && resolution.selected_overload) {
								tryMaterializeReturnCtor(resolution.selected_overload);
							} else if (!is_struct_type(expr_category)) {
								return_ctor_no_match = true;
							}
						} else if (!is_struct_type(expr_category)) {
							return_ctor_no_match = true;
						}
					}
				}
			}
			const bool returns_member_object_pointer = (current_function_node_ != nullptr && current_function_node_->decl_node()
				.type_specifier_node().is_member_object_pointer_type()) || return_category == TypeCategory::MemberObjectPointer;
			if (!sema_applied_conversion &&
				currentFunctionReturnsPointer() &&
				AstToIr::isNullPointerConstantExpr(operands, *expr_opt)) {
				const unsigned long long null_representation = returns_member_object_pointer ? kNullMemberObjectPointerRepresentation : 0ULL;
				operands = makeExprResult(return_type_index, SizeInBits{return_size}, IrOperand{null_representation}, PointerDepth{1}, ValueStorage::ContainsData);
				if (returns_member_object_pointer) {
					operands.ir_type = IrType::MemberObjectPointer;
				}
				expr_type = return_type;
				expr_category = return_category;
				expr_size = return_size;
				sema_applied_conversion = true;
			}
			if (expr_opt->is<ExpressionNode>()) {
				const void* key = static_cast<const void*>(&expr_opt->as<ExpressionNode>());
				auto slot = sema_.getSlot(key);
				if (!sema_applied_conversion && slot.has_value() && slot->has_cast()) {
					const ImplicitCastInfo& cast_info =
						sema_.castInfoTable()[slot->cast_info_index.value - 1];
					const TypeCategory annotated_source_type = sema_.typeContext().get(cast_info.source_type_id).category();
					const TypeCategory to_type = sema_.typeContext().get(cast_info.target_type_id).category();
					if (cast_info.cast_kind == StandardConversionKind::BooleanConversion) {
						// [conv.bool]: the cast kind is authoritative, so a
						// struct-pointer return source (Struct category, like a
						// struct object) is zero-tested rather than passed to
						// the struct-without-conversion-operator fallback.
						operands = generateTypeConversion(
							operands,
							annotated_source_type,
							to_type,
							cast_info.cast_kind,
							node.return_token());
						sema_applied_conversion = true;
					} else if (cast_info.cast_kind == StandardConversionKind::UserDefined &&
						annotated_source_type == TypeCategory::Struct) {
						if (cast_info.selected_conversion_function == nullptr)
							throw InternalError("Sema must select the conversion operator for a return conversion");
						const TypeIndex source_type_index = sema_.typeContext().get(cast_info.source_type_id).type_index;
						const TypeInfo* const source_type_info = tryGetTypeInfo(source_type_index);
						if (source_type_info == nullptr)
							throw InternalError("Selected return conversion has no source class declaration");
						if (auto result = emitSemaSelectedConversionOperatorCall(
								operands, *source_type_info, cast_info, return_category, node.return_token(), ExpressionContext::Load)) {
							operands = *result;
							sema_applied_conversion = true;
						} else {
							throw InternalError("Sema-selected conversion operator failed to lower a return conversion");
						}
					} else if (cast_info.cast_kind == StandardConversionKind::DerivedToBase &&
						annotated_source_type == TypeCategory::Struct &&
						to_type == TypeCategory::Struct &&
						!sema_.typeContext().get(cast_info.source_type_id).pointer_levels.empty() &&
						!sema_.typeContext().get(cast_info.target_type_id).pointer_levels.empty()) {
						const TypeIndex source_type_index =
							sema_.typeContext().get(cast_info.source_type_id).type_index;
						const TypeIndex target_type_index =
							sema_.typeContext().get(cast_info.target_type_id).type_index;
						const size_t target_pointer_depth =
							sema_.typeContext().get(cast_info.target_type_id).pointer_levels.size();
						operands = adjustDerivedToBasePointer(
							std::move(operands),
							source_type_index,
							target_type_index,
							PointerDepth{static_cast<int>(target_pointer_depth)},
							node.return_token());
						sema_applied_conversion = true;
					} else if (cast_info.cast_kind == StandardConversionKind::ArrayToPointer) {
						if (apply_member_array_to_pointer_decay()) {
							sema_applied_conversion = true;
						}
					} else if (!is_struct_type(annotated_source_type) &&
							   !is_struct_type(to_type) &&
							   cast_info.cast_kind != StandardConversionKind::ArrayToPointer) {
							// NOTE: ArrayToPointer is excluded from generateTypeConversion because that
							//   function converts between scalar types (e.g. int->long), whereas
							//   array-to-pointer decay in a return expression requires emitting an
							//   AddressOf IR node to materialise the base pointer from a stack-allocated
							//   array object.  Calling generateTypeConversion on an array operand would
							//   instead integer-widen or reinterpret the value, producing garbage.
							//   Such returns are handled by the address-materialisation path below.
						TypeCategory from_type = annotated_source_type;
							// Sema may annotate as Type::Enum while codegen resolves enum
							// constants to their underlying type; use actual runtime type.
						if (from_type == TypeCategory::Enum && from_type != operands.typeEnum())
							from_type = operands.typeEnum();
						// [conv.func]: function-to-pointer decay yields a pointer-sized
						// value. The annotated target descriptor's category can be the
						// ordered spine's base (`int (*f())(int)` has a base of `int`), so
						// keep the function pointer representation instead of narrowing it
						// to that base category.
						if (cast_info.cast_kind != StandardConversionKind::FunctionToPointer) {
							operands = generateTypeConversion(operands, from_type, to_type, node.return_token());
						}
						sema_applied_conversion = true;
					}
				}
			}

			// For reference returns we already evaluated the expression in LValueAddress
			// context, so the operand now represents the address-producing glvalue.
			// Do not run ordinary value conversion against the ABI-sized return slot.
			/*
			Identity return for logically-same struct types. Template nested returns can
			carry different TypeIndex slots (pattern alias vs instantiated type), but no
			conversion is needed when semantic identity matches.
			*/
			if (!sema_applied_conversion &&
				is_struct_type(expr_category) &&
				is_struct_type(return_category) &&
				operands.type_index.is_valid() &&
				current_function_return_type_index_.is_valid() &&
				(operands.type_index == current_function_return_type_index_ ||
				 sema_.isLogicallySameStructType(operands.type_index, current_function_return_type_index_))) {
				operands.type_index = current_function_return_type_index_;
				expr_type = return_type;
				expr_category = return_category;
				expr_size = return_size;
			}
			if (!sema_applied_conversion) {
				std::optional<ExprResult> decayed;
				if (current_function_node_ != nullptr && !current_lambda_context_.isActive()) {
					const TypeSpecifierNode& declared_return_type = current_function_node_->decl_node().type_specifier_node();
					decayed = tryDecayLambdaClosureToFunctionPointer(operands, declared_return_type, node.return_token());
				} else {
					decayed = tryDecayLambdaClosureToFunctionPointer(operands, return_type, node.return_token());
				}
				if (decayed.has_value()) {
					operands = *decayed;
					expr_type = operands.typeEnum();
					expr_category = operands.category();
					expr_size = operands.size_in_bits.value;
					sema_applied_conversion = true;
				}
			}
			if (!sema_applied_conversion && (expr_type != return_type || expr_size != return_size)) {
				auto tryApplyResolvedAliasReturnConversion = [&](TypeIndex source_type_index) {
					if (!source_type_index.is_valid()) {
						return false;
					}
					const CanonicalTypeAlias resolved = canonicalize_type_alias(source_type_index);
					const TypeCategory resolved_cat = resolved.typeEnum();
					if (resolved_cat == TypeCategory::Invalid || is_struct_type(resolved_cat)) {
						return false;
					}
					operands = generateTypeConversion(operands, resolved_cat, return_type, node.return_token());
					sema_applied_conversion = true;
					return true;
				};
				if (is_struct_type(expr_category)) {
					if (!tryApplyResolvedAliasReturnConversion(operands.type_index)) {
						if (operands.type_index.is_valid()) {
							throw InternalError("Sema must annotate a class return conversion before code generation");
						}
						// Uninstantiated lambda template parameters retain an invalid TypeIndex today.
						// Their return operand already has the ABI representation; preserve that path.
						operands = generateTypeConversion(operands, expr_type, return_type, node.return_token());
						sema_applied_conversion = true;
					}
				} else {
					if (return_requires_ctor_resolution && return_ctor_no_match) {
						const std::string message = std::string(StringBuilder()
							.append("No matching constructor for '")
							.append(return_ctor_target_name)
							.append("'")
							.commit());
						throw makeStructuredCompileError(
							context_->diagnostics(),
							DiagnosticId::NoMatchingConstructor,
							DiagnosticSeverity::Error,
							SourceLocation::fromToken(node.return_token()),
							message,
							{});
					}
					auto isFloatingBuiltinReturnExpr = [&]() {
						if (!expr_opt.has_value() || !expr_opt->is<CallExprNode>()) {
							return false;
						}
						const FunctionDeclarationNode* func_decl =
							expr_opt->as<CallExprNode>().callee().function_declaration_or_null();
						if (!func_decl) {
							return false;
						}
						const std::string_view callee_name =
							func_decl->decl_node().identifier_token().value();
						return callee_name.starts_with("__builtin_"sv);
					};
					// sema should annotate standard arithmetic return conversions.
					// Same-type size mismatches are not type conversions.
					if (sema_normalized_current_function_ && expr_type != return_type &&
						is_standard_arithmetic_type(expr_type) && is_standard_arithmetic_type(return_type)) {
						if (isFloatingBuiltinReturnExpr()) {
							operands = generateTypeConversion(operands, expr_type, return_type, node.return_token());
							goto return_conversion_done;
						}
						throw InternalError(
							std::string("sema missed return conversion (") +
							std::string(getTypeName(expr_type)) + " -> " +
							std::string(getTypeName(return_type)) + ")");
					}
					// Fallback for non-arithmetic types (enum, user_defined, etc.)
					operands = generateTypeConversion(operands, expr_type, return_type, node.return_token());
				}
			}
		}
return_conversion_done:

		// A reference return must carry the address of the selected subobject.
		// Member access in LValueAddress context can intentionally remain metadata-only;
		// materialize that metadata through the shared address-expression path before
		// emitting the return. This covers named objects and address-holding temporary
		// bases such as static_cast<T&>(object) without inferring pointer storage here.
		if (currentFunctionReturnsReference() &&
			std::holds_alternative<TempVar>(operands.value)) {
			const TempVar member_temp = std::get<TempVar>(operands.value);
			const std::optional<LValueInfo> member_lvalue =
				getTempVarLValueInfo(member_temp);
			if (member_lvalue.has_value() &&
				member_lvalue->kind == LValueInfo::Kind::Member) {
				operands = materializeAddressResult(
					expr_opt->as<ExpressionNode>(),
					std::move(operands),
					node.return_token());
			}
		}

		// Materialize remaining indexed lvalue forms that carry enough source metadata.
		if (currentFunctionReturnsReference() &&
			std::holds_alternative<TempVar>(operands.value)) {
			TempVar return_temp = std::get<TempVar>(operands.value);
			auto lv_info_opt = getTempVarLValueInfo(return_temp);
			if (lv_info_opt.has_value()) {
				const LValueInfo& lv_info = *lv_info_opt;
				if (lv_info.kind == LValueInfo::Kind::ArrayElement &&
						   lv_info.array_index.has_value()) {
					// Materialize an ArrayElementAddress instruction for returning a reference
					// to an array element (e.g., return values[index]).
					// This converts the metadata-only representation into an explicit IR instruction
					// that the code generator can handle directly.
					auto getReferencedReturnSizeBits = [&]() {
						if (needs_type_index(current_function_return_type_index_.category())) {
							if (const TypeInfo* type_info = tryGetTypeInfo(current_function_return_type_index_)) {
								if (type_info->hasStoredSize()) {
									return type_info->sizeInBits().value;
								}
							}
						}
						int fallback_bits = get_type_size_bits(resolve_type_alias(current_function_return_type_index_));
						return fallback_bits > 0 ? fallback_bits : current_function_return_size_;
					};
					auto getArrayIndexTypedValue = [&](const IrValue& index_value) {
						TypedValue typed_index;
						if (const auto* temp_index = std::get_if<TempVar>(&index_value)) {
							const TempVarMetadata index_meta = getTempVarMetadata(*temp_index);
							TypeCategory index_category = index_meta.valueType();
							if (index_category == TypeCategory::Invalid) {
								index_category = TypeCategory::LongLong;
							}
							typed_index.type_index = index_meta.value_type_index.category() != TypeCategory::Invalid
													 ? index_meta.value_type_index
													 : nativeTypeIndex(index_category);
							typed_index.ir_type = index_meta.ir_type;
							typed_index.size_in_bits = index_meta.value_size_bits.value > 0
													 ? index_meta.value_size_bits
													 : SizeInBits{64};
							typed_index.is_signed = isSignedType(index_category);
						} else if (std::holds_alternative<unsigned long long>(index_value)) {
							typed_index.setType(TypeCategory::UnsignedLongLong);
							typed_index.ir_type = IrType::Integer;
							typed_index.size_in_bits = SizeInBits{64};
						} else {
							typed_index.setType(TypeCategory::LongLong);
							typed_index.ir_type = IrType::Integer;
							typed_index.size_in_bits = SizeInBits{64};
						}
						typed_index.value = index_value;
						return typed_index;
					};
					ArrayElementAddressOp elem_addr;
					TempVar address_temp = var_counter.next();
					elem_addr.result = address_temp;
					elem_addr.element_type_index = current_function_return_type_index_;
					elem_addr.element_size_in_bits = getReferencedReturnSizeBits();

					// When the base is a StringHandle like "this.values", the code generator's
					// handleArrayElementAddress can't handle qualified names. Emit an AddressOfMember
					// first to compute the base pointer, then use the TempVar result.
					bool base_holds_address = lv_info.base_holds_address;
					if (std::holds_alternative<StringHandle>(lv_info.base)) {
						StringHandle base_sh = std::get<StringHandle>(lv_info.base);
						std::string_view base_sv = StringTable::getStringView(base_sh);
						size_t dot_pos = base_sv.find('.');
						if (dot_pos != std::string_view::npos) {
							// Qualified name like "this.values" - emit AddressOfMember to resolve
							StringHandle obj_name = StringTable::getOrInternStringHandle(base_sv.substr(0, dot_pos));
							TempVar base_addr_temp = var_counter.next();
							AddressOfMemberOp addr_op;
							addr_op.result = base_addr_temp;
							addr_op.base_object = obj_name;
							addr_op.member_offset = lv_info.offset;
							addr_op.member_type_index = current_function_return_type_index_;
							addr_op.member_size_in_bits = elem_addr.element_size_in_bits;
							ir_.addInstruction(IrInstruction(IrOpcode::AddressOfMember, std::move(addr_op), node.return_token()));
							elem_addr.array = base_addr_temp;
							base_holds_address = true;
						} else {
							elem_addr.array = base_sh;
						}
					} else if (const auto* local_id = std::get_if<LocalVarId>(&lv_info.base)) {
						const DeclarationNode* base_decl = localDeclarationFor(*local_id);
						const bool is_direct_array = base_decl &&
							(base_decl->is_array_object() || base_decl->type_specifier_node().is_array());
						if (is_direct_array) {
							elem_addr.array = *local_id;
						} else {
							TempVar base_addr_temp = var_counter.next();
							ComputeAddressOp addr_op;
							addr_op.result = base_addr_temp;
							addr_op.base = *local_id;
							addr_op.base_storage = base_holds_address ? ValueStorage::ContainsAddress : ValueStorage::ContainsData;
							addr_op.total_member_offset = lv_info.offset;
							addr_op.result_type_index = current_function_return_type_index_;
							addr_op.result_size_bits = SizeInBits{elem_addr.element_size_in_bits};
							ir_.addInstruction(IrInstruction(IrOpcode::ComputeAddress, std::move(addr_op), node.return_token()));
							elem_addr.array = base_addr_temp;
							base_holds_address = true;
						}
					} else {
						// TempVar base (e.g., from AddressOfMember/emitArrayMemberDecay)
						// holds a computed pointer, so the code generator must load it first.
						elem_addr.array = std::get<TempVar>(lv_info.base);
						base_holds_address = true;
					}
					elem_addr.base_holds_address = base_holds_address;

					// Convert IrValue index to TypedValue
					const IrValue& idx_val = *lv_info.array_index;
					elem_addr.index = getArrayIndexTypedValue(idx_val);
					ir_.addInstruction(IrInstruction(IrOpcode::ArrayElementAddress, std::move(elem_addr), node.return_token()));
					TempVarMetadata address_meta = TempVarMetadata::makeReference(currentFunctionReturnTypeIndex(), SizeInBits{current_function_return_size_}, ValueCategory::LValue);
					address_meta.lvalue_info = LValueInfo(LValueInfo::Kind::Indirect, address_temp, 0);
					setTempVarMetadata(address_temp, std::move(address_meta));
					operands.value = address_temp;
				} else if (lv_info.kind == LValueInfo::Kind::Global && std::holds_alternative<StringHandle>(lv_info.base)) {
					const ExpressionNode& return_expression = expr_opt->as<ExpressionNode>();
					const auto addressability = std::holds_alternative<QualifiedIdentifierNode>(return_expression)
						? sema_.expressionAddressability(std::get_if<QualifiedIdentifierNode>(&return_expression)) : sema_.expressionAddressability(ASTNode(&return_expression));
					if (!addressability.has_value() || addressability->kind == SemanticAddressability::Kind::None) {
						throw InternalError("Named-storage reference return has no published addressability");
					}
					StringHandle storage_name = addressability->storage_name;
					if (!storage_name.isValid()) {
						// Unqualified globals and statics publish the kind but leave the
						// designator to the binding authority used by ordinary lowering.
						if (const auto* identifier = std::get_if<IdentifierNode>(&return_expression)) {
							storage_name = resolveGlobalOrStaticBinding(*identifier).store_name;
						}
						if (!storage_name.isValid()) {
							throw InternalError("Published reference-return storage has no lowering designator");
						}
					}
					TempVar address_temp = emitAddressOf(currentFunctionReturnType(), current_function_return_size_, IrValue(storage_name), node.return_token());
					setTempVarMetadata(address_temp, TempVarMetadata::makeAddressOnly(
						currentFunctionReturnTypeIndex(), SizeInBits{current_function_return_size_}, ValueCategory::LValue));
					operands.value = address_temp;
				}
			}
		}

		// If the return expression constructed the result directly in the hidden
		// return slot, a later destructor or finally action that throws must destroy
		// that completed result during unwinding. The caller has not finished its
		// initialization yet, so the callee owns this cleanup.
		if (const auto* result_temp = std::get_if<TempVar>(&operands.value); result_temp != nullptr &&
			isTempVarConstructedInReturnSlot(*result_temp)) {
			registerHiddenReturnSlotCleanup(node.return_token());
		}

		// Call any enclosing __finally funclets before returning
		emitSehFinallyCallsBeforeReturn(node.return_token());
		emitAndClearFullExpressionTempDestructors();

		// Emit destructor calls for all local variables before returning.
		// The return value expression has already been evaluated above, so destroying
		// locals here is correct: the return value is computed first, then locals are destroyed.
		// Only the edge that transfers the NRVO object itself may suppress its destructor.
		emitDestructorsForNonLocalExit(0, returns_nrvo_candidate ? DestructorSkip::OnSuccessfulReturn : DestructorSkip::None);

		// Extract IrValue from operands.value
		IrValue return_value = toIrValue(operands.value);
		if (const auto* return_temp = std::get_if<TempVar>(&return_value)) {
			// C++17 mandatory copy elision: Check if this is a prvalue (e.g., constructor call result)
			// being returned - prvalues used to initialize objects of the same type must have copies elided
			if (isTempVarRVOEligible(*return_temp)) {
				FLASH_LOG_FORMAT(Codegen, Debug,
								 "RVO opportunity detected: returning prvalue {} (constructor call result)",
								 return_temp->var_number);
			}

			// Mark the temp as a return value for potential NRVO analysis
			markTempVarAsReturnValue(*return_temp);
		}
		bool returns_rvo_candidate = false;
		if (const auto* return_temp = std::get_if<TempVar>(&return_value); return_temp != nullptr) {
			returns_rvo_candidate = isTempVarConstructedInReturnSlot(*return_temp);
		}
		// Use the function's return type, not the expression type
		emit_return_slot_return_ = returns_nrvo_candidate || returns_rvo_candidate;
		emitReturn(return_value, currentFunctionReturnTypeIndex(), current_function_return_size_,
				   node.return_token(), operands.storage);
	} else {
		// Call any enclosing __finally funclets before returning
		emitSehFinallyCallsBeforeReturn(node.return_token());
		emitAndClearFullExpressionTempDestructors();
		// Emit destructor calls for all local variables before returning
		emitDestructorsForNonLocalExit(0, DestructorSkip::None);
		emitVoidReturn(node.return_token());
	}
}
