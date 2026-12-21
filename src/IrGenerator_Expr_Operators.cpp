#include <limits>

#include "Parser.h"
#include "IrGenerator.h"
#include "SemanticAnalysis.h"
#include "TypeSizeQuery.h"
#include "CanonicalShapeTelemetry.h"

namespace {
[[noreturn]] void throwFloatingPointModuloDiagnostic(
	CompileContext& context,
	const Token& token,
	bool compound_assignment) {
	throw makeStructuredCompileError(
		context.diagnostics(),
		DiagnosticId::FloatingPointModuloOperator,
		DiagnosticSeverity::Error,
		SourceLocation::fromToken(token),
		compound_assignment
			? "Operator %= is not defined for floating-point operands (C++20 [expr.mul]/4)"
			: "Operator % is not defined for floating-point operands (C++20 [expr.mul]/4)",
		{});
}

bool isBitwiseCompoundAssignment(std::string_view op) {
	return op == "&=" || op == "|=" || op == "^=";
}

bool isBitwiseOperator(std::string_view op) {
	return op == "&" || op == "|" || op == "^" || isBitwiseCompoundAssignment(op);
}

[[noreturn]] void throwFloatingPointBitwiseCompoundDiagnostic(
	CompileContext& context,
	const Token& token) {
	throw makeStructuredCompileError(
		context.diagnostics(),
		DiagnosticId::FloatingPointBitwiseCompoundAssignment,
		DiagnosticSeverity::Error,
		SourceLocation::fromToken(token),
		"Bitwise compound assignment is not defined for floating-point operands (C++20 [expr.bit.and]/1)",
		{});
}

[[noreturn]] void throwFloatingPointBitwiseDiagnostic(
	CompileContext& context,
	const Token& token,
	std::string_view op) {
	std::string message = std::string(StringBuilder()
		.append("Operator "sv)
		.append(op)
		.append(" is not defined for floating-point operands (C++20 [expr.bit.and]/1)"sv)
		.commit());
	throw makeStructuredCompileError(
		context.diagnostics(),
		DiagnosticId::FloatingPointBitwiseOperator,
		DiagnosticSeverity::Error,
		SourceLocation::fromToken(token),
		message,
		{});
}

[[noreturn]] void throwFloatingPointShiftDiagnostic(
	CompileContext& context,
	const Token& token,
	std::string_view op) {
	std::string message = std::string(StringBuilder()
		.append("Operator "sv)
		.append(op)
		.append(" is not defined for floating-point operands (C++20 [expr.shift]/1)"sv)
		.commit());
	throw makeStructuredCompileError(
		context.diagnostics(),
		DiagnosticId::FloatingPointShiftOperator,
		DiagnosticSeverity::Error,
		SourceLocation::fromToken(token),
		message,
		{});
}

[[noreturn]] void throwAmbiguousOperatorOverloadDiagnostic(
	CompileContext& context,
	const Token& token,
	std::string_view op) {
	std::string message = std::string(StringBuilder()
		.append("Ambiguous overload for operator"sv)
		.append(op)
		.commit());
	throw makeStructuredCompileError(
		context.diagnostics(),
		DiagnosticId::AmbiguousOperatorOverload,
		DiagnosticSeverity::Error,
		SourceLocation::fromToken(token),
		message,
		{});
}

[[noreturn]] void throwOperatorOverloadNotFoundDiagnostic(
	CompileContext& context,
	const Token& token,
	std::string_view op) {
	std::string message = std::string(StringBuilder()
		.append("Operator")
		.append(op)
		.append(" not defined for operand types")
		.commit());
	throw makeStructuredCompileError(
		context.diagnostics(),
		DiagnosticId::OperatorOverloadNotFound,
		DiagnosticSeverity::Error,
		SourceLocation::fromToken(token),
		message,
		{});
}

[[noreturn]] void throwDeletedOperatorFunctionDiagnostic(
	CompileContext& context,
	const Token& token,
	std::string_view op) {
	std::string message = std::string(StringBuilder()
		.append("Call to deleted function 'operator")
		.append(op)
		.append("'")
		.commit());
	throw makeStructuredCompileError(
		context.diagnostics(),
		DiagnosticId::DeletedOperatorFunction,
		DiagnosticSeverity::Error,
		SourceLocation::fromToken(token),
		message,
		{});
}

[[noreturn]] void throwDeletedSameTypeAssignmentCompileError(
	CompileContext& context,
	const StructTypeInfo& struct_info,
	bool prefer_move,
	const Token& token) {
	const char* assignment_kind = prefer_move ? "move" : "copy";
	std::string_view error_msg = StringBuilder()
									 .append("Call to deleted ")
									 .append(assignment_kind)
									 .append(" assignment operator of '")
									 .append(StringTable::getStringView(struct_info.name))
									 .append("'")
									 .commit();
	throw makeStructuredCompileError(
		context.diagnostics(),
		prefer_move ? DiagnosticId::DeletedMoveAssignment : DiagnosticId::DeletedCopyAssignment,
		DiagnosticSeverity::Error,
		SourceLocation::fromToken(token),
		error_msg,
		{});
}

void diagnoseDeletedSameTypeAssignmentUsage(
	CompileContext& context,
	const StructTypeInfo& struct_info,
	bool prefer_move,
	const Token& token) {
	if (prefer_move) {
		if (struct_info.isMoveAssignmentDeleted()) {
			throwDeletedSameTypeAssignmentCompileError(context, struct_info, true, token);
		}
		if (struct_info.findMoveAssignmentOperator(true)) {
			return;
		}
	}

	if (struct_info.isCopyAssignmentDeleted()) {
		throwDeletedSameTypeAssignmentCompileError(context, struct_info, false, token);
	}
}

bool shouldPreferMoveAssignment(const ExprResult& rhs_expr_result) {
	if (const auto* temp_var = std::get_if<TempVar>(&rhs_expr_result.value)) {
		return getTempVarMetadata(*temp_var).category != ValueCategory::LValue;
	}
	return false;
}

bool resultHoldsAddressOnlyValue(const ExprResult& result) {
	if (const auto* temp_var = std::get_if<TempVar>(&result.value)) {
		return getTempVarMetadata(*temp_var).holds_address_only;
	}
	return false;
}

bool matchesPatternQualifiedName(StringHandle instantiated_name, StringHandle pattern_name) {
	if (!instantiated_name.isValid() || !pattern_name.isValid()) {
		return false;
	}

	std::string_view instantiated = StringTable::getStringView(instantiated_name);
	std::string_view pattern = StringTable::getStringView(pattern_name);
	if (instantiated.find('$') == std::string_view::npos) {
		return false;
	}

	while (true) {
		size_t instantiated_sep = instantiated.find("::");
		size_t pattern_sep = pattern.find("::");
		std::string_view instantiated_segment = instantiated.substr(0, instantiated_sep);
		std::string_view pattern_segment = pattern.substr(0, pattern_sep);
		size_t dollar_pos = instantiated_segment.find('$');
		if (dollar_pos != std::string_view::npos) {
			instantiated_segment = instantiated_segment.substr(0, dollar_pos);
		}
		if (instantiated_segment != pattern_segment) {
			return false;
		}

		if (instantiated_sep == std::string_view::npos || pattern_sep == std::string_view::npos) {
			return instantiated_sep == pattern_sep;
		}

		instantiated.remove_prefix(instantiated_sep + 2);
		pattern.remove_prefix(pattern_sep + 2);
	}
}

std::optional<bool> getSameTypeAssignmentKind(const StructTypeInfo& struct_info, const FunctionDeclarationNode& func_decl) {
	if (func_decl.parameter_nodes().empty() || !func_decl.parameter_nodes()[0].is<DeclarationNode>()) {
		return std::nullopt;
	}

	const auto& param_type = func_decl.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
	if (param_type.category() != TypeCategory::Struct || !struct_info.isOwnTypeIndex(param_type.type_index())) {
		return std::nullopt;
	}

	if (param_type.is_rvalue_reference()) {
		return true;
	}
	if (param_type.is_lvalue_reference()) {
		return false;
	}
	return std::nullopt;
}
} // namespace

ExprResult AstToIr::materializeAddressResultForValueContext(
	const ExprResult& result,
	TypeIndex target_type_index,
	TypeCategory target_category,
	SizeInBits target_size,
	PointerDepth target_pointer_depth,
	ReferenceQualifier target_reference_qualifier,
	const Token& token) {
	if (result.storage != ValueStorage::ContainsAddress ||
		resultHoldsAddressOnlyValue(result) ||
		target_reference_qualifier != ReferenceQualifier::None ||
		target_category == TypeCategory::Struct) {
		return result;
	}

	const int loaded_size = target_pointer_depth.value > 0
		? 64
		: target_size.value;
	TempVar loaded_value = emitDereference(
		target_category,
		loaded_size,
		target_pointer_depth.value + 1,
		toIrValue(result.value),
		token);
	TypeIndex materialized_type_index = target_type_index.is_valid()
		? target_type_index.withCategory(target_category)
		: TypeIndex{0, target_category};
	return makeExprResult(
		materialized_type_index,
		SizeInBits{loaded_size},
		IrOperand{loaded_value},
		target_pointer_depth,
		ValueStorage::ContainsData);
}

AstToIr::GlobalStaticBindingInfo AstToIr::resolveGlobalOrStaticBinding(const IdentifierNode& identifier) {
	GlobalStaticBindingInfo info;
	StringHandle identifier_handle = identifier.nameHandle();
	if (!identifier_handle.isValid()) {
		identifier_handle = StringTable::getOrInternStringHandle(identifier.name());
	}

	auto tryPopulateTypeFromDeclaration = [&](const ASTNode& symbol) {
		const DeclarationNode* decl_ptr = nullptr;
		if (symbol.is<VariableDeclarationNode>()) {
			decl_ptr = &symbol.as<VariableDeclarationNode>().declaration();
		} else if (symbol.is<DeclarationNode>()) {
			decl_ptr = &symbol.as<DeclarationNode>();
		}

		if (!decl_ptr) {
			return;
		}

		const auto& ts = decl_ptr->type_specifier_node();
		info.type_index = nativeTypeIndex(ts.type());
		info.is_reference = ts.is_reference() || ts.is_rvalue_reference();
		// C++20 [dcl.ptr]/1, [expr.sizeof]: a pointer or reference object
		// occupies the pointer width regardless of its pointee, so stores
		// through the binding must not truncate to the element width. A
		// non-projectable ordered pointer has no flat pointer depth, so use the
		// runtime depth.
		const bool ts_is_pointer_like =
			ts.runtime_pointer_depth() > 0 ||
			ts.is_reference() ||
			ts.is_rvalue_reference() ||
			ts.has_function_signature();
		info.is_pointer_like = ts_is_pointer_like;
		info.size_in_bits = SizeInBits{ts_is_pointer_like
										   ? POINTER_SIZE_BITS
										   : static_cast<int>(ts.size_in_bits())};
	};

	switch (identifier.binding()) {
	case IdentifierBinding::Global: {
		auto mangle_it = global_variable_names_.find(identifier_handle);
		info.store_name = (mangle_it != global_variable_names_.end()) ? mangle_it->second : identifier_handle;
		info.is_global_or_static = info.store_name.isValid();

		if (global_symbol_table_) {
			const auto symbol = global_symbol_table_->lookup(identifier.name());
			if (symbol.has_value()) {
				tryPopulateTypeFromDeclaration(*symbol);
			}
		}
		return info;
	}
	case IdentifierBinding::StaticLocal: {
		auto it = static_local_names_.find(identifier_handle);
		if (it == static_local_names_.end()) {
			return info;
		}

		info.is_global_or_static = true;
		info.store_name = it->second.mangled_name;
		info.type_index = nativeTypeIndex(it->second.type());
		info.size_in_bits = it->second.size_in_bits;
		return info;
	}
	case IdentifierBinding::StaticMember: {
		info.store_name = identifier.resolved_name();
		info.is_global_or_static = info.store_name.isValid();
		if (!info.store_name.isValid()) {
			return info;
		}

		const auto findStaticMemberInStruct = [&](StringHandle struct_name) -> std::pair<const StructStaticMember*, const StructTypeInfo*> {
			if (!struct_name.isValid()) {
				return {nullptr, nullptr};
			}
			auto struct_it = getTypesByNameMap().find(struct_name);
			if (struct_it == getTypesByNameMap().end() || !struct_it->second || !struct_it->second->getStructInfo()) {
				return {nullptr, nullptr};
			}
			return struct_it->second->getStructInfo()->findStaticMemberRecursive(identifier_handle);
		};

		const std::string_view resolved_name = info.store_name.view();
		const size_t last_scope_pos = resolved_name.rfind("::");
		const StringHandle owner_name = (last_scope_pos == std::string_view::npos)
											? StringHandle{}
											: StringTable::getOrInternStringHandle(resolved_name.substr(0, last_scope_pos));
		auto static_member_match = findStaticMemberInStruct(owner_name);
		const StructStaticMember* static_member = static_member_match.first;
		const StructTypeInfo* static_member_owner = static_member_match.second;
		const bool owner_matches_current_pattern =
			current_struct_name_.isValid() && current_struct_name_ != owner_name &&
			matchesPatternQualifiedName(current_struct_name_, owner_name);
		if (owner_matches_current_pattern) {
#ifndef NDEBUG
			const TypeInfo* current_struct_type = nullptr;
			auto current_struct_it = getTypesByNameMap().find(current_struct_name_);
			if (current_struct_it != getTypesByNameMap().end()) {
				current_struct_type = current_struct_it->second;
			}
			assert(current_struct_type && hasInstantiationBindings(current_struct_type) &&
				   "Template-instantiated current struct missing InstantiationContext for static member resolution");
#endif
			if (const auto current_match = findStaticMemberInStruct(current_struct_name_); current_match.first != nullptr) {
				static_member = current_match.first;
				static_member_owner = current_match.second;
			}
		}
		// When a static member reference was resolved during template parsing against
		// the pattern struct (e.g., "Outer::Inner::payload"), but we're generating
		// code for the instantiated struct (e.g., "Outer$hash::Inner"), the canonical
		// owner supplies the same instantiated identity; retain the old spelling only
		// as the fallback for unpublishable shapes.
		if (static_member && owner_matches_current_pattern) {
			std::string_view member_name_part = resolved_name.substr(last_scope_pos + 2);
			StringBuilder sb;
			info.store_name = StringTable::getOrInternStringHandle(
				sb.append(current_struct_name_).append("::"sv).append(member_name_part).commit());
		}
		if (static_member && static_member_owner != nullptr) {
			const NameMangling::MangledName canonical_static_name =
				NameMangling::tryGenerateCanonicalDataMemberSymbolName(*static_member_owner, *static_member);
			if (!canonical_static_name.empty()) {
				info.store_name = static_cast<StringHandle>(canonical_static_name);
			}
		}
		if (static_member) {
			info.type_index = nativeTypeIndex(static_member->memberType());
			info.size_in_bits = SizeInBits{static_cast<int>(static_member->size * 8)};
			info.is_reference = static_member->is_reference();
			// A non-projectable ordered pointer member is pointer-sized; the flat
			// member size only reflects the base type.
			if (std::optional<TypeSpecifierNode> ordered_type =
					orderedTypeFromStaticMemberDeclaration(*static_member);
				ordered_type.has_value() &&
				ordered_type->runtime_pointer_depth() > 0) {
				info.is_pointer_like = true;
				info.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
			}
		}
		return info;
	}
	default:
		break;
	}

	if (identifier.binding() != IdentifierBinding::Unresolved) {
		return info;
	}

	auto static_local_it = static_local_names_.find(identifier_handle);
	if (static_local_it != static_local_names_.end()) {
		info.is_global_or_static = true;
		info.store_name = static_local_it->second.mangled_name;
		info.type_index = nativeTypeIndex(static_local_it->second.type());
		info.size_in_bits = static_local_it->second.size_in_bits;
		return info;
	}

	if (global_symbol_table_) {
		const auto global_symbol = global_symbol_table_->lookup(identifier.name());
		if (global_symbol.has_value()) {
			auto mangle_it = global_variable_names_.find(identifier_handle);
			info.store_name = (mangle_it != global_variable_names_.end()) ? mangle_it->second : identifier_handle;
			info.is_global_or_static = info.store_name.isValid();
			tryPopulateTypeFromDeclaration(*global_symbol);
		}
	}

	return info;
}

std::optional<TypedValue> AstToIr::generateDefaultStructArg(const InitializerListNode& init_list, const TypeSpecifierNode& param_type) {
	// Look up the struct type info
	TypeIndex type_idx = param_type.type_index();
	if (!type_idx.is_valid() || type_idx.index() >= getTypeInfoCount())
		return std::nullopt;
	const TypeInfo& type_info = getTypeInfo(type_idx);
	const StructTypeInfo* struct_info = type_info.getStructInfo();
	if (!struct_info)
		return std::nullopt;

	// Create a temporary variable for the struct
	TempVar temp = var_counter.next();
	const auto& initializers = init_list.initializers();

	const bool has_usable_default_constructor =
		(struct_info->findDefaultConstructor() != nullptr &&
		 !struct_info->isDefaultConstructorDeleted()) ||
		(struct_info->implicit_default_constructor.exists &&
		 !struct_info->implicit_default_constructor.is_deleted);
	if (has_usable_default_constructor) {
		ConstructorCallOp ctor_op;
		ctor_op.object = temp;
		fillInDefaultConstructorArguments(ctor_op, *struct_info);
		finalizeConstructorCallOp(ctor_op, *struct_info, Token());
		ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), Token()));
	}

	// Emit member stores for each initializer
	const auto& members = struct_info->members;
	for (size_t i = 0; i < initializers.size() && i < members.size(); ++i) {
		const ASTNode& init_expr = initializers[i];
		const auto& member = members[i];

		// Evaluate the initializer expression
		IrValue store_value;
		TypeCategory store_type = member.memberType();
		int store_size = static_cast<int>(member.size * 8);
		bool store_value_set = false;

		if (init_expr.is<ExpressionNode>()) {
			ExprResult init_result = visitExpressionNode(init_expr.as<ExpressionNode>());
			store_type = init_result.typeEnum();
			store_size = init_result.size_in_bits.value;
			store_value = toIrValue(init_result.value);
			store_value_set = true;
		} else if (init_expr.is<InitializerListNode>() && member.type_index.category() == TypeCategory::Struct &&
				   member.type_index.is_valid()) {
			// Nested struct aggregate init: recursively construct the sub-aggregate
			// Per C++20 [dcl.init.aggr]/4-5, nested brace-enclosed init lists
			// initialize sub-aggregate members recursively.
			if (const StructTypeInfo* nested_struct_info = tryGetStructTypeInfo(member.type_index)) {
				// Build a temporary TypeSpecifierNode for the nested struct type
				int nested_size_bits = static_cast<int>(nested_struct_info->sizeInBits().value);
				TypeSpecifierNode nested_type_spec(member.type_index.withCategory(member.memberType()), nested_size_bits, Token{}, CVQualifier::None, ReferenceQualifier::None);
				auto nested_result = generateDefaultStructArg(init_expr.as<InitializerListNode>(), nested_type_spec);
				if (nested_result.has_value()) {
					store_type = nested_result->category();
					store_size = nested_result->size_in_bits.value;
					store_value = nested_result->value;
					store_value_set = true;
				} else {
					FLASH_LOG(Codegen, Error, "generateDefaultStructArg: failed to recursively init nested struct member");
				}
			}
		} else if (!init_expr.is<ExpressionNode>()) {
			FLASH_LOG(Codegen, Error, "generateDefaultStructArg: unhandled initializer type for member");
		}

		// Skip MemberStore if the value was never set (prevents emitting IR with a
		// default-constructed IrValue that may carry garbage into the callee).
		if (!store_value_set) {
			FLASH_LOG(Codegen, Error, "generateDefaultStructArg: skipping member '", member.name, "' - store value not set");
			continue;
		}

		// Emit MemberStoreOp
		MemberStoreOp ms;
		ms.value = makeTypedValue(member.type_index.withCategory(store_type), SizeInBits{store_size}, store_value);
		ms.object = temp;
		ms.member_name = member.name;
		ms.offset = static_cast<int>(member.offset);
		ms.struct_type_info = &type_info;
		ms.ref_qualifier = CVReferenceQualifier::None;
		ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(ms), Token()));
	}

	int actual_size_bits = static_cast<int>(struct_info->sizeInBits().value);
	TypedValue result;
	result.setType(TypeCategory::Struct);
	result.ir_type = IrType::Struct;
	result.size_in_bits = SizeInBits{static_cast<int>(actual_size_bits)};
	result.value = IrValue(temp);
	result.type_index = type_idx;
	return result;
}

void AstToIr::applyTypeNodeMetadata(TypedValue& value, const TypeSpecifierNode& type_node) {
	value.setType(type_node.type());
	value.ir_type = toIrType(type_node.type());
	if (type_node.runtime_pointer_depth() > 0 || type_node.is_reference() || type_node.is_rvalue_reference() || type_node.is_function_pointer() || type_node.is_member_function_pointer() || type_node.is_member_object_pointer()) {
		value.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
	} else if (type_node.category() == TypeCategory::Struct && type_node.type_index().is_valid()) {
		const StructTypeInfo* struct_info = tryGetStructTypeInfo(type_node.type_index());
		if (struct_info) {
			value.size_in_bits = SizeInBits{static_cast<int>(struct_info->sizeInBits().value)};
		} else {
			value.size_in_bits = SizeInBits{type_node.size_in_bits()};
		}
	} else {
		value.size_in_bits = SizeInBits{type_node.size_in_bits()};
		if (!value.size_in_bits.is_set()) {
			value.size_in_bits = SizeInBits{get_type_size_bits(type_node.category())};
		}
	}
	value.type_index = type_node.type_index();
	value.pointer_depth = PointerDepth{static_cast<int>(type_node.runtime_pointer_depth())};
	value.cv_qualifier = type_node.cv_qualifier();
	if (type_node.is_rvalue_reference()) {
		value.ref_qualifier = ReferenceQualifier::RValueReference;
	} else if (type_node.is_reference()) {
		value.ref_qualifier = ReferenceQualifier::LValueReference;
	}
}

void AstToIr::applyCallParameterBindingMetadata(TypedValue& value, const TypeSpecifierNode& param_type) {
	value.cv_qualifier = param_type.cv_qualifier();
	if (param_type.is_rvalue_reference()) {
		value.ref_qualifier = ReferenceQualifier::RValueReference;
		value.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
		value.storage = ValueStorage::ContainsAddress;
	} else if (param_type.is_reference()) {
		value.ref_qualifier = ReferenceQualifier::LValueReference;
		value.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
		value.storage = ValueStorage::ContainsAddress;
	} else {
		value.ref_qualifier = ReferenceQualifier::None;
	}
}

TypedValue AstToIr::makeMemberThisCallArgument(TypeIndex object_type_index, IrValue this_ptr_value) {
	if (!object_type_index.is_valid()) {
		throw InternalError("Member function 'this' argument requires canonical class type identity");
	}
	TypedValue this_arg = makeTypedValue(
		object_type_index,
		SizeInBits{POINTER_SIZE_BITS},
		std::move(this_ptr_value),
		PointerDepth{1});
	this_arg.storage = ValueStorage::ContainsAddress;
	return this_arg;
}

CVReferenceQualifier AstToIr::callParameterRefQualifier(const TypeSpecifierNode* param_type) const {
	if (!param_type) {
		return CVReferenceQualifier::None;
	}
	if (param_type->is_rvalue_reference()) {
		return CVReferenceQualifier::RValueReference;
	}
	if (param_type->is_reference()) {
		return CVReferenceQualifier::LValueReference;
	}
	return CVReferenceQualifier::None;
}

const TypeSpecifierNode* AstToIr::CallParamView::type() const {
	if (deduced_type.has_value()) {
		return &*deduced_type;
	}
	if (declaration) {
		return &declaration->type_specifier_node();
	}
	if (cached && cached->type_node.is<TypeSpecifierNode>()) {
		return &cached->type_node.as<TypeSpecifierNode>();
	}
	return nullptr;
}

const CallArgReferenceBindingInfo* AstToIr::getSemaCallRefBinding(const void* key, size_t arg_index) const {
	return sema_.getCallRefBinding(key, arg_index);
}

AstToIr::CallParamView AstToIr::resolveCallParamView(
	std::span<const ASTNode> param_nodes,
	size_t arg_index,
	const std::vector<TypeSpecifierNode>* deduced_param_types,
	const std::vector<CachedParamInfo>* cached_params) const {
	CallParamView view;

	if (deduced_param_types && arg_index < deduced_param_types->size()) {
		view.deduced_type = (*deduced_param_types)[arg_index];
		view.ref_qualifier = callParameterRefQualifier(view.type());
		return view;
	}

	auto trySetDeclaration = [&](const ASTNode& param_node) {
		if (param_node.is<DeclarationNode>()) {
			view.declaration = &param_node.as<DeclarationNode>();
		} else if (param_node.is<VariableDeclarationNode>()) {
			view.declaration = &param_node.as<VariableDeclarationNode>().declaration();
		}
	};

	if (arg_index < param_nodes.size()) {
		trySetDeclaration(param_nodes[arg_index]);
	} else if (!param_nodes.empty()) {
		trySetDeclaration(param_nodes.back());
		if (view.declaration && !view.declaration->is_parameter_pack()) {
			view.declaration = nullptr;
		}
	}

	if (view.declaration) {
		view.ref_qualifier = callParameterRefQualifier(view.type());
		return view;
	}

	if (cached_params && !cached_params->empty()) {
		if (arg_index < cached_params->size()) {
			view.cached = &(*cached_params)[arg_index];
		} else if (cached_params->back().is_parameter_pack) {
			view.cached = &cached_params->back();
		}
	}
	if (view.cached) {
		view.ref_qualifier = view.cached->ref_qualifier;
	}

	return view;
}

std::optional<TypedValue> AstToIr::tryBuildSemaBoundCallArgument(
	ExprResult argument_result,
	const ASTNode& argument,
	const TypeSpecifierNode& param_type,
	const CallArgReferenceBindingInfo* sema_ref_binding,
	const Token& token) {
	if (!sema_ref_binding || !sema_ref_binding->is_valid()) {
		return std::nullopt;
	}

	std::optional<ExprResult> sema_bound_arg = tryApplySemaCallArgReferenceBinding(
		argument_result,
		argument,
		param_type,
		sema_ref_binding,
		token);
	if (!sema_bound_arg) {
		return std::nullopt;
	}

	TypedValue typed_arg = toTypedValue(*sema_bound_arg);
	applyCallParameterBindingMetadata(typed_arg, param_type);
	return typed_arg;
}

TypedValue AstToIr::buildSemaAwareConstructorArgument(const ASTNode& argument, const TypeSpecifierNode* param_type,
	const CallArgReferenceBindingInfo* sema_ref_binding, const Token& token) {
	if (!argument.is<ExpressionNode>()) {
		throw InternalError("Constructor argument is not an expression");
	}
	ExpressionContext arg_context = ExpressionContext::Load;
	const bool array_reference_from_pointer = param_type && callArgumentBindsArrayReferenceFromPointer(argument, *param_type, sema_ref_binding);
	if (!array_reference_from_pointer && param_type && (param_type->is_reference() || param_type->is_rvalue_reference()) &&
		(!sema_ref_binding || !sema_ref_binding->is_valid() || sema_ref_binding->binds_directly())) {
		arg_context = ExpressionContext::LValueAddress;
	}
	ExprResult argument_result = visitExpressionNode(argument.as<ExpressionNode>(), arg_context);
	return buildSemaAwareConstructorArgument(std::move(argument_result), argument, param_type, sema_ref_binding, token);
}

TypedValue AstToIr::buildSemaAwareConstructorArgument(
	ExprResult argument_result, const ASTNode& argument,
	const TypeSpecifierNode* param_type, const CallArgReferenceBindingInfo* sema_ref_binding, const Token& token) {
	if (param_type) {
		if (callArgumentBindsArrayReferenceFromPointer(argument, *param_type, sema_ref_binding)) {
			if (argument_result.storage != ValueStorage::ContainsData) {
				throw InternalError("array-reference constructor argument was pre-evaluated as an address");
			}
			return buildArrayReferencePointerCallArgument(argument_result, *param_type, token);
		}
		if (auto sema_bound_arg = tryBuildSemaBoundCallArgument(argument_result, argument, *param_type, sema_ref_binding, token)) {
			return std::move(*sema_bound_arg);
		}
		argument_result = applyConstructorArgConversion(argument_result, argument, *param_type, token);
	}
	return buildConstructorArgumentValue(argument_result, argument, param_type, token);
}

ExprResult AstToIr::applyCallArgumentConversions(
	ExprResult argument_result,
	const ASTNode& argument,
	const TypeSpecifierNode* param_type,
	const Token& token) {
	if (!param_type) {
		return argument_result;
	}
	if (auto materialized = tryMaterializeSemaSelectedConvertingConstructor(
			argument_result,
			argument,
			*param_type,
			token)) {
		return *materialized;
	}
	return applyConstructorArgConversion(argument_result, argument, *param_type, token);
}

TypedValue AstToIr::buildOrdinaryCallArgument(
	const ASTNode& argument,
	const TypeSpecifierNode* param_type,
	const std::optional<ExprResult>& evaluated_arg,
	const Token& token) {
	ExprResult argument_result = evaluated_arg
									 ? *evaluated_arg
									 : visitExpressionNode(argument.as<ExpressionNode>());
	argument_result = applyCallArgumentConversions(argument_result, argument, param_type, token);
	return buildCallValueArgument(argument_result, param_type, token);
}

TypedValue AstToIr::buildCallValueArgument(const ExprResult& result, const TypeSpecifierNode* param_type, const Token& token) {
	if (result.storage != ValueStorage::ContainsAddress || result.category() != TypeCategory::Struct || result.pointer_depth.value > 0 ||
		param_type == nullptr || param_type->category() != TypeCategory::Struct || param_type->is_reference() || param_type->is_array() ||
		param_type->runtime_pointer_depth() != 0 || !isSameStructTypeForInitialization(result.type_index, param_type->type_index())) {
		return toTypedValue(result);
	}
	const TypeInfo* type_info = tryGetTypeInfo(param_type->type_index());
	const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr;
	if (!isStructTrivialForCalls(struct_info)) {
		return toTypedValue(result);
	}
	// [dcl.init]: a by-value parameter is initialized from the object the
	// glvalue denotes. Read the trivial record at its full object width.
	const int size_bits = requireConcreteAliasResolvedCodegenSizeBits(*param_type, "by-value record argument");
	const TempVar value = emitDereference(TypeCategory::Struct, size_bits, 1, toIrValue(result.value), token);
	return makeTypedValue(result.type_index, SizeInBits{size_bits}, IrValue(value));
}

TypedValue AstToIr::buildReferenceCallArgumentFromDeclaration(
	const DeclarationNode& decl_node,
	VariableKey identifier_key) {
	const TypeSpecifierNode& type_node = decl_node.type_specifier_node();
	const IrValue identifier_value = toIrValue(identifier_key);
	if (type_node.is_reference() || type_node.is_rvalue_reference()) {
		return makeTypedValue(
			type_node.type_index().withCategory(type_node.type()),
			SizeInBits{POINTER_SIZE_BITS},
			identifier_value,
			ReferenceQualifier::LValueReference);
	}

	TempVar addr_var = emitAddressOf(
		type_node.category(),
		static_cast<int>(type_node.size_in_bits()),
		identifier_value);
	return makeTypedValue(
		type_node.type_index().withCategory(type_node.type()),
		SizeInBits{POINTER_SIZE_BITS},
		IrValue(addr_var),
		ReferenceQualifier::LValueReference);
}

TypedValue AstToIr::buildReferenceCallArgumentFromResult(
	const ExprResult& argument_result,
	const Token& token,
	bool reuse_address_valued_temp) {
	bool is_literal =
		std::holds_alternative<unsigned long long>(argument_result.value) ||
		std::holds_alternative<double>(argument_result.value);
	if (is_literal) {
		TypeCategory literal_type = argument_result.typeEnum();
		int literal_size = argument_result.size_in_bits.value;
		TempVar temp_var = var_counter.next();

		AssignmentOp assign_op;
		assign_op.result = temp_var;
		assign_op.lhs = makeTypedValue(literal_type, SizeInBits{literal_size}, temp_var);

		IrValue rhs_value;
		if (const auto* ull_val = std::get_if<unsigned long long>(&argument_result.value)) {
			rhs_value = *ull_val;
		} else if (const auto* d_val = std::get_if<double>(&argument_result.value)) {
			rhs_value = *d_val;
		}
		assign_op.rhs = makeTypedValue(literal_type, SizeInBits{literal_size}, rhs_value);
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), token));

		TempVar addr_var = emitAddressOf(literal_type, literal_size, IrValue(temp_var), token);
		TypedValue address = makeTypedValue(
			argument_result.type_index.withCategory(literal_type),
			SizeInBits{POINTER_SIZE_BITS},
			IrValue(addr_var),
			ReferenceQualifier::LValueReference);
		address.storage = ValueStorage::ContainsAddress;
		return address;
	}

	if (std::holds_alternative<TempVar>(argument_result.value)) {
		TypeCategory expr_type = argument_result.typeEnum();
		int expr_size = argument_result.size_in_bits.value;
		TempVar expr_var = std::get<TempVar>(argument_result.value);

		bool is_already_address = false;
		if (reuse_address_valued_temp &&
			argument_result.storage == ValueStorage::ContainsAddress) {
			auto& metadata_storage = GlobalTempVarMetadataStorage::instance();
			if (metadata_storage.hasMetadata(expr_var)) {
				TempVarMetadata metadata = metadata_storage.getMetadata(expr_var);
				is_already_address =
					metadata.category == ValueCategory::LValue ||
					metadata.category == ValueCategory::XValue;
			} else {
				is_already_address = true;
			}
		}
		auto asAddressValuedReference = [&](TypedValue value) {
			value.ref_qualifier = ReferenceQualifier::LValueReference;
			value.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
			value.storage = ValueStorage::ContainsAddress;
			return value;
		};

		if (is_already_address) {
			return asAddressValuedReference(toTypedValue(argument_result));
		}

		TempVar addr_var = emitAddressOf(expr_type, expr_size, IrValue(expr_var), token);
		return asAddressValuedReference(makeTypedValue(
			argument_result.type_index.withCategory(expr_type),
			SizeInBits{POINTER_SIZE_BITS},
			IrValue(addr_var)));
	}

	TypedValue value = toTypedValue(argument_result);
	value.ref_qualifier = ReferenceQualifier::LValueReference;
	value.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
	value.storage = ValueStorage::ContainsAddress;
	return value;
}

bool AstToIr::callArgumentBindsArrayReferenceFromPointer(const ASTNode& argument, const TypeSpecifierNode& param_type,
	const CallArgReferenceBindingInfo* sema_ref_binding) {
	if (!param_type.is_reference_to_array()) {
		return false;
	}
	const TypeId argument_identity = sema_.getExpressionStructuralTypeId(argument);
	if (!argument_identity) {
		return false;
	}
	CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
	const TypeId argument_object = shapeAfterTopCvAndReference(canonical_types, argument_identity);
	const std::optional<TypeId> pointee = canonicalPointee(canonical_types, argument_object);
	if (!pointee.has_value() || !canonicalArrayElement(canonical_types, *pointee).has_value()) {
		return false;
	}
	if (sema_ref_binding && sema_ref_binding->is_valid()) {
		const TypeId parameter_shape = sema_.typeContext().get(sema_ref_binding->parameter_type_id).structural_type_id;
		if (!parameter_shape) {
			throw InternalError("array-reference call binding has no published parameter shape");
		}
		const TypeId parameter_array = shapeAfterTopCvAndReference(canonical_types, parameter_shape);
		if (!canonicalArrayElement(canonical_types, parameter_array).has_value()) {
			throw InternalError("array-reference call binding parameter is not an array");
		}
		// The pointer's pointee must denote the same array shape the reference binds.
		if (!canonicalSimilarIgnoringCvAndRef(canonical_types, *pointee, parameter_array)) {
			throw InternalError("array-reference call binding shape does not match the pointer pointee");
		}
	}
	return true;
}

bool AstToIr::callArgumentBindsArrayReferenceFromPointer(const ASTNode& argument, const FunctionSignature* signature, size_t arg_index) {
	if (!signature || !signature->hasStructuredTypes()) {
		return false;
	}
	const std::span<const FunctionType> parameters = signature->parameter_types();
	if (arg_index >= parameters.size()) {
		return false;
	}
	const TypeSpecifierNode parameter_type = typeSpecifierFromFunctionType(parameters[arg_index]);
	return callArgumentBindsArrayReferenceFromPointer(argument, parameter_type, nullptr);
}

TypedValue AstToIr::buildArrayReferencePointerCallArgument(const ExprResult& argument_result, const TypeSpecifierNode& param_type, const Token& token) {
	// A reference to an array binds the array object. A pointer whose pointee is
	// that array already holds the array address as its value, so passing the
	// address of the pointer object would make the callee read pointer bytes as
	// elements. Copy the value into a fresh pointer object and pass that value
	// as the reference address, matching local reference initialization.
	TempVar pointer_temp = var_counter.next();
	AssignmentOp copy_pointer;
	copy_pointer.result = pointer_temp;
	copy_pointer.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{POINTER_SIZE_BITS}, pointer_temp);
	copy_pointer.rhs = makeTypedValue(argument_result.category(), SizeInBits{POINTER_SIZE_BITS}, toIrValue(argument_result.value));
	copy_pointer.dereference_rhs_references = false;
	ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(copy_pointer), token));
	TypedValue argument = makeTypedValue(argument_result.type_index, SizeInBits{POINTER_SIZE_BITS}, IrValue(pointer_temp), ReferenceQualifier::LValueReference);
	argument.pointer_depth = PointerDepth{1};
	argument.storage = ValueStorage::ContainsAddress;
	applyCallParameterBindingMetadata(argument, param_type);
	return argument;
}

CVReferenceQualifier AstToIr::functionSignatureParamRefQualifier(const FunctionSignature* signature, size_t arg_index) const {
	if (!signature || arg_index >= signature->parameter_types().size()) {
		return CVReferenceQualifier::None;
	}
	const ReferenceQualifier qualifier = signature->parameter_types()[arg_index].reference_qualifier;
	if (qualifier == ReferenceQualifier::RValueReference) {
		return CVReferenceQualifier::RValueReference;
	}
	if (qualifier != ReferenceQualifier::None) {
		return CVReferenceQualifier::LValueReference;
	}
	return CVReferenceQualifier::None;
}

ExpressionContext AstToIr::indirectCallArgumentContext(const FunctionSignature* signature, size_t arg_index) const {
	return functionSignatureParamRefQualifier(signature, arg_index) != CVReferenceQualifier::None
		? ExpressionContext::LValueAddress
		: ExpressionContext::Load;
}

TypedValue AstToIr::buildIndirectCallArgumentFromResult(const ExprResult& argument_result, const FunctionSignature* signature, size_t index,
	const Token& token) {
	const CVReferenceQualifier param_ref_qualifier = functionSignatureParamRefQualifier(signature, index);
	if (param_ref_qualifier != CVReferenceQualifier::None) {
		TypedValue argument = buildReferenceCallArgumentFromResult(argument_result, token, true);
		argument.ref_qualifier = param_ref_qualifier == CVReferenceQualifier::RValueReference
			? ReferenceQualifier::RValueReference
			: ReferenceQualifier::LValueReference;
		argument.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
		argument.storage = ValueStorage::ContainsAddress;
		return argument;
	}
	if (argument_result.storage == ValueStorage::ContainsAddress && argument_result.category() == TypeCategory::Struct &&
		signature != nullptr && index < signature->parameter_types().size()) {
		const TypeSpecifierNode parameter_type = typeSpecifierFromFunctionType(signature->parameter_types()[index]);
		return buildCallValueArgument(argument_result, &parameter_type, token);
	}
	return makeIndirectCallArgument(argument_result);
}

TypedValue AstToIr::buildIndirectCallArgument(
	const ASTNode& argument,
	const FunctionSignature* signature,
	size_t arg_index,
	const Token& token) {
	const bool array_reference_from_pointer = callArgumentBindsArrayReferenceFromPointer(argument, signature, arg_index);
	ExprResult argument_result = visitExpressionNode(argument.as<ExpressionNode>(), array_reference_from_pointer ? ExpressionContext::Load
		: indirectCallArgumentContext(signature, arg_index));
	if (array_reference_from_pointer) {
		const std::span<const FunctionType> parameters = signature->parameter_types();
		const TypeSpecifierNode parameter_type = typeSpecifierFromFunctionType(parameters[arg_index]);
		return buildArrayReferencePointerCallArgument(argument_result, parameter_type, token);
	}
	return buildIndirectCallArgumentFromResult(argument_result, signature, arg_index, token);
}

void AstToIr::appendIndirectCallArguments(
	std::vector<TypedValue>& arguments,
	const CallExprNode& callExprNode,
	const FunctionSignature* signature) {
	size_t arg_index = 0;
	callExprNode.arguments().visit([&](ASTNode argument) {
		arguments.push_back(buildIndirectCallArgument(
			argument,
			signature,
			arg_index,
			callExprNode.called_from()));
		++arg_index;
	});
}

bool AstToIr::resolvedConstructorMatchesTargetType(const ConstructorDeclarationNode& ctor, TypeIndex target_type_index) const {
	const TypeIndex owning_type_index = ctor.owning_type_index();
	const StructTypeInfo* target_struct_info = tryGetStructTypeInfo(target_type_index);

	if (owning_type_index.is_valid()) {
		if (owning_type_index == target_type_index) {
			return true;
		}

		const StructTypeInfo* owning_struct_info = tryGetStructTypeInfo(owning_type_index);
		if (owning_struct_info && target_struct_info &&
			isSameClassOrInstantiation(owning_struct_info, target_struct_info)) {
			return true;
		}

		if (sema_.isLogicallySameStructType(owning_type_index, target_type_index)) {
			return true;
		}
	}

	if (target_struct_info && ctor.struct_name() == target_struct_info->name) {
		return true;
	}
	return false;
}

bool AstToIr::canUseDirectIdentifierCallArgument(
	const DeclarationNode* decl_node,
	CVReferenceQualifier param_ref_qualifier,
	const CallArgReferenceBindingInfo* sema_ref_binding) const {
	return decl_node &&
		   param_ref_qualifier != CVReferenceQualifier::None &&
		   (!sema_ref_binding || !sema_ref_binding->is_valid() || sema_ref_binding->binds_directly());
}

TypedValue AstToIr::buildDirectIdentifierCallArgument(
	const DeclarationNode& arg_decl_node,
	VariableKey identifier_key,
	CVReferenceQualifier param_ref_qualifier,
	const ASTNode& argument,
	const Token& token) {
	const TypeSpecifierNode& type_node = arg_decl_node.type_specifier_node();
	const IrValue identifier_value = toIrValue(identifier_key);

	// An enumerator is never a function-local object, so only a spelling key
	// can name one.
	if (const auto* spelling = std::get_if<StringHandle>(&identifier_key)) {
		if (std::optional<ExprResult> enumerator_constant = tryMakeEnumeratorConstantExpr(
				type_node,
				*spelling)) {
			return toTypedValue(*enumerator_constant);
		}
	}

	bool needs_array_decay = false;
	if (argument.is<ExpressionNode>()) {
		const auto arg_slot = sema_.getSlot(argument);
		if (arg_slot.has_value() && arg_slot->has_cast()) {
			const ImplicitCastInfo& ci =
				sema_.castInfoTable()[arg_slot->cast_info_index.value - 1];
			needs_array_decay =
				(ci.cast_kind == StandardConversionKind::ArrayToPointer);
		}
	}
	if (needs_array_decay) {
		TempVar addr_var = emitAddressOf(
			type_node.category(),
			static_cast<int>(type_node.size_in_bits()),
			identifier_value,
			token);
		TypedValue arg = makeTypedValue(
			type_node.type_index().withCategory(type_node.type()),
			SizeInBits{POINTER_SIZE_BITS},
			IrValue(addr_var));
		arg.pointer_depth = PointerDepth{1};
		return arg;
	}

	if (param_ref_qualifier != CVReferenceQualifier::None) {
		return buildReferenceCallArgumentFromDeclaration(arg_decl_node, identifier_key);
	}

	if (type_node.is_reference() || type_node.is_rvalue_reference()) {
		TempVar deref_var = emitDereference(
			type_node.category(),
			POINTER_SIZE_BITS,
			1,
			identifier_value);
		return makeTypedValue(
			type_node.type_index().withCategory(type_node.type()),
			SizeInBits{static_cast<int>(type_node.size_in_bits())},
			IrValue(deref_var));
	}

	if (type_node.runtime_pointer_depth() > 0) {
		TypedValue arg = makeTypedValue(
			type_node.type_index().withCategory(type_node.type()),
			SizeInBits{POINTER_SIZE_BITS},
			identifier_value);
		arg.pointer_depth = PointerDepth{static_cast<int>(type_node.runtime_pointer_depth())};
		return arg;
	}

	return makeTypedValue(
		type_node.type_index().withCategory(type_node.type()),
		SizeInBits{static_cast<int>(type_node.size_in_bits())},
		identifier_value);
}

TypedValue AstToIr::buildConstructorArgumentValue(
	const ExprResult& argument_result,
	const ASTNode& argument,
	const TypeSpecifierNode* param_type,
	const Token& token) {
	TypedValue value;
	bool param_is_ref = callParameterRefQualifier(param_type) != CVReferenceQualifier::None;

	auto makeReferenceAddressValue = [&](TempVar address_temp) {
		value.setType(argument_result.category());
		value.ir_type = argument_result.ir_type;
		value.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
		value.value = address_temp;
		value.type_index = argument_result.type_index;
	};

	auto materializeReferenceTemporary = [&](const TypedValue& source_value) {
		TempVar temp_var = var_counter.next();
		AssignmentOp assign_op;
		assign_op.result = temp_var;
		assign_op.lhs = makeTypedValue(source_value.type_index, source_value.size_in_bits, temp_var);
		assign_op.rhs = source_value;
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), token));

		TempVar addr_var = emitAddressOf(source_value.category(), source_value.size_in_bits.value, IrValue(temp_var), token);
		makeReferenceAddressValue(addr_var);
	};

	// Returns true if argument_result already holds a 64-bit address
	// (reference binding must MOV, not take the address again).
	auto tempAlreadyHoldsAddress = [&]() {
		return argument_result.storage == ValueStorage::ContainsAddress;
	};

	if (param_is_ref &&
		argument.is<ExpressionNode>() &&
		std::holds_alternative<IdentifierNode>(argument.as<ExpressionNode>()) &&
		std::get<IdentifierNode>(argument.as<ExpressionNode>()).binding() != IdentifierBinding::EnumConstant) {
		const auto& identifier = std::get<IdentifierNode>(argument.as<ExpressionNode>());
		std::optional<ASTNode> symbol = lookupSymbol(identifier.name());

		const DeclarationNode* arg_decl = nullptr;
		if (symbol.has_value() && symbol->is<DeclarationNode>()) {
			arg_decl = &symbol->as<DeclarationNode>();
		} else if (symbol.has_value() && symbol->is<VariableDeclarationNode>()) {
			arg_decl = &symbol->as<VariableDeclarationNode>().declaration();
		}

		if (arg_decl) {
			const auto& arg_type = arg_decl->type_specifier_node();
			if (argument_result.storage == ValueStorage::ContainsAddress) {
				// A conversion such as derived-to-virtual-base reference binding may
				// already have produced the final subobject address.  Preserve it;
				// taking the identifier's address again would discard the adjustment.
				value = toTypedValue(argument_result);
			} else if (arg_type.is_reference() || arg_type.is_rvalue_reference()) {
				value = toTypedValue(argument_result);
			} else {
				TempVar addr_var = var_counter.next();
				AddressOfOp addr_op;
				addr_op.result = addr_var;
				addr_op.operand.setType(arg_type.category());
				addr_op.operand.ir_type = toIrType(arg_type.type());
				addr_op.operand.size_in_bits = SizeInBits{arg_type.size_in_bits()};
				addr_op.operand.pointer_depth = PointerDepth{};
				addr_op.operand.value = toIrValue(resolvedVariableKey(identifier.name()));
				ir_.addInstruction(IrInstruction(IrOpcode::AddressOf, std::move(addr_op), token));

				value.setType(arg_type.type());
				value.ir_type = toIrType(arg_type.type());
				value.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
				value.value = addr_var;
				value.ref_qualifier = ReferenceQualifier::LValueReference;
				value.type_index = arg_type.type_index();
			}
		} else {
			value = toTypedValue(argument_result);
		}
	} else if (param_is_ref && std::holds_alternative<TempVar>(argument_result.value)) {
		const TempVar& arg_temp = std::get<TempVar>(argument_result.value);
		if (auto lvalue_info = getTempVarLValueInfo(arg_temp);
			lvalue_info.has_value() &&
			lvalue_info->kind == LValueInfo::Kind::Member) {
			TempVar address_temp = var_counter.next();
			if (const auto* base_name = std::get_if<StringHandle>(&lvalue_info->base)) {
				AddressOfMemberOp addr_member_op;
				addr_member_op.result = address_temp;
				addr_member_op.base_object = *base_name;
				addr_member_op.member_offset = lvalue_info->offset;
				addr_member_op.member_type_index = argument_result.type_index;
				addr_member_op.member_size_in_bits = argument_result.size_in_bits.value;
				ir_.addInstruction(IrInstruction(IrOpcode::AddressOfMember, std::move(addr_member_op), token));
			} else {
				ComputeAddressOp address_op;
				address_op.result = address_temp;
				address_op.base = lvalue_info->base;
				address_op.base_storage = lvalue_info->is_pointer_to_member
					? ValueStorage::ContainsAddress
					: ValueStorage::ContainsData;
				address_op.total_member_offset = lvalue_info->offset;
				address_op.result_type_index = argument_result.type_index;
				address_op.result_size_bits = argument_result.size_in_bits;
				ir_.addInstruction(IrInstruction(IrOpcode::ComputeAddress, std::move(address_op), token));
			}

			ValueCategory category = isTempVarXValue(arg_temp) ? ValueCategory::XValue : ValueCategory::LValue;
			TempVarMetadata address_meta = TempVarMetadata::makeReference(
				TypeIndex{0, argument_result.typeEnum()},
				argument_result.size_in_bits,
				category);
			address_meta.lvalue_info = LValueInfo(LValueInfo::Kind::Indirect, address_temp, 0);
			setTempVarMetadata(address_temp, std::move(address_meta));

			makeReferenceAddressValue(address_temp);
		} else if (tempAlreadyHoldsAddress()) {
			ExprResult address_result = argument_result;
			if (argument.is<ExpressionNode>()) {
				const ExpressionNode& argument_expr = argument.as<ExpressionNode>();
				const bool needs_explicit_address_materialization =
					std::holds_alternative<TernaryOperatorNode>(argument_expr);
				if (needs_explicit_address_materialization) {
					address_result = materializeAddressResult(
						argument_expr,
						address_result,
						token);
				}
			}
			value = toTypedValue(address_result);
		} else {
			TempVar addr_var = emitAddressOf(
				argument_result.category(),
				argument_result.size_in_bits.value,
				IrValue(arg_temp),
				token);
			makeReferenceAddressValue(addr_var);
		}
	} else if (param_is_ref && (std::holds_alternative<unsigned long long>(argument_result.value) ||
								std::holds_alternative<double>(argument_result.value))) {
		materializeReferenceTemporary(toTypedValue(argument_result));
	} else {
		value = toTypedValue(argument_result);
	}

	if (param_is_ref && std::holds_alternative<TempVar>(argument_result.value)) {
		const TempVar& arg_temp = std::get<TempVar>(argument_result.value);
		if (isTempVarXValue(arg_temp)) {
			value.ref_qualifier = ReferenceQualifier::RValueReference;
		} else if (isTempVarLValue(arg_temp)) {
			value.ref_qualifier = ReferenceQualifier::LValueReference;
		}
	}

	if (param_type) {
		ReferenceQualifier arg_ref_qualifier = value.ref_qualifier;
		applyTypeNodeMetadata(value, *param_type);
		if (arg_ref_qualifier != ReferenceQualifier::None) {
			value.ref_qualifier = arg_ref_qualifier;
		}
	}

	return value;
}

void AstToIr::fillInDefaultArguments(CallOp& call_op, std::span<const ASTNode> param_nodes, size_t arg_idx) {
	for (size_t i = arg_idx; i < param_nodes.size(); ++i) {
		if (!param_nodes[i].is<DeclarationNode>())
			continue;
		const auto& param_decl = param_nodes[i].as<DeclarationNode>();
		if (param_decl.is_parameter_pack()) {
			// A trailing function parameter pack may legally be omitted.
			break;
		}
		if (!param_decl.has_default_value()) {
			// Reaching a non-default parameter here means overload resolution
			// accepted a call with too few arguments — that's a compiler bug.
			throw InternalError("Missing default argument for parameter '" +
								std::string(param_decl.identifier_token().value()) +
								"' (overload resolution should have rejected this call)");
		}
		call_op.args.push_back(materializeDefaultArgument(
			param_decl.default_value(),
			param_decl.type_specifier_node(),
			StringBuilder()
				.append("parameter '")
				.append(param_decl.identifier_token().value())
				.append("'")
				.commit()));
	}
}

TypedValue AstToIr::materializeDefaultArgument(
	const ASTNode& default_expr,
	const TypeSpecifierNode& param_type_spec,
	std::string_view error_context) {
	auto materializePlaceholderCtorDefault = [&](const ConstructorCallNode& ctor_call) -> std::optional<TypedValue> {
		const TypeSpecifierNode& ctor_type = ctor_call.type_node();
		if (ctor_call.arguments().size() == 0 &&
			(ctor_type.category() == TypeCategory::UserDefined ||
			 ctor_type.category() == TypeCategory::Struct ||
			 ctor_type.category() == TypeCategory::Template ||
			 isPlaceholderAutoType(ctor_type.type())) &&
			!is_struct_type(param_type_spec.category()) &&
			param_type_spec.category() != TypeCategory::UserDefined) {
			const int type_size_bits = get_type_size_bits(param_type_spec.category());
			TypedValue concrete_default = is_floating_point_type(param_type_spec.category())
											  ? makeTypedValue(param_type_spec.type(), SizeInBits{type_size_bits}, 0.0)
											  : makeTypedValue(param_type_spec.type(), SizeInBits{type_size_bits}, 0ULL);
			applyTypeNodeMetadata(concrete_default, param_type_spec);
			return concrete_default;
		}
		return std::nullopt;
	};

	if (default_expr.is<ConstructorCallNode>()) {
		const ConstructorCallNode& ctor_call = default_expr.as<ConstructorCallNode>();
		if (std::optional<TypedValue> concrete_default = materializePlaceholderCtorDefault(ctor_call)) {
			return *concrete_default;
		}
		ASTNode wrapped_expr = ASTNode::emplace_node<ExpressionNode>(ctor_call);
		auto default_operands = visitExpressionNode(wrapped_expr.as<ExpressionNode>());
		TypedValue tv = toTypedValue(default_operands);
		applyTypeNodeMetadata(tv, param_type_spec);
		return tv;
	}

	if (default_expr.is<ExpressionNode>()) {
		const ExpressionNode& default_expr_node = default_expr.as<ExpressionNode>();
		if (const auto* ctor_call = std::get_if<ConstructorCallNode>(&default_expr_node)) {
			if (std::optional<TypedValue> concrete_default = materializePlaceholderCtorDefault(*ctor_call)) {
				return *concrete_default;
			}
		}
		auto default_operands = visitExpressionNode(default_expr_node);
		TypedValue tv = toTypedValue(default_operands);
		applyTypeNodeMetadata(tv, param_type_spec);
		return tv;
	}

	if (default_expr.is<InitializerListNode>()) {
		auto result = generateDefaultStructArg(default_expr.as<InitializerListNode>(), param_type_spec);
		if (result.has_value()) {
			applyTypeNodeMetadata(*result, param_type_spec);
			return *result;
		}
		throw InternalError("Failed to generate struct default argument for " + std::string(error_context));
	}

	throw InternalError("Unhandled default argument AST node type for " + std::string(error_context));
}

void AstToIr::fillInConstructorDefaultArguments(
	ConstructorCallOp& ctor_op,
	const ConstructorDeclarationNode& ctor_node,
	size_t explicit_arg_count) {
	ctor_op.resolved_constructor = &ctor_node;
	const auto& params = ctor_node.parameter_nodes();
	for (size_t i = explicit_arg_count; i < params.size(); ++i) {
		if (!params[i].is<DeclarationNode>()) {
			continue;
		}

		const auto& param_decl = params[i].as<DeclarationNode>();
		if (param_decl.is_parameter_pack()) {
			// A trailing constructor parameter pack may legally be omitted.
			break;
		}
		if (!param_decl.has_default_value()) {
			throw InternalError(std::string(StringBuilder()
												.append("Missing default argument for constructor parameter '")
												.append(param_decl.identifier_token().value())
												.append("' (constructor resolution should have rejected this call)")
												.commit()));
		}

		ctor_op.arguments.push_back(materializeDefaultArgument(
			param_decl.default_value(),
			param_decl.type_specifier_node(),
			StringBuilder()
				.append("constructor parameter '")
				.append(param_decl.identifier_token().value())
				.append("'")
				.commit()));
	}
}

void AstToIr::fillInDefaultConstructorArguments(ConstructorCallOp& ctor_op, const StructTypeInfo& struct_info) {
	const StructMemberFunction* default_ctor = struct_info.findDefaultConstructor();
	if (!default_ctor || !default_ctor->function_decl.is<ConstructorDeclarationNode>()) {
		return;
	}

	ctor_op.resolved_constructor = &default_ctor->function_decl.as<ConstructorDeclarationNode>();

	// If the resolved default constructor is a deferred lazy stub (has a body position
	// but has not been materialized yet), trigger materialization now via sema before
	// codegen references it. This prevents linker errors when implicit constructors
	// (e.g. for a derived class) call an unmaterialized base-class constructor.
	if (!ctor_op.resolved_constructor->is_materialized() &&
		ctor_op.resolved_constructor->has_any_body_source() &&
		struct_info.name.isValid()) {
		sema_.ensureMemberFunctionMaterialized(
			struct_info.name,
			*ctor_op.resolved_constructor);
		// Re-fetch after materialization: the lazy materializer replaces the
		// function_decl in struct_info in-place, so default_ctor->function_decl
		// now refers to the materialized node.
		if (default_ctor->function_decl.is<ConstructorDeclarationNode>()) {
			ctor_op.resolved_constructor = &default_ctor->function_decl.as<ConstructorDeclarationNode>();
		}
	}

	fillInConstructorDefaultArguments(
		ctor_op,
		default_ctor->function_decl.as<ConstructorDeclarationNode>(),
		ctor_op.arguments.size());
}

void AstToIr::finalizeConstructorCallOp(
	ConstructorCallOp& ctor_op,
	const StructTypeInfo& target_struct_info,
	const Token& source_token) {
	(void)source_token;
	if (target_struct_info.own_type_index_.has_value()) {
		ctor_op.target_type_index = *target_struct_info.own_type_index_;
	} else if (ctor_op.resolved_constructor && ctor_op.resolved_constructor->owning_type_index().is_valid()) {
		ctor_op.target_type_index = ctor_op.resolved_constructor->owning_type_index();
	}
	if (!ctor_op.target_type_index.is_valid()) {
		throw InternalError("ConstructorCallOp missing target type index for '" +
							std::string(StringTable::getStringView(target_struct_info.name)) + "'");
	}
	const bool is_metadata_free_implicit_default_ctor =
		ctor_op.arguments.empty() &&
		target_struct_info.implicit_default_constructor.requires_synthetic_ir &&
		!target_struct_info.implicit_default_constructor.is_deleted;
	if (is_metadata_free_implicit_default_ctor) {
		// This construction is the ODR-use that needs the synthesized body.
		// Classes the TU never constructs keep neither the constructor nor the
		// vftable and RTTI that the constructor's vptr store would require.
		requestTrivialDefaultConstructor(target_struct_info);
	}
	if (!ctor_op.resolved_constructor && !is_metadata_free_implicit_default_ctor) {
		throw InternalError(std::string(StringBuilder()
											.append("ConstructorCallOp missing resolved constructor for '")
											.append(StringTable::getStringView(target_struct_info.name))
											.append("' (implicit record: finalized=")
											.append(target_struct_info.implicit_default_constructor.is_finalized ? "true" : "false")
											.append(", exists=")
											.append(target_struct_info.implicit_default_constructor.exists ? "true" : "false")
											.append(", synthetic-ir=")
											.append(target_struct_info.implicit_default_constructor.requires_synthetic_ir ? "true" : "false")
											.append(", deleted=")
											.append(target_struct_info.implicit_default_constructor.is_deleted ? "true" : "false")
											.append(", arguments=")
											.append(std::to_string(ctor_op.arguments.size()))
											.append(")")
											.commit()));
	}

	// Source-level ODR use is published by sema (see
	// `SemanticAnalysis::odrUsedSpecialMembers`). A constructor call emitted while
	// generating a synthesized implicit body (for example a base or member copy)
	// is a definition dependency instead, so queue it here as well. An explicitly
	// written in-class constructor body is inline too, so the construction site is
	// its ODR-use.
	if (ctor_op.resolved_constructor) {
		const bool defer_implicit_body = shouldDeferImplicitConstructorCodegen(*ctor_op.resolved_constructor);
		const bool defer_inline_body = !defer_implicit_body &&
			ctor_op.resolved_constructor->is_inline() && ctor_op.resolved_constructor->is_materialized();
		if (defer_implicit_body || defer_inline_body) {
			for (const auto& member_func : target_struct_info.member_functions) {
				if (!member_func.is_constructor ||
					!member_func.function_decl.is<ConstructorDeclarationNode>()) {
					continue;
				}

				const auto& candidate_ctor = member_func.function_decl.as<ConstructorDeclarationNode>();
				if (&candidate_ctor == ctor_op.resolved_constructor) {
					if (defer_inline_body) {
						needed_inline_function_nodes_.insert(static_cast<const void*>(&candidate_ctor));
					}
					queueDeferredMemberFunctionFromNode(
						target_struct_info.name,
						member_func.function_decl,
						buildNamespaceHandleForStructName(target_struct_info.name));
					break;
				}
			}
		}
	}
}

void AstToIr::fillInCachedDefaultArguments(CallOp& call_op, std::span<const CachedParamInfo> cached_params, size_t arg_idx) {
	for (size_t i = arg_idx; i < cached_params.size(); ++i) {
		const auto& param = cached_params[i];
		if (param.is_parameter_pack) {
			break;
		}
		if (!param.has_default_value) {
			throw InternalError("Missing default argument for parameter '" +
								std::string(StringTable::getStringView(param.name)) +
								"' (overload resolution should have rejected this call)");
		}

		const ASTNode& default_expr = param.default_value;
		if (!param.type_node.is<TypeSpecifierNode>()) {
			throw InternalError("Cached parameter type missing for default argument evaluation");
		}
		call_op.args.push_back(materializeDefaultArgument(
			default_expr,
			param.type_node.as<TypeSpecifierNode>(),
			StringBuilder()
				.append("cached parameter '")
				.append(StringTable::getStringView(param.name))
				.append("'")
				.commit()));
	}
}

ExprResult AstToIr::generateTernaryOperatorIr(const TernaryOperatorNode& ternaryNode,
											  ExpressionContext context) {
	// Ternary operator: condition ? true_expr : false_expr
	// Generate IR:
	// 1. Evaluate condition
	// 2. Conditional branch to true or false label
	// 3. Label for true branch, evaluate true_expr, assign to result, jump to end
	// 4. Label for false branch, evaluate false_expr, assign to result
	// 5. Label for end (both branches merge here)

	// Generate unique labels for this ternary
	static size_t ternary_counter = 0;
	auto true_label = StringTable::createStringHandle(StringBuilder().append("ternary_true_").append(ternary_counter));
	auto false_label = StringTable::createStringHandle(StringBuilder().append("ternary_false_").append(ternary_counter));
	auto end_label = StringTable::createStringHandle(StringBuilder().append("ternary_end_").append(ternary_counter));
	ternary_counter++;

	// Evaluate the condition
	auto condition_operands = visitExpressionNode(ternaryNode.condition().as<ExpressionNode>());
	// C++20 [expr.cond]: contextual bool conversion.
	condition_operands = applyConditionBoolConversion(condition_operands, ternaryNode.condition(), ternaryNode.get_token());

	// Generate conditional branch: if condition true goto true_label, else goto false_label
	CondBranchOp cond_branch;
	cond_branch.label_true = true_label;
	cond_branch.label_false = false_label;
	cond_branch.condition = toTypedValue(condition_operands);
	ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, std::move(cond_branch), ternaryNode.get_token()));

	auto selectResultTypeIndex = [](TypeCategory merged_type, const ExprResult& preferred,
									const ExprResult* fallback) {
		if (!carriesSemanticTypeIndex(merged_type)) {
			return nativeTypeIndex(merged_type);
		}
		if (preferred.type_index.is_valid() && preferred.typeEnum() == merged_type) {
			return preferred.type_index;
		}
		if (fallback && fallback->type_index.is_valid() && fallback->typeEnum() == merged_type) {
			return fallback->type_index;
		}
		return nativeTypeIndex(merged_type);
	};
	std::optional<TypeSpecifierNode> exact_ternary_result_type;

	// True branch label
	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = true_label}, ternaryNode.get_token()));

	// C++20 [expr.cond]/7: if the second and third operands have different
	// arithmetic types, the usual arithmetic conversions determine the common type.
	// Sema owns the full ternary result type for normalized bodies. The fallbacks
	// below are only for legacy non-normalized bodies that can still reach codegen.
	TypeCategory common_cat = TypeCategory::Invalid;
	exact_ternary_result_type = sema_.getTernaryResultType(ternaryNode);
	// A conditional whose branches are a data-member pointer and another
	// data-member pointer (or a null pointer constant) has a member-pointer
	// composite type. The flat projection of such a branch looks like its
	// pointee, so without this classification the merged value would be
	// float-converted as the pointee.
	auto normalizedBranchType = [&](const ASTNode& branch) -> TypeId {
		const TypeId branch_type = canonicalOperandStructuralTypeId(branch);
		if (!branch_type) {
			return {};
		}
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		return table.withoutTopLevelQualifiers(canonicalTypeWithoutReference(table, branch_type));
	};
	auto branchIsMemberObjectPointer = [&](TypeId type) {
		return type && requireFrontendContext().canonicalTypes().node(type).kind == CanonicalTypeKind::MemberObjectPointer;
	};
	const TypeId true_branch_type = normalizedBranchType(ternaryNode.true_expr());
	const TypeId false_branch_type = normalizedBranchType(ternaryNode.false_expr());
	const bool true_branch_is_member_object_pointer = branchIsMemberObjectPointer(true_branch_type);
	const bool false_branch_is_member_object_pointer = branchIsMemberObjectPointer(false_branch_type);
	bool member_object_pointer_branches_convert = false;
	if (true_branch_is_member_object_pointer && false_branch_is_member_object_pointer) {
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		const std::optional<ConversionPlan> true_to_false = tryBuildCanonicalMemberPointerConversionPlan(table, true_branch_type, false_branch_type);
		const std::optional<ConversionPlan> false_to_true = tryBuildCanonicalMemberPointerConversionPlan(table, false_branch_type, true_branch_type);
		member_object_pointer_branches_convert = true_branch_type == false_branch_type || (true_to_false.has_value() && true_to_false->is_valid) ||
			(false_to_true.has_value() && false_to_true->is_valid);
	}
	auto branchIsNullPointer = [&](const ASTNode& branch) {
		if (isIntegerLiteralZeroNullPointerConstant(branch)) {
			return true;
		}
		const std::optional<TypeSpecifierNode> branch_type = sema_.getExpressionType(branch);
		return branch_type.has_value() && branch_type->category() == TypeCategory::Nullptr;
	};
	const bool true_branch_is_null_pointer = branchIsNullPointer(ternaryNode.true_expr());
	const bool false_branch_is_null_pointer = branchIsNullPointer(ternaryNode.false_expr());
	const bool ternary_member_object_pointer_result = (true_branch_is_member_object_pointer && (member_object_pointer_branches_convert ||
		false_branch_is_null_pointer)) || (false_branch_is_member_object_pointer && (member_object_pointer_branches_convert || true_branch_is_null_pointer));
	bool result_is_function_designator = false;
	if (context != ExpressionContext::LValueAddress && exact_ternary_result_type.has_value()) {
		common_cat = exact_ternary_result_type->category();
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		CanonicalTypeTransaction transaction(table);
		const CanonicalTypeImport imported = importCanonicalType(table, *exact_ternary_result_type);
		if (imported.status == CanonicalTypeImportStatus::Invalid) {
			throw InternalError("Conditional expression has an invalid canonical result type");
		}
		if (imported.status == CanonicalTypeImportStatus::Supported) {
			const TypeId result_type = stripCanonicalTopCv(table, canonicalTypeWithoutReference(table, imported.type)).first;
			const CanonicalTypeNode result_node = table.node(result_type);
			result_is_function_designator = result_node.kind == CanonicalTypeKind::Function;
			const bool result_is_function_pointer = result_node.kind == CanonicalTypeKind::Pointer &&
				table.node(result_node.child).kind == CanonicalTypeKind::Function;
			if (result_is_function_designator || result_is_function_pointer) {
				// A function address keeps its pointer representation even when
				// materialized syntax carries the function's return category.
				common_cat = TypeCategory::FunctionPointer;
			}
		}
	}
	if (sema_normalized_current_function_ &&
		!exact_ternary_result_type.has_value()) {
		throw InternalError(
			"Sema-normalized ternary expression missing exact result type" +
			formatTokenLocationSuffix(ternaryNode.get_token()) + " in '" +
			std::string(getCurrentFunctionName()) + "'");
	}
	// Check sema annotations: if either branch has a conversion annotation, that
	// tells us the target (common) type.
	if (common_cat == TypeCategory::Invalid) {
		TypeCategory true_cat = getSemaAnnotatedTargetType(ternaryNode.true_expr());
		TypeCategory false_cat = getSemaAnnotatedTargetType(ternaryNode.false_expr());
		if (true_cat != TypeCategory::Invalid)
			common_cat = true_cat;
		else if (false_cat != TypeCategory::Invalid)
			common_cat = false_cat;
	}
	// Fallback: use sema-backed expression types when no explicit conversion
	// annotation was recorded for either branch.
	if (common_cat == TypeCategory::Invalid) {
		TypeSpecifierQueryResult true_type_query =
			sema_.parserSemanticServices().getExpressionTypeQuery(ternaryNode.true_expr());
		TypeSpecifierQueryResult false_type_query =
			sema_.parserSemanticServices().getExpressionTypeQuery(ternaryNode.false_expr());
		if (sema_normalized_current_function_ &&
			(true_type_query.state == TypeSpecifierQueryResult::State::NotYetAnalyzed ||
			 false_type_query.state == TypeSpecifierQueryResult::State::NotYetAnalyzed)) {
			throw InternalError("Normalized ternary branch type query remained NotYetAnalyzed");
		}
		std::optional<TypeSpecifierNode> true_ts =
			true_type_query.state == TypeSpecifierQueryResult::State::Available
				? true_type_query.type
				: std::nullopt;
		std::optional<TypeSpecifierNode> false_ts =
			false_type_query.state == TypeSpecifierQueryResult::State::Available
				? false_type_query.type
				: std::nullopt;
		if (true_ts.has_value() && false_ts.has_value())
			common_cat = get_common_type(true_ts->category(), false_ts->category());
	}
	// All sema-based paths (annotation, expression type lookup) have been exhausted.
	// If common_cat is still Invalid, sema failed to record enough type information.
	if (common_cat == TypeCategory::Invalid) {
		throw InternalError("Ternary expression: sema did not provide a common result type (checked annotation, sema expression types)");
	}
	if (ternary_member_object_pointer_result) {
		common_cat = TypeCategory::MemberObjectPointer;
	}

	// Evaluate true expression
	ExprResult true_result = visitExpressionNode(ternaryNode.true_expr().as<ExpressionNode>(), context);
	if (context == ExpressionContext::LValueAddress) {
		true_result = materializeAddressResult(
			ternaryNode.true_expr().as<ExpressionNode>(),
			std::move(true_result),
			ternaryNode.get_token());
	}

	// Finalize common_cat for legacy non-normalized bodies if sema and parser
	// inference both failed. Normalized ternaries must already have sema's exact
	// result type above.
	if (context != ExpressionContext::LValueAddress &&
		common_cat == TypeCategory::Invalid)
		common_cat = true_result.category();
	TypeCategory common_type = context == ExpressionContext::LValueAddress
		? true_result.category()
		: common_cat;
	PointerDepth result_pointer_depth = exact_ternary_result_type.has_value()
		? PointerDepth{static_cast<int>(exact_ternary_result_type->pointer_depth())}
		: PointerDepth{};
	if (ternary_member_object_pointer_result && context != ExpressionContext::LValueAddress) {
		result_pointer_depth = PointerDepth{};
	}

	// C++20 [expr.cond]/3: an array operand of a conditional expression decays
	// to a pointer before the common type is chosen. Sema annotates each array
	// branch with ArrayToPointer; materialize the address so the branch
	// assignment stores the decayed pointer instead of copying the array
	// object's bytes (which is what happened for an ordered pointer-to-array
	// dereference whose elements are all null).
	auto applyAnnotatedArrayDecay = [&](const ASTNode& branch_node, ExprResult& branch_result) -> bool {
		if (context == ExpressionContext::LValueAddress || !branch_node.is<ExpressionNode>())
			return false;
		const auto slot = sema_.getSlot(branch_node);
		if (!slot.has_value() || !slot->has_cast())
			return false;
		const ImplicitCastInfo& ci = sema_.castInfoTable()[slot->cast_info_index.value - 1];
		if (ci.cast_kind != StandardConversionKind::ArrayToPointer)
			return false;
		// Identifier-backed arrays still name the object, so emit its address.
		// TempVar-backed arrays (global loads, ordered pointer-to-array
		// dereferences) already carry the runtime address.
		if (std::holds_alternative<StringHandle>(branch_result.value) ||
			std::holds_alternative<LocalVarId>(branch_result.value)) {
			branch_result = materializeAddressResult(
				branch_node.as<ExpressionNode>(),
				std::move(branch_result),
				ternaryNode.get_token());
		}
		branch_result.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
		branch_result.pointer_depth = result_pointer_depth;
		// Mark the branch value as an address. Besides being accurate, this keeps
		// the branch assignment from propagating address-only metadata onto the
		// shared result temp: the second branch would otherwise read that temp as
		// a reference and store through the first branch's address.
		branch_result.storage = ValueStorage::ContainsAddress;
		return true;
	};

	// Convert true result to common type if needed.
	// NOTE: sema annotations were already consumed above when determining common_type
	// via getSemaAnnotatedTargetType. The actual conversion uses common_type directly;
	// there is no need to re-query the annotation here since both paths would produce
	// the same generateTypeConversion call (sema_target == common_type by construction).
	auto mergeBranchToCommonType = [&](ExprResult& branch_result, bool branch_is_member_object_pointer, bool branch_is_null_pointer) {
		if (context == ExpressionContext::LValueAddress || branch_result.typeEnum() == common_type) {
			return;
		}
		if (ternary_member_object_pointer_result && branch_is_member_object_pointer) {
			// The branch value already is the member offset; only its flat
			// pointee projection needs to become the member-pointer category.
			branch_result.type_index = branch_result.type_index.withCategory(TypeCategory::MemberObjectPointer);
			branch_result.ir_type = IrType::MemberObjectPointer;
			return;
		}
		if (ternary_member_object_pointer_result && branch_is_null_pointer) {
			branch_result = generateTypeConversion(branch_result, TypeCategory::Nullptr, TypeCategory::MemberObjectPointer, ternaryNode.get_token());
			return;
		}
		branch_result = generateTypeConversion(branch_result, branch_result.category(), common_type, ternaryNode.get_token());
	};
	mergeBranchToCommonType(true_result, true_branch_is_member_object_pointer, true_branch_is_null_pointer);
	const bool true_branch_decayed = applyAnnotatedArrayDecay(ternaryNode.true_expr(), true_result);

	int result_size = 0;
	if (context == ExpressionContext::LValueAddress) {
		result_size = true_result.size_in_bits.value;
	} else if (result_is_function_designator) {
		result_size = POINTER_SIZE_BITS;
	} else if (exact_ternary_result_type.has_value()) {
		result_size = getTypeSpecSizeBits(*exact_ternary_result_type);
	} else {
		result_size = get_type_size_bits(common_type);
		if (result_size == 0)
			result_size = true_result.size_in_bits.value;
	}

	// Build the LHS (destination slot) TypedValue for a branch assignment.
	// For LValueAddress context, the slot is always a pointer-sized unsigned integer.
	// For normal context, it uses the common_type category and result_size.
	auto makeBranchLhs = [&](IrValue dest_value) {
		if (context == ExpressionContext::LValueAddress) {
			return makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{POINTER_SIZE_BITS}, dest_value);
		}
		TypedValue lhs;
		lhs.setType(common_type);
		lhs.size_in_bits = SizeInBits{result_size};
		lhs.value = dest_value;
		return lhs;
	};

	// Build the RHS (source value) TypedValue for a branch assignment.
	// For LValueAddress context, the value is a pointer-sized address.
	// For normal context, use toTypedValue to preserve all metadata (pointer_depth,
	// ir_type, ref_qualifier, etc.) from the branch ExprResult.
	auto makeBranchRhs = [&](const ExprResult& branch_result) {
		if (context == ExpressionContext::LValueAddress) {
			return withStorage(
				makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{POINTER_SIZE_BITS}, toIrValue(branch_result.value)),
				ValueStorage::ContainsAddress);
		}
		return toTypedValue(branch_result);
	};

	// Create result variable to hold the final value
	TempVar result_var = var_counter.next();

	// Assign true_expr result to result variable
	AssignmentOp assign_true_op;
	assign_true_op.result = result_var;
	assign_true_op.lhs = makeBranchLhs(IrValue(result_var));
	assign_true_op.rhs = makeBranchRhs(true_result);
	assign_true_op.dereference_rhs_references = context != ExpressionContext::LValueAddress && !true_branch_decayed;
	ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_true_op), ternaryNode.get_token()));

	// Unconditional branch to end
	ir_.addInstruction(IrInstruction(IrOpcode::Branch, BranchOp{.target_label = end_label}, ternaryNode.get_token()));

	// False branch label
	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = false_label}, ternaryNode.get_token()));

	// Evaluate false expression
	ExprResult false_result = visitExpressionNode(ternaryNode.false_expr().as<ExpressionNode>(), context);
	if (context == ExpressionContext::LValueAddress) {
		false_result = materializeAddressResult(
			ternaryNode.false_expr().as<ExpressionNode>(),
			std::move(false_result),
			ternaryNode.get_token());
	}

	// Convert false result to common type if needed (same reasoning as true branch above).
	mergeBranchToCommonType(false_result, false_branch_is_member_object_pointer, false_branch_is_null_pointer);
	const bool false_branch_decayed = applyAnnotatedArrayDecay(ternaryNode.false_expr(), false_result);

	// Assign false_expr result to result variable
	AssignmentOp assign_false_op;
	assign_false_op.result = result_var;
	assign_false_op.lhs = makeBranchLhs(IrValue(result_var));
	assign_false_op.rhs = makeBranchRhs(false_result);
	assign_false_op.dereference_rhs_references = context != ExpressionContext::LValueAddress && !false_branch_decayed;
	ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_false_op), ternaryNode.get_token()));

	// End label (merge point)
	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = end_label}, ternaryNode.get_token()));

	if (context == ExpressionContext::LValueAddress) {
		ValueCategory value_category = ValueCategory::LValue;
		auto branchIsXValue = [&](const ExprResult& branch_result) {
			if (const auto* temp_var = std::get_if<TempVar>(&branch_result.value)) {
				return getTempVarMetadata(*temp_var).category == ValueCategory::XValue;
			}
			return false;
		};
		if (branchIsXValue(true_result) || branchIsXValue(false_result)) {
			value_category = ValueCategory::XValue;
		}
		setTempVarMetadata(
			result_var,
			TempVarMetadata::makeAddressOnly(
				selectResultTypeIndex(common_type, true_result, &false_result),
				SizeInBits{result_size},
				value_category));
	}

	// Return the result variable
	return makeExprResult(
		selectResultTypeIndex(common_type, true_result, &false_result),
		SizeInBits{result_size},
		IrOperand{result_var},
		result_pointer_depth,
		context == ExpressionContext::LValueAddress
			? ValueStorage::ContainsAddress
			: ValueStorage::ContainsData);
}

ExprResult AstToIr::generateLogicalOperatorIr(const BinaryOperatorNode& binaryOperatorNode) {
	static size_t logical_counter = 0;
	const Token token = binaryOperatorNode.get_token();
	const bool is_and = binaryOperatorNode.op() == "&&";
	const StringHandle short_label = StringTable::createStringHandle(StringBuilder().append("logical_short_").append(logical_counter));
	const StringHandle rhs_label = StringTable::createStringHandle(StringBuilder().append("logical_rhs_").append(logical_counter));
	const StringHandle end_label = StringTable::createStringHandle(StringBuilder().append("logical_end_").append(logical_counter));
	++logical_counter;

	ExprResult lhs_result = visitExpressionNode(binaryOperatorNode.get_lhs().as<ExpressionNode>(), ExpressionContext::Load);
	lhs_result = applyConditionBoolConversion(std::move(lhs_result), binaryOperatorNode.get_lhs(), token);
	TempVar result_var = var_counter.next();

	const StringHandle true_label = is_and ? rhs_label : short_label;
	const StringHandle false_label = is_and ? short_label : rhs_label;
	CondBranchOp branch;
	branch.condition = toTypedValue(lhs_result);
	branch.label_true = true_label;
	branch.label_false = false_label;
	ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, std::move(branch), token));

	auto emitShortAssignment = [&]() {
		AssignmentOp short_assignment;
		short_assignment.result = result_var;
		short_assignment.lhs = makeTypedValue(TypeCategory::Bool, SizeInBits{8}, IrValue(result_var));
		short_assignment.rhs = makeTypedValue(TypeCategory::Bool, SizeInBits{8}, static_cast<unsigned long long>(is_and ? 0 : 1));
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(short_assignment), token));
	};
	auto emitRhsAssignment = [&]() {
		ExprResult rhs_result = visitExpressionNode(binaryOperatorNode.get_rhs().as<ExpressionNode>(), ExpressionContext::Load);
		rhs_result = applyConditionBoolConversion(std::move(rhs_result), binaryOperatorNode.get_rhs(), token);
		AssignmentOp rhs_assignment;
		rhs_assignment.result = result_var;
		rhs_assignment.lhs = makeTypedValue(TypeCategory::Bool, SizeInBits{8}, IrValue(result_var));
		rhs_assignment.rhs = makeTypedValue(TypeCategory::Bool, SizeInBits{8}, toIrValue(rhs_result.value));
		rhs_assignment.dereference_rhs_references = false;
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(rhs_assignment), token));
	};

	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = true_label}, token));
	if (is_and) {
		emitRhsAssignment();
	} else {
		emitShortAssignment();
	}
	ir_.addInstruction(IrInstruction(IrOpcode::Branch, BranchOp{.target_label = end_label}, token));

	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = false_label}, token));
	if (is_and) {
		emitShortAssignment();
	} else {
		emitRhsAssignment();
	}

	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = end_label}, token));
	return makeExprResult(nativeTypeIndex(TypeCategory::Bool), SizeInBits{8}, IrOperand{result_var}, PointerDepth{}, ValueStorage::ContainsData);
}

ExprResult AstToIr::generateBinaryOperatorIr(const BinaryOperatorNode& binaryOperatorNode, const ExpressionNode& expression_node) {
	const auto& op = binaryOperatorNode.op();

	// Special handling for comma operator
	// The comma operator evaluates both operands left-to-right and returns the right operand
	if (op == "," && !binaryOperatorNode.has_resolved_member_operator_overload() &&
		!binaryOperatorNode.has_resolved_free_function_operator_overload()) {
		// Generate IR for the left-hand side (evaluate for side effects, discard result)
		visitExpressionNode(binaryOperatorNode.get_lhs().as<ExpressionNode>());

		// Generate IR for the right-hand side (this is the result)
		ExprResult rhsExprResult = visitExpressionNode(binaryOperatorNode.get_rhs().as<ExpressionNode>());

		// Return the right-hand side result
		return rhsExprResult;
	}

	// Logical AND/OR are built-in control-flow operators: the right operand must
	// not be evaluated when the left operand already determines the result.
	if (op == "&&" || op == "||") {
		return generateLogicalOperatorIr(binaryOperatorNode);
	}

	// Operand conversion facts published by sema for this expression. Lowering
	// consumes them instead of re-deriving [expr.arith.conv]/[expr.shift].
	const std::optional<SemanticBinaryOperationFacts> published_binary_facts =
		sema_.getPublishedBinaryOperationFacts(expression_node);
	auto publishedFactCategory = [&](CanonicalTypeId type_id) {
		return sema_.typeContext().get(type_id).category();
	};

	// Special handling for assignment to array subscript or member access
	// Use LValueAddress context to avoid redundant Load instructions
	if (op == "=" && binaryOperatorNode.get_lhs().is<ExpressionNode>()) {
		const ExpressionNode& lhs_expr = binaryOperatorNode.get_lhs().as<ExpressionNode>();

		// Check if LHS is an array subscript or member access (lvalue expressions)
		if (std::holds_alternative<ArraySubscriptNode>(lhs_expr) ||
			std::holds_alternative<MemberAccessNode>(lhs_expr)) {

			// Evaluate LHS with LValueAddress context (no Load instruction)
			ExprResult lhsExprResult = visitExpressionNode(lhs_expr, ExpressionContext::LValueAddress);

			// Safety check: if LHS evaluation failed or returned invalid size, fall through to legacy code
			int lhs_size = lhsExprResult.size_in_bits.value;
			bool use_unified_handler = lhs_size > 0;
			if (use_unified_handler && lhs_size > 1024) {
				FLASH_LOG(Codegen, Info, "Unified handler skipped: invalid size (", lhs_size, ")");
				use_unified_handler = false; // Invalid size, use legacy code
			}

			if (use_unified_handler) {
				// Evaluate RHS normally (Load context)
				ExprResult rhsExprResult = visitExpressionNode(binaryOperatorNode.get_rhs().as<ExpressionNode>());

				// Try to handle assignment using unified lvalue metadata handler
				if (handleLValueAssignment(lhsExprResult, rhsExprResult, binaryOperatorNode.get_token())) {
					// Assignment was handled successfully via metadata
					FLASH_LOG(Codegen, Info, "Unified handler SUCCESS for array/member assignment");
					return rhsExprResult;
				}

				// If metadata handler didn't work, fall through to legacy code
				// This shouldn't happen with proper metadata, but provides a safety net
				FLASH_LOG(Codegen, Info, "Unified handler returned false, falling through to legacy code");
			}
			// If use_unified_handler is false, fall through to legacy handlers below
		}
	}

	// Special handling for assignment to member variables in member functions
	// Now that implicit member access is marked with lvalue metadata, use unified handler
	if (op == "=" && binaryOperatorNode.get_lhs().is<ExpressionNode>() && current_struct_name_.isValid()) {
		const ExpressionNode& lhs_expr = binaryOperatorNode.get_lhs().as<ExpressionNode>();
		if (std::holds_alternative<IdentifierNode>(lhs_expr)) {
			const IdentifierNode& lhs_ident = std::get<IdentifierNode>(lhs_expr);
			std::string_view lhs_name = lhs_ident.name();

			// Check if this is a member variable of the current struct
			auto type_it = getTypesByNameMap().find(current_struct_name_);
			if (type_it != getTypesByNameMap().end() && type_it->second->isStruct()) {
				TypeIndex struct_type_index = type_it->second->type_index_;
				auto member_result = FlashCpp::gLazyMemberResolver.resolve(struct_type_index, StringTable::getOrInternStringHandle(std::string(lhs_name)));
				if (member_result) {
					// This is an assignment to a member variable: member = value
					// Handle via unified handler (identifiers are now marked as lvalues)
					ExprResult lhsExprResult = visitExpressionNode(lhs_expr);
					ExprResult rhsExprResult = visitExpressionNode(binaryOperatorNode.get_rhs().as<ExpressionNode>());

					// Handle assignment using unified lvalue metadata handler
					if (handleLValueAssignment(lhsExprResult, rhsExprResult, binaryOperatorNode.get_token())) {
						// Assignment was handled successfully via metadata
						FLASH_LOG(Codegen, Debug, "Unified handler SUCCESS for implicit member assignment (", lhs_name, ")");
						return rhsExprResult;
					}

					// This shouldn't happen with proper metadata, but log for debugging
					FLASH_LOG(Codegen, Error, "Unified handler unexpectedly failed for implicit member assignment: ", lhs_name);
					return makeExprResult(nativeTypeIndex(TypeCategory::Int), SizeInBits{32}, IrOperand{TempVar{0}}, PointerDepth{}, ValueStorage::ContainsData);
				}
			}
		}
	}

	// Captured-by-reference assignment.
	// Explicit [&x] captures have CapturedByRef binding set at parse time.
	// Capture-all [&] variables keep Local binding but appear in current_lambda_context_.capture_kinds.
	if (op == "=" && binaryOperatorNode.get_lhs().is<ExpressionNode>()) {
		const ExpressionNode& lhs_expr = binaryOperatorNode.get_lhs().as<ExpressionNode>();
		if (std::holds_alternative<IdentifierNode>(lhs_expr)) {
			const IdentifierNode& lhs_ident = std::get<IdentifierNode>(lhs_expr);
			bool is_captured_by_ref = (lhs_ident.binding() == IdentifierBinding::CapturedByRef);
			if (!is_captured_by_ref && current_lambda_context_.isActive()) {
				StringHandle lhs_name_str = StringTable::getOrInternStringHandle(lhs_ident.name());
				auto capture_it = current_lambda_context_.captures.find(lhs_name_str);
				if (capture_it != current_lambda_context_.captures.end()) {
					auto kind_it = current_lambda_context_.capture_kinds.find(lhs_name_str);
					is_captured_by_ref = (kind_it != current_lambda_context_.capture_kinds.end() &&
										  kind_it->second == LambdaCaptureNode::CaptureKind::ByReference);
				}
			}
			if (is_captured_by_ref) {
				std::string_view lhs_name = lhs_ident.name();
				ExprResult lhsExprResult = visitExpressionNode(lhs_expr);
				ExprResult rhsExprResult = visitExpressionNode(binaryOperatorNode.get_rhs().as<ExpressionNode>());
				if (handleLValueAssignment(lhsExprResult, rhsExprResult, binaryOperatorNode.get_token())) {
					FLASH_LOG(Codegen, Debug, "Unified handler SUCCESS for captured-by-reference assignment (", lhs_name, ")");
					return rhsExprResult;
				}
				FLASH_LOG(Codegen, Error, "Unified handler unexpectedly failed for captured-by-reference assignment: ", lhs_name);
				return makeExprResult(nativeTypeIndex(TypeCategory::Int), SizeInBits{32}, IrOperand{TempVar{0}}, PointerDepth{}, ValueStorage::ContainsData);
			}
		}
	}

	// Special handling for function pointer assignment
	if (op == "=" && binaryOperatorNode.get_lhs().is<ExpressionNode>()) {
		const ExpressionNode& lhs_expr = binaryOperatorNode.get_lhs().as<ExpressionNode>();
		if (std::holds_alternative<IdentifierNode>(lhs_expr)) {
			const IdentifierNode& lhs_ident = std::get<IdentifierNode>(lhs_expr);
			std::string_view lhs_name = lhs_ident.name();

			// Look up the LHS in the symbol table
			const std::optional<ASTNode> lhs_symbol = symbol_table.lookup(lhs_name);
			if (lhs_symbol.has_value() && lhs_symbol->is<DeclarationNode>()) {
				const auto& lhs_decl = lhs_symbol->as<DeclarationNode>();
				const auto& lhs_type = lhs_decl.type_specifier_node();

				// Check if LHS is a function pointer
				if (lhs_type.is_function_pointer()) {
					// This is a function pointer assignment
					// Generate IR for the RHS (which should be a function address)
					ExprResult rhs_result = visitExpressionNode(binaryOperatorNode.get_rhs().as<ExpressionNode>());
					if (auto decayed = tryDecayLambdaClosureToFunctionPointer(rhs_result, lhs_type, binaryOperatorNode.get_token())) {
						rhs_result = *decayed;
					}

					// Generate Assignment IR using typed payload
					TempVar result_var = var_counter.next();
					AssignmentOp assign_op;
					assign_op.result = result_var;
					assign_op.lhs.setType(lhs_type.category());
					assign_op.lhs.size_in_bits = SizeInBits{lhs_type.size_in_bits()};
					assign_op.lhs.value = StringTable::getOrInternStringHandle(lhs_name);
					assign_op.rhs = toTypedValue(rhs_result);
					ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), binaryOperatorNode.get_token()));

					// Return the result
					return makeExprResult(nativeTypeIndex(lhs_type.type()), SizeInBits{static_cast<int>(lhs_type.size_in_bits())}, IrOperand{result_var}, PointerDepth{}, ValueStorage::ContainsData);
				}
			}
		}
	}

	// Helper: prefer sema annotation over local policy for operand conversions on global/static paths.
	// Returns true and applies the conversion when a non-struct sema slot exists for the node.
	// When expected_target is valid (not Invalid), the annotation's target type must match; otherwise
	// the helper returns false so the caller's fallback policy runs instead.
	auto tryGlobalSemaConv = [&](ExprResult& expr, const ASTNode& node, TypeCategory expected_cat = TypeCategory::Invalid) -> bool {
		if (!node.is<ExpressionNode>())
			return false;
		const auto slot = sema_.getSlot(node);
		if (!slot.has_value() || !slot->has_cast())
			return false;
		const ImplicitCastInfo& ci = sema_.castInfoTable()[slot->cast_info_index.value - 1];
		TypeCategory from_t = sema_.typeContext().get(ci.source_type_id).category();
		const TypeCategory to_t = sema_.typeContext().get(ci.target_type_id).category();
		// [conv.bool]: the cast kind is authoritative, so a struct-pointer
		// source (indistinguishable from a struct object by operand metadata)
		// is still zero-tested instead of falling through the Struct guards.
		if (ci.cast_kind == StandardConversionKind::BooleanConversion) {
			expr = generateTypeConversion(
				expr, from_t, to_t, ci.cast_kind, binaryOperatorNode.get_token());
			return true;
		}
		if (ci.cast_kind == StandardConversionKind::UserDefined && from_t == TypeCategory::Struct) {
			if (ci.selected_conversion_function == nullptr) {
				if (to_t == TypeCategory::Struct && ci.selected_constructor != nullptr)
					return false;
				throw InternalError("Sema must annotate assignment conversion with its selected conversion operator");
			}
			const CanonicalTypeDesc& source_desc =
				sema_.typeContext().get(ci.source_type_id);
			const TypeInfo* const source_type_info =
				tryGetTypeInfo(source_desc.type_index);
			if (source_type_info == nullptr) {
				throw InternalError(
					"Sema-selected conversion operator source type is unavailable during assignment lowering");
			}
			if (auto result = emitSemaSelectedConversionOperatorCall(
					expr, *source_type_info, ci, to_t, binaryOperatorNode.get_token(), ExpressionContext::Load)) {
				expr = *result;
				return true;
			}
			throw InternalError(
				"Sema-selected conversion operator failed to lower an assignment conversion");
		}
		if (from_t == TypeCategory::Struct || to_t == TypeCategory::Struct)
			return false;
		if (expected_cat != TypeCategory::Invalid && to_t != expected_cat)
			return false;
		if (ci.cast_kind == StandardConversionKind::ArrayToPointer) {
			if (std::holds_alternative<StringHandle>(expr.value) ||
				std::holds_alternative<LocalVarId>(expr.value)) {
				int element_size_bits = get_type_size_bits(from_t);
				if (element_size_bits <= 0) {
					element_size_bits = expr.size_in_bits.value > 0 ? expr.size_in_bits.value : 32;
				}
				TempVar addr_var = emitAddressOf(
					from_t,
					element_size_bits,
					toIrValue(expr.value),
					binaryOperatorNode.get_token());
				expr = makeExprResult(
					TypeIndex{}.withCategory(to_t),
					SizeInBits{POINTER_SIZE_BITS},
					IrOperand{addr_var},
					PointerDepth{1},
					ValueStorage::ContainsData);
				return true;
			}
			return false;
		}
		// Defensive: sema source type should match the expression's runtime type.
		// Exception: sema may annotate as Enum while codegen resolves enum
		// constants to their underlying type early (via tryMakeEnumeratorConstantExpr).
		if (from_t != expr.typeEnum()) {
			if (from_t == TypeCategory::Enum)
				from_t = expr.typeEnum();
			else
				throw InternalError("sema annotation source type does not match expr.type");
		}
		expr = generateTypeConversion(expr, from_t, to_t, binaryOperatorNode.get_token());
		return true;
	};

	auto makeGlobalAssignmentResultLValue = [&](const GlobalStaticBindingInfo& binding) -> ExprResult {
		TempVar result_temp = var_counter.next();
		GlobalLoadOp load_op;
		load_op.result.setType(binding.type_index.category());
		load_op.result.ir_type = toIrType(binding.bindingType());
		load_op.result.size_in_bits = binding.size_in_bits;
		load_op.result.value = result_temp;
		load_op.global_name = binding.store_name;
		ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(load_op), binaryOperatorNode.get_token()));

		setTempVarMetadata(result_temp, TempVarMetadata::makeLValue(
											LValueInfo(LValueInfo::Kind::Global, binding.store_name, 0),
											binding.type_index.category(), binding.size_in_bits.value));

		return makeExprResult(nativeTypeIndex(binding.bindingType()), binding.size_in_bits, IrOperand{result_temp}, PointerDepth{}, ValueStorage::ContainsData);
	};

	auto tryGetGlobalLValueName = [&](const ExprResult& expr_result) -> std::optional<StringHandle> {
		const auto* temp_var = std::get_if<TempVar>(&expr_result.value);
		if (!temp_var) {
			return std::nullopt;
		}
		if (auto lvalue_info = getTempVarLValueInfo(*temp_var);
			lvalue_info.has_value() &&
			lvalue_info->kind == LValueInfo::Kind::Global &&
			std::holds_alternative<StringHandle>(lvalue_info->base)) {
			return std::get<StringHandle>(lvalue_info->base);
		}
		return std::nullopt;
	};

	// Special handling for global variable and static local variable assignment
	if (op == "=" && binaryOperatorNode.get_lhs().is<ExpressionNode>()) {
		const ExpressionNode& lhs_expr = binaryOperatorNode.get_lhs().as<ExpressionNode>();
		if (std::holds_alternative<IdentifierNode>(lhs_expr)) {
			const IdentifierNode& lhs_ident = std::get<IdentifierNode>(lhs_expr);
			const auto gsi = resolveGlobalOrStaticBinding(lhs_ident);

			if (gsi.is_global_or_static && !gsi.is_reference && (gsi.is_pointer_like || !isIrStructType(toIrType(gsi.bindingType())))) {
				// This is a global variable or static local assignment - generate GlobalStore instruction
				// Generate IR for the RHS
				ExprResult rhsExprResult = visitExpressionNode(binaryOperatorNode.get_rhs().as<ExpressionNode>());

				// C++20 [expr.ass]: convert RHS to LHS type if they differ.
				// Phase 15: sema should annotate global/static assignment conversions.
				if (!tryGlobalSemaConv(rhsExprResult, binaryOperatorNode.get_rhs(), gsi.type_index.category()) &&
					rhsExprResult.typeEnum() != gsi.bindingType() && gsi.type_index.category() != TypeCategory::Void) {
					if (sema_normalized_current_function_ &&
						is_standard_arithmetic_type(rhsExprResult.typeEnum()) &&
						is_standard_arithmetic_type(gsi.type_index.category()))
						throw InternalError(std::string("Phase 15: sema missed global/static assignment (") + std::string(getTypeName(rhsExprResult.typeEnum())) + " -> " + std::string(getTypeName(gsi.bindingType())) + ")");
					rhsExprResult = generateTypeConversion(rhsExprResult, rhsExprResult.category(), gsi.type_index.category(), binaryOperatorNode.get_token());
				}

				// Materialize the final assigned value into a stack temp before GlobalStore.
				// This mirrors the compound-assignment path and avoids backend register-tracking
				// gaps when the RHS comes from a conversion result that only lives in a register.
				TempVar store_temp = var_counter.next();
				AssignmentOp assign_op;
				assign_op.result = store_temp;
				assign_op.lhs.setType(gsi.type_index.category());
				assign_op.lhs.size_in_bits = gsi.size_in_bits;
				assign_op.lhs.value = store_temp;
				assign_op.rhs = toTypedValue(rhsExprResult);
				ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), binaryOperatorNode.get_token()));

				std::vector<IrOperand> store_operands;
				store_operands.emplace_back(gsi.store_name);
				store_operands.emplace_back(store_temp);

				ir_.addInstruction(IrOpcode::GlobalStore, std::move(store_operands), binaryOperatorNode.get_token());

				// C++20 [expr.ass]/3: the result is an lvalue referring to the left operand.
				return makeGlobalAssignmentResultLValue(gsi);
			}
		}
	}

	// Special handling for compound assignment to global/static local variables
	// (e.g., static int n = 0; n += 21;)
	if (isCompoundAssignmentOp(op) &&
		!binaryOperatorNode.has_resolved_operator_overload() &&
		binaryOperatorNode.get_lhs().is<ExpressionNode>()) {
		const ExpressionNode& lhs_expr = binaryOperatorNode.get_lhs().as<ExpressionNode>();
		if (std::holds_alternative<IdentifierNode>(lhs_expr)) {
			const IdentifierNode& lhs_ident = std::get<IdentifierNode>(lhs_expr);
			const auto gsi = resolveGlobalOrStaticBinding(lhs_ident);

			if (gsi.is_global_or_static && !gsi.is_reference && gsi.type_index.category() != TypeCategory::Void && gsi.size_in_bits.is_set()) {
				// Load current value from global
				TempVar loaded = var_counter.next();
				GlobalLoadOp load_op;
				load_op.result.setType(gsi.type_index.category());
				load_op.result.ir_type = toIrType(gsi.bindingType());
				load_op.result.size_in_bits = gsi.size_in_bits;
				load_op.result.value = loaded;
				load_op.global_name = gsi.store_name;
				ir_.addInstruction(IrInstruction(IrOpcode::GlobalLoad, std::move(load_op), binaryOperatorNode.get_token()));

				// Evaluate RHS
				ExprResult rhs_result = visitExpressionNode(binaryOperatorNode.get_rhs().as<ExpressionNode>());

				// Map compound op to arithmetic opcode
				const auto base_opcode = compoundOpToBaseOpcode(op);
				if (!base_opcode.has_value()) {
					FLASH_LOG(Codegen, Error, "Unsupported compound assignment operator for global: ", op);
					return ExprResult{};
				}

				// C++20 [expr.shift]: shift operands undergo independent integral promotions,
				// NOT usual arithmetic conversions. The result type is the promoted LHS type.
				// All other operators use usual arithmetic conversions per [expr.ass]/7.
				const bool is_shift_op = (op == "<<=" || op == ">>=");
				// C++20 [expr.shift]: the operands undergo independent integral
				// promotions, which sema publishes separately from the operation type.
				if (is_shift_op &&
					!binaryOperatorNode.has_resolved_operator_overload() &&
					is_standard_arithmetic_type(gsi.type_index.category()) &&
					is_standard_arithmetic_type(rhs_result.category()) &&
					(is_floating_point_type(gsi.type_index.category()) ||
					 is_floating_point_type(rhs_result.category()))) {
					throwFloatingPointShiftDiagnostic(*context_, binaryOperatorNode.get_token(), op);
				}
				if (!published_binary_facts.has_value() || !published_binary_facts->operand_common_type) {
					throw InternalError(std::string(StringBuilder()
						.append("sema did not publish the global compound assignment operand type for "sv)
						.append(op)
						.commit()));
				}
				const TypeCategory commonType = publishedFactCategory(published_binary_facts->operand_common_type);
				if (is_shift_op && !published_binary_facts->rhs_conversion_type) {
					throw InternalError(std::string(StringBuilder()
						.append("sema did not publish the global compound shift RHS promotion for "sv)
						.append(op)
						.commit()));
				}
				const TypeCategory promoted_rhs = is_shift_op
					? publishedFactCategory(published_binary_facts->rhs_conversion_type)
					: TypeCategory::Invalid;

				ExprResult lhs_operand = makeExprResult(nativeTypeIndex(gsi.type_index.category()), gsi.size_in_bits, IrOperand{loaded}, PointerDepth{}, ValueStorage::ContainsData);
				if (gsi.type_index.category() != commonType) {
					if (!tryGlobalSemaConv(lhs_operand, binaryOperatorNode.get_lhs(), commonType)) {
						if (sema_normalized_current_function_ &&
							is_standard_arithmetic_type(gsi.type_index.category()) &&
							is_standard_arithmetic_type(commonType))
							throw InternalError(std::string("Phase 15: sema missed compound assign global LHS (") + std::string(getTypeName(gsi.type_index.category())) + " -> " + std::string(getTypeName(commonType)) + ")");
						lhs_operand = generateTypeConversion(lhs_operand, gsi.type_index.category(), commonType, binaryOperatorNode.get_token());
					}
				}
				// C++20 [expr.shift]: shift RHS undergoes independent integral promotion,
				// NOT conversion to the LHS/result type. Other operators convert RHS to commonType.
				// Phase 15: prefer sema annotation; log warning on fallback.
				if (is_shift_op) {
					if (rhs_result.category() != promoted_rhs) {
						if (!tryGlobalSemaConv(rhs_result, binaryOperatorNode.get_rhs())) {
							if (sema_normalized_current_function_ &&
								is_standard_arithmetic_type(rhs_result.typeEnum()))
								throw InternalError(std::string("Phase 15: sema missed shift RHS promotion (") + std::string(getTypeName(rhs_result.typeEnum())) + " -> " + std::string(getTypeName(promoted_rhs)) + ")");
							rhs_result = generateTypeConversion(rhs_result, rhs_result.category(), promoted_rhs, binaryOperatorNode.get_token());
						}
					}
				} else if (rhs_result.category() != commonType) {
					if (!tryGlobalSemaConv(rhs_result, binaryOperatorNode.get_rhs(), commonType)) {
						if (sema_normalized_current_function_ &&
							is_standard_arithmetic_type(rhs_result.typeEnum()) &&
							is_standard_arithmetic_type(commonType))
							throw InternalError(std::string("Phase 15: sema missed compound assign global RHS (") + std::string(getTypeName(rhs_result.typeEnum())) + " -> " + std::string(getTypeName(commonType)) + ")");
						rhs_result = generateTypeConversion(rhs_result, rhs_result.category(), commonType, binaryOperatorNode.get_token());
					}
				}

				// Select the correct opcode for the common type.
				IrOpcode arith_opcode = *base_opcode;
				if (is_floating_point_type(commonType)) {
					if (arith_opcode == IrOpcode::Modulo)
						throwFloatingPointModuloDiagnostic(*context_, binaryOperatorNode.get_token(), true);
					if (arith_opcode == IrOpcode::BitwiseAnd || arith_opcode == IrOpcode::BitwiseOr || arith_opcode == IrOpcode::BitwiseXor)
						throwFloatingPointBitwiseCompoundDiagnostic(*context_, binaryOperatorNode.get_token());
					if (arith_opcode == IrOpcode::Add)
						arith_opcode = IrOpcode::FloatAdd;
					else if (arith_opcode == IrOpcode::Subtract)
						arith_opcode = IrOpcode::FloatSubtract;
					else if (arith_opcode == IrOpcode::Multiply)
						arith_opcode = IrOpcode::FloatMultiply;
					else if (arith_opcode == IrOpcode::Divide)
						arith_opcode = IrOpcode::FloatDivide;
				} else if (is_unsigned_integer_type(commonType)) {
					if (arith_opcode == IrOpcode::Divide)
						arith_opcode = IrOpcode::UnsignedDivide;
					else if (arith_opcode == IrOpcode::Modulo)
						arith_opcode = IrOpcode::UnsignedModulo;
					else if (arith_opcode == IrOpcode::ShiftRight)
						arith_opcode = IrOpcode::UnsignedShiftRight;
				}

				// Perform the operation in common type
				TempVar result_var = var_counter.next();
				BinaryOp bin_op{
					.lhs = toTypedValue(lhs_operand),
					.rhs = toTypedValue(rhs_result),
					.result = result_var,
				};
				ir_.addInstruction(IrInstruction(arith_opcode, std::move(bin_op), binaryOperatorNode.get_token()));

				// Convert result back to global's type if needed
				ExprResult op_result = makeExprResult(nativeTypeIndex(commonType), SizeInBits{get_type_size_bits(commonType)}, IrOperand{result_var}, PointerDepth{}, ValueStorage::ContainsData);
				if (commonType != gsi.type_index.category()) {
					const bool has_published_back_conversion =
						published_binary_facts.has_value() && published_binary_facts->compound_back_conversion_type;
					// Verify sema published the [expr.ass]/7 back-conversion.
					if (sema_normalized_current_function_ &&
						is_standard_arithmetic_type(commonType) &&
						(is_standard_arithmetic_type(gsi.type_index.category()) || gsi.type_index.category() == TypeCategory::Enum) &&
						!has_published_back_conversion)
						throw InternalError(std::string(StringBuilder()
							.append("sema missed global compound assign back-conversion ("sv)
							.append(getTypeName(commonType))
							.append(" -> "sv)
							.append(getTypeName(gsi.type_index.category()))
							.append(")"sv)
							.commit()));
					const TypeCategory back_conversion_type = has_published_back_conversion
						? publishedFactCategory(published_binary_facts->compound_back_conversion_type)
						: gsi.type_index.category();
					op_result = generateTypeConversion(op_result, commonType, back_conversion_type, binaryOperatorNode.get_token());
				}

				// Materialize the conversion result into a stack-flushed temporary
				// so that GlobalStore can safely read it. This works around the
				// register-tracking gap where GlobalStore reads from the stack slot
				// but generateTypeConversion may leave the result only in a register.
				// The AssignmentOp pattern (result == lhs.value == store_temp) is the
				// standard IR idiom: "allocate store_temp, then store op_result into it."
				TempVar store_temp = var_counter.next();
				{
					AssignmentOp mat;
					mat.result = store_temp;
					mat.lhs = makeTypedValue(gsi.type_index.category(), gsi.size_in_bits, IrValue{store_temp});
					mat.rhs = toTypedValue(op_result);
					ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(mat), binaryOperatorNode.get_token()));
				}

				// Store result back to global
				std::vector<IrOperand> store_operands;
				store_operands.emplace_back(gsi.store_name);
				store_operands.emplace_back(store_temp);
				ir_.addInstruction(IrOpcode::GlobalStore, std::move(store_operands), binaryOperatorNode.get_token());

				return makeGlobalAssignmentResultLValue(gsi);
			}
		}
	}

	// Special handling for compound assignment to array subscript or member access
	// Use LValueAddress context for the LHS, similar to regular assignment
	// Helper lambda to check if operator is a compound assignment
	if (isCompoundAssignmentOp(op) &&
		!binaryOperatorNode.has_resolved_operator_overload() &&
		binaryOperatorNode.get_lhs().is<ExpressionNode>()) {
		const ExpressionNode& lhs_expr = binaryOperatorNode.get_lhs().as<ExpressionNode>();

		// Check if LHS is an array subscript, member access, or pointer-to-member
		// access (lvalue expressions)
		if (std::holds_alternative<ArraySubscriptNode>(lhs_expr) ||
			std::holds_alternative<MemberAccessNode>(lhs_expr) ||
			std::holds_alternative<PointerToMemberAccessNode>(lhs_expr)) {

			// Evaluate LHS with LValueAddress context (no Load instruction)
			ExprResult lhsExprResult = visitExpressionNode(lhs_expr, ExpressionContext::LValueAddress);

			// Safety check
			int lhs_size = lhsExprResult.size_in_bits.value;
			bool use_unified_handler = lhs_size > 0;
			if (use_unified_handler && lhs_size > 1024) {
				FLASH_LOG(Codegen, Info, "Compound assignment unified handler skipped: invalid size (", lhs_size, ")");
				use_unified_handler = false;
			}

			if (use_unified_handler) {
				// Evaluate RHS normally (Load context)
				ExprResult rhsExprResult = visitExpressionNode(binaryOperatorNode.get_rhs().as<ExpressionNode>());

				// For compound assignments, we need to:
				// 1. Load the current value from the lvalue
				// 2. Perform the operation (add, subtract, etc.)
				// 3. Store the result back to the lvalue

				// Try to handle compound assignment using lvalue metadata
				if (handleLValueCompoundAssignment(lhsExprResult, rhsExprResult, binaryOperatorNode.get_token(), op, expression_node)) {
					// Compound assignment was handled successfully via metadata
					FLASH_LOG(Codegen, Info, "Unified handler SUCCESS for array/member compound assignment");
					// Return the LHS operands which contain the result type/size info
					// The actual result value is stored in the lvalue, so we return lvalue info
					return lhsExprResult;
				}

				// If metadata handler didn't work, fall through to legacy code
				FLASH_LOG(Codegen, Info, "Compound assignment unified handler returned false, falling through to legacy code");
			}
		}
	}

	// Generate IR for the left-hand side and right-hand side of the operation
	// For assignment (=), use LValueAddress context for LHS to avoid dereferencing reference parameters
	ExpressionContext lhs_context = (op == "=") ? ExpressionContext::LValueAddress : ExpressionContext::Load;
	ExprResult lhsExprResult = visitExpressionNode(binaryOperatorNode.get_lhs().as<ExpressionNode>(), lhs_context);
	ExprResult rhsExprResult = visitExpressionNode(binaryOperatorNode.get_rhs().as<ExpressionNode>());

	// A null pointer constant compared with or assigned to a data-member pointer
	// must use the all-bits-one sentinel that null member-pointer initialization
	// stores, not a raw zero offset: `&D::first` designates the member at offset
	// zero and is therefore a valid non-null pointer-to-member.
	auto operandIsMemberObjectPointer = [&](const ExprResult& operand_result, const ASTNode& operand) {
		if (operand_result.effectiveIrType() == IrType::MemberObjectPointer) {
			return true;
		}
		const TypeId operand_type = canonicalOperandStructuralTypeId(operand);
		if (!operand_type) {
			return false;
		}
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		const TypeId normalized = table.withoutTopLevelQualifiers(canonicalTypeWithoutReference(table, operand_type));
		return table.node(normalized).kind == CanonicalTypeKind::MemberObjectPointer;
	};
	bool member_object_pointer_null_assignment = false;
	if (op == "=" && operandIsMemberObjectPointer(lhsExprResult, binaryOperatorNode.get_lhs()) && isNullPointerConstantExpr(
		rhsExprResult, binaryOperatorNode.get_rhs())) {
		rhsExprResult = generateTypeConversion(rhsExprResult, TypeCategory::Nullptr, TypeCategory::MemberObjectPointer, binaryOperatorNode.get_token());
		member_object_pointer_null_assignment = true;
	}

	// C++20 [conv.array]/1 applies before binary operator candidate selection:
	// an array operand decays to a pointer to its first element. The canonical
	// step identifies that decay and its stride, so an array whose element is a
	// record is not mistaken for a class operand that needs a user-defined
	// operator before built-in pointer arithmetic can run.
	const std::optional<CanonicalArrayDecayStep> lhs_array_decay_step = canonicalArrayDecayStepForOperand(binaryOperatorNode.get_lhs());
	const std::optional<CanonicalArrayDecayStep> rhs_array_decay_step = canonicalArrayDecayStepForOperand(binaryOperatorNode.get_rhs());
	const bool lhs_operand_is_array = lhs_array_decay_step.has_value() && lhs_array_decay_step->operand_is_array;
	const bool rhs_operand_is_array = rhs_array_decay_step.has_value() && rhs_array_decay_step->operand_is_array;
	// Pointer presence comes from the canonical pointer shape, not from the flat
	// depth: a reference to a pointer-to-array, a pointer-to-array parameter, and
	// a plain object pointer are all one canonical Pointer. An array operand
	// contributes a pointer through [conv.array]. Comparisons and built-in
	// pointer arithmetic read these two facts from the same classification.
	CanonicalTypeTable& canonical_table = requireFrontendContext().canonicalTypes();
	auto operandPointerShape = [&](const ASTNode& operand) -> CanonicalPointerShape {
		const TypeId operand_type = canonicalOperandStructuralTypeId(operand);
		if (!operand_type) {
			return {};
		}
		return canonicalPointerShape(canonical_table, operand_type);
	};
	const CanonicalPointerShape lhs_pointer_shape = operandPointerShape(binaryOperatorNode.get_lhs());
	const CanonicalPointerShape rhs_pointer_shape = operandPointerShape(binaryOperatorNode.get_rhs());
	const bool lhs_operand_is_pointer = lhs_pointer_shape.isPointer() || lhs_operand_is_array;
	const bool rhs_operand_is_pointer = rhs_pointer_shape.isPointer() || rhs_operand_is_array;
	auto buildDecayedOperandType = [&](const TypeSpecifierNode& source, const CanonicalArrayDecayStep& step) {
		CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
		TypeSpecifierNode decayed(source.type_index().withCategory(source.type()), TypeQualifier::None, 0, source.token(), source.cv_qualifier());
		projectCanonicalDerivedShape(decayed, table, step.operand_type, DerivedArrayRankZero::KeepArrayObject);
		applyArrayToPointerDecay(decayed);
		return decayed;
	};
	auto operandTypeSource = [](const TypeSpecifierNode* type_node, TypeIndex type_index, TypeCategory category) {
		if (type_node != nullptr) {
			return *type_node;
		}
		return TypeSpecifierNode(type_index.withCategory(category), SizeInBits{0}, Token{}, CVQualifier::None, ReferenceQualifier::None);
	};

	auto decayArrayIdentifierForPointerOperand = [&](ExprResult& operand_result, const ASTNode& operand_node, bool other_is_pointer_like,
													const std::optional<CanonicalArrayDecayStep>& decay_step) {
		if (!decay_step.has_value() || !decay_step->operand_is_array || !other_is_pointer_like || !operand_node.is<ExpressionNode>() ||
			!std::holds_alternative<IdentifierNode>(operand_node.as<ExpressionNode>())) {
			return;
		}
		const IdentifierNode& ident = std::get<IdentifierNode>(operand_node.as<ExpressionNode>());
		const DeclarationNode* decl = lookupDeclaration(ident.name());
		if (!decl) {
			throw InternalError("Array operand decay has no declaration");
		}
		const TypeSpecifierNode& type_node = decl->type_specifier_node();
		const VariableKey array_key = resolvedVariableKey(ident.name());
		TempVar addr_var = emitAddressOf(type_node.type(), decay_step->element_size_bits, toIrValue(array_key), binaryOperatorNode.get_token());
		operand_result = makeExprResult(type_node.type_index().withCategory(type_node.type()), SizeInBits{POINTER_SIZE_BITS}, IrOperand{addr_var}, PointerDepth{1},
			ValueStorage::ContainsData);
	};
	// A pointer operand or another array operand (which decays to a pointer)
	// makes this a pointer operation, so the array side must decay to its first
	// element's address before the operation is lowered.
	const bool lhs_operand_is_pointer_like = lhsExprResult.pointer_depth.value != 0 || lhs_array_decay_step.has_value();
	const bool rhs_operand_is_pointer_like = rhsExprResult.pointer_depth.value != 0 || rhs_array_decay_step.has_value();
	decayArrayIdentifierForPointerOperand(lhsExprResult, binaryOperatorNode.get_lhs(), rhs_operand_is_pointer_like, lhs_array_decay_step);
	decayArrayIdentifierForPointerOperand(rhsExprResult, binaryOperatorNode.get_rhs(), lhs_operand_is_pointer_like, rhs_array_decay_step);

	// Try unified metadata-based handler for compound assignments on identifiers
	// This ensures implicit member accesses (including [*this] lambdas) use the correct base object
	if (isCompoundAssignmentOp(op) &&
		!binaryOperatorNode.has_resolved_operator_overload() &&
		lhsExprResult.category() != TypeCategory::Enum &&
		handleLValueCompoundAssignment(lhsExprResult, rhsExprResult, binaryOperatorNode.get_token(), op, expression_node)) {
		FLASH_LOG(Codegen, Info, "Unified handler SUCCESS for compound assignment");
		return lhsExprResult;
	}

	// Direct member-object-pointer assignment needs the same base-subobject
	// adjustment as initialization and return conversions. Apply it before the
	// lvalue handler so the stored value is already owner-normalized.
	if (op == "=") {
		auto member_pointer_operand_type = [&](const ASTNode& operand) -> TypeId {
			if (operand.is<ExpressionNode>()) {
				if (const auto* identifier = std::get_if<IdentifierNode>(&operand.as<ExpressionNode>())) {
					if (const std::optional<ASTNode> symbol = lookupSymbol(identifier->name()); symbol.has_value()) {
						const DeclarationNode* declaration = nullptr;
						if (symbol->is<DeclarationNode>()) {
							declaration = &symbol->as<DeclarationNode>();
						} else if (symbol->is<VariableDeclarationNode>()) {
							declaration = &symbol->as<VariableDeclarationNode>().declaration();
						}
						if (declaration != nullptr) {
							return sema_.canonicalStructuralTypeId(declaration->type_specifier_node());
						}
					}
				}
			}
			if (const std::optional<TypeSpecifierNode> syntax = sema_.getExpressionType(operand); syntax.has_value()) {
				return sema_.canonicalStructuralTypeId(*syntax);
			}
			return sema_.getExpressionStructuralTypeId(operand);
		};
		const TypeId assignment_source = member_pointer_operand_type(binaryOperatorNode.get_rhs());
		const TypeId assignment_target = member_pointer_operand_type(binaryOperatorNode.get_lhs());
		const std::optional<TypeId> source_owner = sema_.getMemberPointerOwnerType(binaryOperatorNode.get_rhs());
		const std::optional<TypeId> target_owner = sema_.getMemberPointerOwnerType(binaryOperatorNode.get_lhs());
		if (source_owner.has_value() && target_owner.has_value() && *source_owner != *target_owner && assignment_target) {
			CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
			const TypeId target_member_pointer =
				canonical_types.withoutTopLevelQualifiers(canonicalTypeWithoutReference(canonical_types, assignment_target));
			if (canonical_types.node(target_member_pointer).kind == CanonicalTypeKind::MemberObjectPointer) {
				const TypeId pointee = canonical_types.memberPointerPointee(target_member_pointer);
				const TypeId source_member_pointer = canonical_types.memberObjectPointer(*source_owner, pointee);
				(void)tryAdjustMemberObjectPointerTypes(
					source_member_pointer, target_member_pointer, rhsExprResult, binaryOperatorNode.get_token());
			}
		} else if (assignment_source && assignment_target) {
			(void)tryAdjustMemberObjectPointerTypes(
				assignment_source, assignment_target, rhsExprResult, binaryOperatorNode.get_token());
		}
	}

	// Try unified lvalue-based assignment handler (uses value category metadata)
	// This handles assignments like *ptr = value using lvalue metadata
	if (op == "=" && handleLValueAssignment(lhsExprResult, rhsExprResult, binaryOperatorNode.get_token())) {
		// Assignment was handled via lvalue metadata, return RHS as result
		return rhsExprResult;
	}

	// Get the types and sizes of the operands
	int lhsSize = lhsExprResult.size_in_bits.value;
	int rhsSize = rhsExprResult.size_in_bits.value;
	TypeCategory lhsCat = lhsExprResult.category();
	TypeCategory rhsCat = rhsExprResult.category();
	// A data-member pointer's flat declarator projection spells its pointee
	// category plus one pointer level, so a comparison of two member pointers
	// would otherwise select the pointee's floating common type and convert the
	// offsets. Classify both operands by their canonical identity and keep them
	// at the member-pointer category, which selects the integer comparison.
	const bool is_member_object_pointer_comparison = (op == "==" || op == "!=") && operandIsMemberObjectPointer(lhsExprResult, binaryOperatorNode.get_lhs()) &&
		operandIsMemberObjectPointer(rhsExprResult, binaryOperatorNode.get_rhs());
	if (is_member_object_pointer_comparison) {
		lhsCat = TypeCategory::MemberObjectPointer;
		rhsCat = TypeCategory::MemberObjectPointer;
	}

	auto tryGetBinaryOperatorTypeSpecs = [&]() -> std::optional<std::pair<TypeSpecifierNode, TypeSpecifierNode>> {
		auto tryBuildGeneratedExprTypeSpec = [](const ExprResult& operand_result, const Token& token) -> std::optional<TypeSpecifierNode> {
			if (operand_result.typeEnum() == TypeCategory::Invalid) {
				return std::nullopt;
			}
			TypeIndex type_index = operand_result.type_index.is_valid()
				? operand_result.type_index
				: nativeTypeIndex(operand_result.typeEnum());
			TypeSpecifierNode type_spec(
				type_index.withCategory(operand_result.typeEnum()),
				operand_result.size_in_bits.value,
				token,
				CVQualifier::None,
				ReferenceQualifier::None);
			for (int i = 0; i < operand_result.pointer_depth.value; ++i) {
				type_spec.add_pointer_level();
			}
			return type_spec;
		};
		auto tryGetOperandTypeSpec = [&](const ASTNode& operand, const ExprResult& operand_result) -> std::optional<TypeSpecifierNode> {
			if (operand.is<ExpressionNode>() &&
				(std::holds_alternative<CallExprNode>(operand.as<ExpressionNode>()) ||
				 std::holds_alternative<MemberAccessNode>(operand.as<ExpressionNode>()))) {
				if (auto generated_type = tryBuildGeneratedExprTypeSpec(operand_result, binaryOperatorNode.get_token())) {
					return generated_type;
				}
			}
			return buildCodegenOverloadResolutionArgType(operand);
		};

		auto left_type_spec = tryGetOperandTypeSpec(binaryOperatorNode.get_lhs(), lhsExprResult);
		auto right_type_spec = tryGetOperandTypeSpec(binaryOperatorNode.get_rhs(), rhsExprResult);
		if (!left_type_spec.has_value() || !right_type_spec.has_value()) {
			return std::nullopt;
		}
		return std::make_pair(*left_type_spec, *right_type_spec);
	};

	auto requiresUserDefinedBinaryOperator = [](const TypeSpecifierNode& type_spec) {
		if (type_spec.runtime_pointer_depth() > 0 || type_spec.is_function_pointer() || type_spec.is_member_function_pointer() || type_spec.is_member_object_pointer()) {
			return false;
		}
		TypeCategory base_type = resolve_type_alias(type_spec.type_index());
		return isIrStructType(toIrType(base_type)) && type_spec.type_index().is_valid();
	};

	auto requiresUserDefinedBinaryOperatorByBase = [](TypeIndex type_index, PointerDepth pointer_depth) {
		if (pointer_depth.is_pointer()) {
			return false;
		}
		TypeCategory resolved = resolve_type_alias(type_index);
		return isIrStructType(toIrType(resolved)) && type_index.is_valid();
	};

	auto makeReferenceArgument = [&](const ExprResult& operand_result, TypeCategory operand_type, int operand_size, const TypeSpecifierNode* param_type) -> std::optional<TypedValue> {
		TypeIndex arg_type_index = operand_result.type_index.is_valid()
			? operand_result.type_index.withCategory(operand_type)
			: (param_type && param_type->type_index().is_valid()
				   ? param_type->type_index().withCategory(operand_type)
				   : nativeTypeIndex(operand_type).withCategory(operand_type));
		ReferenceQualifier ref_qual = ReferenceQualifier::LValueReference;
		if (param_type) {
			if (param_type->is_rvalue_reference()) {
				ref_qual = ReferenceQualifier::RValueReference;
			} else if (param_type->is_reference()) {
				ref_qual = ReferenceQualifier::LValueReference;
			}
		}

		auto finishReferenceArg = [&](IrValue address_value) {
			TypedValue arg = makeTypedValue(
				arg_type_index,
				SizeInBits{POINTER_SIZE_BITS},
				std::move(address_value),
				ref_qual);
			if (param_type) {
				arg.cv_qualifier = param_type->cv_qualifier();
			}
			return arg;
		};

		if (const auto* string = std::get_if<StringHandle>(&operand_result.value)) {
			return finishReferenceArg(emitAddressOf(operand_type, operand_size, IrValue(*string)));
		}

		if (const auto* local_id = std::get_if<LocalVarId>(&operand_result.value)) {
			return finishReferenceArg(emitAddressOf(operand_type, operand_size, IrValue(*local_id)));
		}

		if (std::holds_alternative<TempVar>(operand_result.value)) {
			TempVar temp_var = std::get<TempVar>(operand_result.value);
			if (auto global_name = tryGetGlobalLValueName(operand_result); global_name.has_value()) {
				return finishReferenceArg(emitAddressOf(operand_type, operand_size, IrValue(*global_name)));
			}
			bool is_already_address = false;

			auto& metadata_storage = GlobalTempVarMetadataStorage::instance();
			if (metadata_storage.hasMetadata(temp_var)) {
				TempVarMetadata metadata = metadata_storage.getMetadata(temp_var);
				if (metadata.category == ValueCategory::LValue || metadata.category == ValueCategory::XValue) {
					is_already_address = true;
				}
			}

			if (!is_already_address && operand_size == 64 && operand_type == TypeCategory::Struct) {
				is_already_address = true;
			}

			return finishReferenceArg(
				is_already_address
					? IrValue(temp_var)
					: emitAddressOf(operand_type, operand_size, IrValue(temp_var)));
		}

		bool is_literal = std::holds_alternative<unsigned long long>(operand_result.value) || std::holds_alternative<double>(operand_result.value);
		if (!is_literal) {
			return std::nullopt;
		}

		TempVar temp_var = var_counter.next();
		AssignmentOp assign_op;
		assign_op.result = temp_var;
		assign_op.lhs = makeTypedValue(operand_type, SizeInBits{static_cast<int>(operand_size)}, temp_var);

		IrValue rhs_value;
		if (const auto* ull_val = std::get_if<unsigned long long>(&operand_result.value)) {
			rhs_value = *ull_val;
		} else {
			rhs_value = std::get<double>(operand_result.value);
		}
		assign_op.rhs = makeTypedValue(operand_type, SizeInBits{static_cast<int>(operand_size)}, rhs_value);
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), Token()));

		return finishReferenceArg(emitAddressOf(operand_type, operand_size, IrValue(temp_var)));
	};

	// Check for binary operator overloads when either operand carries a user-defined type identity
	// Binary operators like +, -, *, etc. can be overloaded as member or free functions
	// This should be checked before trying to generate built-in arithmetic operations
	TypeIndex lhs_type_index = lhsExprResult.type_index;
	TypeIndex rhs_type_index = rhsExprResult.type_index;

	auto tryGetConcreteBinaryOperatorTypeSpecs = [&]() -> std::optional<std::pair<TypeSpecifierNode, TypeSpecifierNode>> {
		auto type_specs = tryGetBinaryOperatorTypeSpecs();
		if (!type_specs.has_value()) {
			return std::nullopt;
		}

		auto patchTypeSpecFromIr = [](TypeSpecifierNode& type_spec, TypeIndex ir_type_index) {
			if (!ir_type_index.is_valid()) {
				return;
			}

			TypeCategory resolved_ir_type = resolve_type_alias(ir_type_index);
			if (ir_type_index.is_valid()) {
				resolved_ir_type = resolve_type_alias(ir_type_index);
			}
			if (!binaryOperatorUsesTypeIndexIdentity(resolved_ir_type)) {
				return;
			}

			TypeCategory effective_spec_type = effectiveBinaryOperatorTypeFromSpec(type_spec);
			if (!binaryOperatorUsesTypeIndexIdentity(effective_spec_type) || type_spec.type_index() != ir_type_index) {
				type_spec.set_category(resolved_ir_type);
				type_spec.set_type_index(ir_type_index);
			}
		};

		patchTypeSpecFromIr(type_specs->first, lhs_type_index);
		patchTypeSpecFromIr(type_specs->second, rhs_type_index);
		return type_specs;
	};

	auto normalizeSyntaxTypeSpec = [](const TypeSpecifierNode& type_spec) {
		if (const TypeInfo* owner_type_info = tryGetTypeInfo(type_spec.type_index())) {
			if (const StructTypeInfo* owner_struct = owner_type_info->getStructInfo()) {
				std::string_view token_name = type_spec.token().value();
				if (!token_name.empty() && token_name != StringTable::getStringView(owner_struct->name)) {
					StringHandle qualified_alias_handle = StringTable::getOrInternStringHandle(
						StringBuilder().append(owner_struct->name).append("::").append(token_name).commit());
					auto alias_it = getTypesByNameMap().find(qualified_alias_handle);
					if (alias_it != getTypesByNameMap().end() && alias_it->second != nullptr) {
						const TypeInfo& alias_type_info = *alias_it->second;
						TypeSpecifierNode resolved(alias_type_info.typeEnum(), TypeQualifier::None, static_cast<int>(alias_type_info.sizeInBits().value), type_spec.token(), type_spec.cv_qualifier());
						resolved.set_type_index(alias_type_info.type_index_);
						resolved.copy_indirection_from(type_spec);
						resolved.set_reference_qualifier(type_spec.reference_qualifier());
						return resolved;
					}
				}
			}
		}
		return type_spec;
	};
	auto typeSpecRequiresUserDefinedOperator = [&](const TypeSpecifierNode& raw_type_spec) {
		const TypeSpecifierNode type_spec = normalizeSyntaxTypeSpec(raw_type_spec);
		if (type_spec.runtime_pointer_depth() > 0) {
			return false;
		}
		TypeCategory semantic_type = resolve_type_alias(type_spec.type_index());
		if (carriesSemanticTypeIndex(semantic_type)) {
			return true;
		}
		if (const TypeInfo* type_info = tryGetTypeInfo(type_spec.type_index())) {
			if (type_info->getStructInfo() || type_info->getEnumInfo()) {
				return true;
			}
			TypeCategory indexed_type = resolve_type_alias(type_spec.type_index());
			if (carriesSemanticTypeIndex(indexed_type)) {
				return true;
			}
		}
		return false;
	};
	auto syntaxOperandTypeSpec = [&](const ASTNode& operand) -> std::optional<TypeSpecifierNode> {
		if (!operand.is<ExpressionNode>()) {
			return std::nullopt;
		}

		const ExpressionNode& expr = operand.as<ExpressionNode>();
		if (std::holds_alternative<IdentifierNode>(expr)) {
			const auto& id = std::get<IdentifierNode>(expr);
			if (id.name() == "nullptr") {
				return TypeSpecifierNode(TypeCategory::Nullptr, TypeQualifier::None, 64, id.identifier_token(), CVQualifier::None);
			}
			if (auto symbol = symbol_table.lookup(id.name())) {
				const DeclarationNode* decl_ptr = nullptr;
				if (symbol->is<VariableDeclarationNode>()) {
					decl_ptr = &symbol->as<VariableDeclarationNode>().declaration();
				} else if (symbol->is<DeclarationNode>()) {
					decl_ptr = &symbol->as<DeclarationNode>();
				}
				if (decl_ptr) {
					return normalizeSyntaxTypeSpec(decl_ptr->type_specifier_node());
				}
			}
			return std::nullopt;
		}
		if (const auto* cast = std::get_if<StaticCastNode>(&expr)) {
			return normalizeSyntaxTypeSpec(cast->target_type());
		}
		if (const auto* literal = std::get_if<NumericLiteralNode>(&expr)) {
			return TypeSpecifierNode(literal->type(), literal->qualifier(), literal->sizeInBits(), Token{}, CVQualifier::None);
		}
		if (std::holds_alternative<BoolLiteralNode>(expr)) {
			return TypeSpecifierNode(TypeCategory::Bool, TypeQualifier::None, 8, Token{}, CVQualifier::None);
		}
		if (std::holds_alternative<StringLiteralNode>(expr)) {
			TypeSpecifierNode str_type(TypeCategory::Char, TypeQualifier::None, 8, Token{}, CVQualifier::None);
			str_type.add_pointer_level(CVQualifier::Const);
			return str_type;
		}
		return std::nullopt;
	};

	auto concrete_type_specs = tryGetConcreteBinaryOperatorTypeSpecs();
	if (!concrete_type_specs.has_value()) {
		auto lhs_syntax_type = syntaxOperandTypeSpec(binaryOperatorNode.get_lhs());
		auto rhs_syntax_type = syntaxOperandTypeSpec(binaryOperatorNode.get_rhs());
		if (lhs_syntax_type.has_value() && rhs_syntax_type.has_value()) {
			concrete_type_specs = std::make_pair(*lhs_syntax_type, *rhs_syntax_type);
		}
	}
	bool concrete_operands_require_user_defined_operator = concrete_type_specs.has_value() && ((!lhs_operand_is_array &&
		isUserDefinedBinaryOperatorOperandType(concrete_type_specs->first)) || (!rhs_operand_is_array &&
			isUserDefinedBinaryOperatorOperandType(concrete_type_specs->second)));
	auto syntaxOperandRequiresUserDefinedOperator = [&](const ASTNode& operand) -> std::optional<bool> {
		auto type_spec = syntaxOperandTypeSpec(operand);
		if (type_spec.has_value()) {
			return typeSpecRequiresUserDefinedOperator(*type_spec);
		}
		return std::nullopt;
	};

	bool lhs_has_user_defined_identity = false;
	bool rhs_has_user_defined_identity = false;
	std::optional<bool> lhs_syntax_requires_user_defined;
	std::optional<bool> rhs_syntax_requires_user_defined;
	if (concrete_type_specs.has_value()) {
		// Keep the lowered IR operand types/sizes for built-in arithmetic.
		// The parser's concrete syntax type specs are only for overload resolution;
		// overwriting lhsType/rhsType here can corrupt nested arithmetic chains by
		// reusing pre-conversion syntax types instead of the actual subexpression result types.
		lhs_has_user_defined_identity = concrete_operands_require_user_defined_operator && isUserDefinedBinaryOperatorOperandType(concrete_type_specs->first);
		rhs_has_user_defined_identity = concrete_operands_require_user_defined_operator && isUserDefinedBinaryOperatorOperandType(concrete_type_specs->second);
	} else {
		auto hasUserDefinedIdentityFromIr = [](TypeIndex type_index) {
			if (!type_index.is_valid() || type_index.index() >= getTypeInfoCount()) {
				return false;
			}
			const TypeInfo& type_info = getTypeInfo(type_index);
			TypeCategory semantic_type = resolve_type_alias(type_index);
			if (carriesSemanticTypeIndex(semantic_type)) {
				return true;
			}
			if (type_info.getStructInfo() || type_info.getEnumInfo()) {
				return true;
			}
			TypeCategory indexed_type = resolve_type_alias(type_index);
			return carriesSemanticTypeIndex(indexed_type);
		};

		lhs_has_user_defined_identity = hasUserDefinedIdentityFromIr(lhs_type_index);
		rhs_has_user_defined_identity = hasUserDefinedIdentityFromIr(rhs_type_index);
		lhs_syntax_requires_user_defined = syntaxOperandRequiresUserDefinedOperator(binaryOperatorNode.get_lhs());
		rhs_syntax_requires_user_defined = syntaxOperandRequiresUserDefinedOperator(binaryOperatorNode.get_rhs());
		if (lhs_syntax_requires_user_defined.has_value()) {
			lhs_has_user_defined_identity = *lhs_syntax_requires_user_defined;
		}
		if (rhs_syntax_requires_user_defined.has_value()) {
			rhs_has_user_defined_identity = *rhs_syntax_requires_user_defined;
		}
	}

	// The decayed operand is a pointer before operator selection, so its array
	// element's record identity cannot require a user-defined operator.
	if (lhs_operand_is_array) {
		lhs_has_user_defined_identity = false;
	}
	if (rhs_operand_is_array) {
		rhs_has_user_defined_identity = false;
	}

	bool recorded_overload_still_relevant = binaryOperatorNode.has_recorded_operator_overload_resolution();
	if (concrete_type_specs.has_value() && !concrete_operands_require_user_defined_operator) {
		recorded_overload_still_relevant = false;
	} else if (!concrete_type_specs.has_value() && lhs_syntax_requires_user_defined.has_value() && rhs_syntax_requires_user_defined.has_value() && !lhs_has_user_defined_identity && !rhs_has_user_defined_identity) {
		recorded_overload_still_relevant = false;
	}
	OverloadableOperator op_kind = binaryOperatorNode.operator_kind();
	const bool builtin_assignment_candidate =
		op_kind == OverloadableOperator::Assign && !is_struct_type(lhsCat);
	bool should_attempt_operator_overload = isOverloadableBinaryOperator(op_kind) &&
		!builtin_assignment_candidate && (concrete_type_specs.has_value()
																	  ? concrete_operands_require_user_defined_operator
																	  : (lhs_has_user_defined_identity || rhs_has_user_defined_identity || recorded_overload_still_relevant));
	bool can_try_spaceship_rewrite = false;
	bool equality_rewrite_negate = binaryOperatorNode.has_recorded_equality_rewrite_negate();

	// Helper: emit !(result_var == 0) to negate a bool result for the C++20 != -> !(==) rewrite
	auto emitEqualityRewriteNegate = [&](TempVar result_var) -> ExprResult {
		TempVar negate_var = var_counter.next();
		BinaryOp negate_op{
			.lhs = makeTypedValue(TypeCategory::Bool, SizeInBits{8}, result_var),
			.rhs = makeTypedValue(TypeCategory::Bool, SizeInBits{8}, 0ULL),
			.result = negate_var,
		};
		ir_.addInstruction(IrInstruction(IrOpcode::Equal, std::move(negate_op), binaryOperatorNode.get_token()));
		return makeExprResult(nativeTypeIndex(TypeCategory::Bool), SizeInBits{8}, IrOperand{negate_var}, PointerDepth{}, ValueStorage::ContainsData);
	};

	// Sema owns rewritten comparison selection. The fact carries both the
	// selected `<=>` call and the comparison of its result with literal 0, so
	// lowering never rediscovers the category type or the operand order.
	auto emitPublishedCall = [&](const BinaryOperatorCallTarget& target, const ExprResult& first,
								 const ExprResult& second, TypeIndex member_owner) -> std::optional<TempVar> {
		const TypeSpecifierNode return_spec = materializeCanonicalTypeSpecifier(sema_.typeContext().get(target.return_type));
		std::vector<TypeSpecifierNode> param_types;
		for (const CanonicalTypeId parameter : target.parameter_types) {
			if (parameter) {
				param_types.push_back(materializeCanonicalTypeSpecifier(sema_.typeContext().get(parameter)));
			}
		}
		const bool member_call = member_owner.is_valid() && target.member_overload != nullptr &&
			target.member_overload->function_decl.is<FunctionDeclarationNode>();
		TempVar result_var = var_counter.next();
		CallOp call_op = createCallOp(result_var, target.symbol, return_spec, member_call, false);
		if (member_call) {
			const FunctionDeclarationNode& func_decl = target.member_overload->function_decl.as<FunctionDeclarationNode>();
			requestInlineFunctionEmission(func_decl);
			call_op.applyFunctionControlFlow(func_decl);
			if (needsHiddenReturnParam(return_spec, context_->isLLP64())) {
				call_op.return_slot = result_var;
			}
			TempVar this_addr = emitAddressOf(first.type_index.category(), first.size_in_bits.value,
				toIrValue(first.value), binaryOperatorNode.get_token());
			call_op.args.push_back(makeMemberThisCallArgument(member_owner, IrValue(this_addr)));
			if (!param_types.empty() && param_types[0].is_reference()) {
				if (auto arg = makeReferenceArgument(second, second.type_index.category(), second.size_in_bits.value, &param_types[0]); arg.has_value()) {
					call_op.args.push_back(*arg);
				} else {
					return std::nullopt;
				}
			} else {
				call_op.args.push_back(toTypedValue(second));
			}
		} else {
			if (target.free_function_overload != nullptr) {
				const FunctionDeclarationNode& func_decl = *target.free_function_overload;
				requestInlineFunctionEmission(func_decl);
				call_op.applyFunctionControlFlow(func_decl);
			}
			if (needsHiddenReturnParam(return_spec, context_->isLLP64())) {
				call_op.return_slot = result_var;
			}
			auto pass_argument = [&](const ExprResult& operand, size_t index) -> bool {
				if (index < param_types.size() && param_types[index].is_reference()) {
					if (auto arg = makeReferenceArgument(operand, operand.type_index.category(), operand.size_in_bits.value, &param_types[index]); arg.has_value()) {
						call_op.args.push_back(*arg);
						return true;
					}
					return false;
				}
				call_op.args.push_back(toTypedValue(operand));
				return true;
			};
			if (!pass_argument(first, 0) || !pass_argument(second, 1)) {
				return std::nullopt;
			}
		}
		ir_.addInstruction(IrInstruction(IrOpcode::FunctionCall, std::move(call_op), binaryOperatorNode.get_token()));
		return result_var;
	};

	auto emitComparisonRewrite = [&](const SemanticComparisonRewriteFact& fact) -> std::optional<ExprResult> {
		FrontendContext& frontend = requireFrontendContext();
		const BinaryOperatorCallTarget& spaceship = frontend.binaryOperatorCallTarget(fact.spaceship_target);
		const bool reversed = fact.has(SemanticComparisonRewriteFact::Reversed);
		const ExprResult& spaceship_lhs = reversed ? rhsExprResult : lhsExprResult;
		const ExprResult& spaceship_rhs = reversed ? lhsExprResult : rhsExprResult;
		TypeIndex spaceship_owner;
		if (spaceship.declaring_type) {
			const TypeInfo* owner_info = tryFindCanonicalOverloadClassTypeInfo(frontend.canonicalTypes(), spaceship.declaring_type);
			if (owner_info != nullptr) {
				spaceship_owner = owner_info->registeredTypeIndex();
			}
		}
		const auto spaceship_result = emitPublishedCall(spaceship, spaceship_lhs, spaceship_rhs, spaceship_owner);
		if (!spaceship_result.has_value()) {
			return std::nullopt;
		}
		const TempVar category_var = *spaceship_result;
		const CanonicalTypeDesc& category_desc = sema_.typeContext().get(fact.category_type);
		const TypeIndex category_index = category_desc.type_index.withCategory(category_desc.category());
		const int category_bits = category_desc.type_index.is_valid()
			? static_cast<int>(getTypeInfo(category_desc.type_index).sizeInBits().value) : 32;
		const ExprResult category_result = makeExprResult(category_index, SizeInBits{category_bits},
			IrOperand{category_var}, PointerDepth{}, ValueStorage::ContainsData);
		const ExprResult zero_result = makeExprResult(nativeTypeIndex(TypeCategory::Int), SizeInBits{32},
			IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
		if (fact.comparison_target) {
			const BinaryOperatorCallTarget& category_comparison = frontend.binaryOperatorCallTarget(fact.comparison_target);
			TypeIndex comparison_owner;
			if (category_comparison.declaring_type) {
				const TypeInfo* owner_info = tryFindCanonicalOverloadClassTypeInfo(frontend.canonicalTypes(), category_comparison.declaring_type);
				if (owner_info != nullptr) {
					comparison_owner = owner_info->registeredTypeIndex();
				}
			}
			const ExprResult& first_argument = reversed ? zero_result : category_result;
			const ExprResult& second_argument = reversed ? category_result : zero_result;
			const auto comparison_var = emitPublishedCall(category_comparison, first_argument, second_argument, comparison_owner);
			if (!comparison_var.has_value()) {
				return std::nullopt;
			}
			return makeExprResult(nativeTypeIndex(TypeCategory::Bool), SizeInBits{8},
				IrOperand{*comparison_var}, PointerDepth{}, ValueStorage::ContainsData);
		}
		if (!fact.has(SemanticComparisonRewriteFact::CategoryBuiltin)) {
			throw InternalError("comparison rewrite: category result has no comparison call");
		}
		// A builtin category keeps its own width and signedness. Truncating a
		// wide category to int would silently change the comparison result.
		if (!isIntegralType(category_desc.category())) {
			throw InternalError("comparison rewrite: non-integral builtin category is unsupported");
		}
		IrOpcode cmp_opcode = IrOpcode::Equal;
		switch (fact.comparison_op) {
		case OverloadableOperator::NotEqual: cmp_opcode = IrOpcode::NotEqual; break;
		case OverloadableOperator::Less: cmp_opcode = IrOpcode::LessThan; break;
		case OverloadableOperator::Greater: cmp_opcode = IrOpcode::GreaterThan; break;
		case OverloadableOperator::LessEqual: cmp_opcode = IrOpcode::LessEqual; break;
		case OverloadableOperator::GreaterEqual: cmp_opcode = IrOpcode::GreaterEqual; break;
		default: break;
		}
		if (!isSignedType(category_desc.category())) {
			switch (fact.comparison_op) {
			case OverloadableOperator::Less: cmp_opcode = IrOpcode::UnsignedLessThan; break;
			case OverloadableOperator::Greater: cmp_opcode = IrOpcode::UnsignedGreaterThan; break;
			case OverloadableOperator::LessEqual: cmp_opcode = IrOpcode::UnsignedLessEqual; break;
			case OverloadableOperator::GreaterEqual: cmp_opcode = IrOpcode::UnsignedGreaterEqual; break;
			default: break;
			}
		}
		const TypedValue zero_typed = makeTypedValue(category_index, SizeInBits{category_bits}, IrValue{0ULL});
		const TypedValue category_typed = makeTypedValue(category_index, SizeInBits{category_bits}, IrValue{category_var});
		TempVar cmp_result = var_counter.next();
		BinaryOp cmp_op{
			.lhs = reversed ? zero_typed : category_typed,
			.rhs = reversed ? category_typed : zero_typed,
			.result = cmp_result,
		};
		ir_.addInstruction(IrInstruction(cmp_opcode, std::move(cmp_op), binaryOperatorNode.get_token()));
		return makeExprResult(nativeTypeIndex(TypeCategory::Bool), SizeInBits{8},
			IrOperand{cmp_result}, PointerDepth{}, ValueStorage::ContainsData);
	};

	if (should_attempt_operator_overload) {
		if (const SemanticComparisonRewriteFact* rewrite = sema_.getPublishedComparisonRewrite(expression_node)) {
			if (auto rewritten = emitComparisonRewrite(*rewrite); rewritten.has_value()) {
				return *rewritten;
			}
			throw InternalError("comparison rewrite: published fact could not be lowered");
		}

		// Check for operator overload (member function or free function)
		OperatorOverloadResult overload_result;
		bool can_recompute_recorded_failure =
			!sema_normalized_current_function_ &&
			(binaryOperatorNode.has_ambiguous_operator_overload() || binaryOperatorNode.has_no_match_operator_overload()) &&
			recorded_overload_still_relevant &&
			(lhs_has_user_defined_identity || rhs_has_user_defined_identity);

		if (binaryOperatorNode.has_ambiguous_operator_overload() && !can_recompute_recorded_failure) {
			overload_result = OperatorOverloadResult::ambiguous();
		} else if (binaryOperatorNode.has_resolved_free_function_operator_overload()) {
			overload_result = OperatorOverloadResult(binaryOperatorNode.resolved_free_function_operator_overload());
		} else if (binaryOperatorNode.has_resolved_member_operator_overload()) {
			overload_result = OperatorOverloadResult(binaryOperatorNode.resolved_member_operator_overload(),
				binaryOperatorNode.resolved_member_operator_owner());
		} else if (binaryOperatorNode.has_no_match_operator_overload() && !can_recompute_recorded_failure) {
			overload_result = OperatorOverloadResult::no_overload();
		} else {
			SymbolTable& sym_table = global_symbol_table_ ? *global_symbol_table_ : symbol_table;
			if (concrete_type_specs.has_value()) {
				overload_result = findBinaryOperatorOverloadWithFreeFunction(
					concrete_type_specs->first,
					concrete_type_specs->second,
					op_kind,
					sym_table,
					&binaryOperatorNode.get_lhs(),
					&binaryOperatorNode.get_rhs());
				if (!overload_result.has_match && !overload_result.is_ambiguous && (lhs_type_index.is_valid() || rhs_type_index.is_valid())) {
					overload_result = findBinaryOperatorOverloadWithFreeFunction(
						lhs_type_index,
						rhs_type_index,
						op_kind,
						sym_table,
						rhsCat,
						&binaryOperatorNode.get_lhs(),
						&binaryOperatorNode.get_rhs());
				}
			} else {
				overload_result = findBinaryOperatorOverloadWithFreeFunction(
					lhs_type_index,
					rhs_type_index,
					op_kind,
					sym_table,
					rhsCat,
					&binaryOperatorNode.get_lhs(),
					&binaryOperatorNode.get_rhs());
			}
		}

		// C++20 [over.match.oper]/9: for a!=b, if no operator!= found, try !(a==b) rewrite.
		// The spaceship operator is NOT a rewrite candidate for !=; only operator== is.
		if (!overload_result.has_match && !overload_result.is_ambiguous && op == "!=") {
			SymbolTable& sym_table = global_symbol_table_ ? *global_symbol_table_ : symbol_table;
			OperatorOverloadResult eq_overload;
			if (concrete_type_specs.has_value()) {
				eq_overload = findBinaryOperatorOverloadWithFreeFunction(
					concrete_type_specs->first,
					concrete_type_specs->second,
					OverloadableOperator::Equal,
					sym_table,
					&binaryOperatorNode.get_lhs(),
					&binaryOperatorNode.get_rhs());
			} else {
				eq_overload = findBinaryOperatorOverloadWithFreeFunction(
					lhs_type_index,
					rhs_type_index,
					OverloadableOperator::Equal,
					sym_table,
					rhsCat,
					&binaryOperatorNode.get_lhs(),
					&binaryOperatorNode.get_rhs());
			}
			if (eq_overload.has_match && !eq_overload.is_ambiguous) {
				overload_result = eq_overload;
				equality_rewrite_negate = true;
				FLASH_LOG(Codegen, Debug, "C++20 equality rewrite: != -> !(==) for struct type");
			}
		}

		if (overload_result.is_ambiguous) {
			throwAmbiguousOperatorOverloadDiagnostic(*context_, binaryOperatorNode.get_token(), op);
		}

		bool requires_user_defined_operator = false;
		const bool is_logical_operator =
			op_kind == OverloadableOperator::LogicalAnd || op_kind == OverloadableOperator::LogicalOr;
		// Pointers never require a user-defined binary operator regardless of
		// which path (concrete-type-specs vs. type-index fallback) supplied the
		// operand types. sema's TypeSpecifierNode for expressions like `this`
		// or `&other` has occasionally been observed with pointer_depth==0 while
		// the runtime ExprResult correctly carries pointer_depth>0; gate on the
		// ExprResult here so builtin pointer comparison isn't misrouted into
		// struct-operator lookup. (C++20 [expr.eq]/3.)
		const bool either_operand_is_pointer =
			lhsExprResult.pointer_depth.is_pointer() || rhsExprResult.pointer_depth.is_pointer();
		if (either_operand_is_pointer || is_member_object_pointer_comparison || is_logical_operator) {
			requires_user_defined_operator = false;
		} else if (concrete_type_specs.has_value()) {
			requires_user_defined_operator = requiresUserDefinedBinaryOperator(concrete_type_specs->first) ||
				requiresUserDefinedBinaryOperator(concrete_type_specs->second);
		} else {
			requires_user_defined_operator = requiresUserDefinedBinaryOperatorByBase(lhs_type_index, lhsExprResult.pointer_depth) ||
				requiresUserDefinedBinaryOperatorByBase(rhs_type_index, rhsExprResult.pointer_depth);
		}

		can_try_spaceship_rewrite = !overload_result.has_match && requires_user_defined_operator && lhsCat == TypeCategory::Struct && (op == "<" || op == "<=" ||
			op == ">" || op == ">=" || op == "==" || op == "!=");

		if (!overload_result.has_match && requires_user_defined_operator && !can_try_spaceship_rewrite) {
			throwOperatorOverloadNotFoundDiagnostic(*context_, binaryOperatorNode.get_token(), op);
		}

		BinaryOperatorCallTarget selected_target;
		std::vector<TypeSpecifierNode> selected_parameters;
		if (overload_result.has_match) {
			if (!binaryOperatorNode.resolved_operator_call_target()) {
				throw InternalError("selected binary operator reached lowering without its semantic call target");
			}
			selected_target = requireFrontendContext().binaryOperatorCallTarget(binaryOperatorNode.resolved_operator_call_target());
			for (const CanonicalTypeId parameter : selected_target.parameter_types) {
				if (parameter) {
					selected_parameters.push_back(materializeCanonicalTypeSpecifier(sema_.typeContext().get(parameter)));
				}
			}
		}
		if (overload_result.has_match && overload_result.is_free_function) {
			// Found a free-function operator overload: operator+(LHSType, RHSType)
			FLASH_LOG_FORMAT(Codegen, Debug, "Resolving free-function operator{} overload", op);

			const FunctionDeclarationNode& func_decl = *overload_result.free_function_overload;
			if (func_decl.is_deleted()) {
				throwDeletedOperatorFunctionDiagnostic(*context_, binaryOperatorNode.get_token(), op);
			}
			requestInlineFunctionEmission(func_decl);
			const TypeSpecifierNode return_type = materializeCanonicalTypeSpecifier(sema_.typeContext().get(selected_target.return_type));
			const auto& param_types = selected_parameters;
			const StringHandle mangled_name = selected_target.symbol;

			TempVar result_var = var_counter.next();
			CallOp call_op = createCallOp(result_var, mangled_name, return_type, false, false);
			call_op.applyFunctionControlFlow(func_decl);

			bool needs_hidden_return = needsHiddenReturnParam(return_type, context_->isLLP64());
			if (needs_hidden_return) {
				call_op.return_slot = result_var;
			}

			// Helper: take address of operand for reference parameters
			auto passOperandArg = [&](const ExprResult& operand_result, TypeCategory opType, int opSize, std::string_view role, CallOp& cop, const TypeSpecifierNode* param_type) -> bool {
				if (auto ref_arg = makeReferenceArgument(operand_result, opType, opSize, param_type); ref_arg.has_value()) {
					cop.args.push_back(*ref_arg);
					return true;
				}
				FLASH_LOG_FORMAT(Codegen, Error, "Cannot materialize free-function operator {} reference argument", role);
				return false;
			};

			// Pass LHS as first argument
			if (!param_types.empty() && param_types[0].is_reference()) {
				if (!passOperandArg(lhsExprResult, lhsCat, lhsSize, "LHS", call_op, &param_types[0]))
					return ExprResult{};
			} else {
				TypedValue lhs_arg = toTypedValue(lhsExprResult);
				if (!param_types.empty() &&
					param_types[0].category() == TypeCategory::Struct &&
					param_types[0].type_index().is_valid()) {
					lhs_arg.setType(TypeCategory::Struct);
					lhs_arg.ir_type = IrType::Struct;
					lhs_arg.type_index = param_types[0].type_index();
					if (lhs_arg.size_in_bits.value == 0) {
						int param_size_bits = static_cast<int>(param_types[0].size_in_bits());
						if (param_size_bits == 0) {
							param_size_bits = requireConcreteAliasResolvedCodegenSizeBits(
								param_types[0],
								"free-function operator lhs argument");
						}
						lhs_arg.size_in_bits = SizeInBits{param_size_bits};
					}
				}
				call_op.args.push_back(std::move(lhs_arg));
			}

			// Pass RHS as second argument
			if (param_types.size() >= 2 && param_types[1].is_reference()) {
				if (!passOperandArg(rhsExprResult, rhsCat, rhsSize, "RHS", call_op, &param_types[1]))
					return ExprResult{};
			} else {
				TypedValue rhs_arg = toTypedValue(rhsExprResult);
				if (param_types.size() >= 2 &&
					param_types[1].category() == TypeCategory::Struct &&
					param_types[1].type_index().is_valid()) {
					rhs_arg.setType(TypeCategory::Struct);
					rhs_arg.ir_type = IrType::Struct;
					rhs_arg.type_index = param_types[1].type_index();
					if (rhs_arg.size_in_bits.value == 0) {
						int param_size_bits = static_cast<int>(param_types[1].size_in_bits());
						if (param_size_bits == 0) {
							param_size_bits = requireConcreteAliasResolvedCodegenSizeBits(
								param_types[1],
								"free-function operator rhs argument");
						}
						rhs_arg.size_in_bits = SizeInBits{param_size_bits};
					}
				}
				call_op.args.push_back(std::move(rhs_arg));
			}

			// Capture return metadata before the move invalidates call_op.
			TypeIndex result_type_index = call_op.return_type_index;
			SizeInBits return_size = call_op.return_size_in_bits;
			ir_.addInstruction(IrInstruction(IrOpcode::FunctionCall, std::move(call_op), binaryOperatorNode.get_token()));

			if (equality_rewrite_negate)
				return emitEqualityRewriteNegate(result_var);

			return makeExprResult(result_type_index, return_size, IrOperand{result_var}, PointerDepth{}, ValueStorage::ContainsData);
		}

		else if (overload_result.has_match) {
			// Found a member operator overload! Generate a member function call
			FLASH_LOG_FORMAT(Codegen, Debug, "Resolving binary operator{} overload for type index {}",
							 op, lhs_type_index);

			const StructMemberFunction& member_func = *overload_result.member_overload;
			const FunctionDeclarationNode& func_decl = member_func.function_decl.as<FunctionDeclarationNode>();
			if (op == "=") {
				if (lhs_type_index.is_valid()) {
					if (const StructTypeInfo* struct_info = getTypeInfo(lhs_type_index).getStructInfo()) {
						if (auto same_type_assignment_kind = getSameTypeAssignmentKind(*struct_info, func_decl);
							same_type_assignment_kind.has_value()) {
							diagnoseDeletedSameTypeAssignmentUsage(
								*context_, *struct_info, *same_type_assignment_kind, binaryOperatorNode.get_token());
						}
					}
				}
			}
			if (func_decl.is_deleted()) {
				throwDeletedOperatorFunctionDiagnostic(*context_, binaryOperatorNode.get_token(), op);
			}
			requestInlineFunctionEmission(func_decl);

			TypeIndex owner_type_index = overload_result.compatibility_declaring_type_index;
			if (!owner_type_index.is_valid() && overload_result.declaring_type) {
				const TypeInfo* owner_type_info = tryFindCanonicalOverloadClassTypeInfo(
					requireFrontendContext().canonicalTypes(), overload_result.declaring_type);
				if (owner_type_info != nullptr) {
					owner_type_index = owner_type_info->registeredTypeIndex();
				}
			}
			if (!owner_type_index.is_valid()) {
				throw InternalError("Selected binary operator is missing its declaration owner");
			}

			const TypeSpecifierNode resolved_return_type_spec = materializeCanonicalTypeSpecifier(sema_.typeContext().get(selected_target.return_type));
			const auto& param_types = selected_parameters;
			const StringHandle mangled_name = selected_target.symbol;

			// Generate the call to the operator overload
			// For member function: a.operator+(b) where 'a' is 'this' and 'b' is the parameter
			TempVar result_var = var_counter.next();

			// Take address of LHS to pass as 'this' pointer
			// The LHS operand contains a struct value - extract it properly
			std::variant<StringHandle, TempVar, LocalVarId> lhs_value;
			if (const auto* string_val = std::get_if<StringHandle>(&lhsExprResult.value)) {
				lhs_value = *string_val;
			} else if (const auto* local_id_val = std::get_if<LocalVarId>(&lhsExprResult.value)) {
				lhs_value = *local_id_val;
			} else if (const auto* temp_var = std::get_if<TempVar>(&lhsExprResult.value)) {
				if (auto global_name = tryGetGlobalLValueName(lhsExprResult); global_name.has_value()) {
					lhs_value = *global_name;
				} else {
					lhs_value = *temp_var;
				}
			} else {
				// Can't take address of non-lvalue
				FLASH_LOG(Codegen, Error, "Cannot take address of binary operator LHS - not an lvalue");
				return ExprResult{};
			}

			TempVar lhs_addr = var_counter.next();
			AddressOfOp addr_op;
			addr_op.result = lhs_addr;
			addr_op.operand.setType(lhsCat);
			addr_op.operand.ir_type = toIrType(lhsCat);
			addr_op.operand.size_in_bits = SizeInBits{lhsSize};
			addr_op.operand.pointer_depth = PointerDepth{}; // TODO: Verify pointer depth
			// Convert std::variant<StringHandle, TempVar, LocalVarId> to IrValue
			if (const auto* string_ptr = std::get_if<StringHandle>(&lhs_value)) {
				addr_op.operand.value = *string_ptr;
			} else if (const auto* local_id_ptr = std::get_if<LocalVarId>(&lhs_value)) {
				addr_op.operand.value = *local_id_ptr;
			} else {
				addr_op.operand.value = std::get<TempVar>(lhs_value);
			}
			ir_.addInstruction(IrInstruction(IrOpcode::AddressOf, std::move(addr_op), binaryOperatorNode.get_token()));

			// Create the call operation
			CallOp call_op = createCallOp(result_var, mangled_name, resolved_return_type_spec, true, false);
			call_op.applyFunctionControlFlow(func_decl);

			int actual_return_size = call_op.return_size_in_bits.value;

			// Detect if returning struct by value (needs hidden return parameter for RVO)
			bool returns_struct_by_value = returnsStructByValue(resolved_return_type_spec);
			bool needs_hidden_return_param = needsHiddenReturnParam(
				resolved_return_type_spec, context_->isLLP64());

			if (needs_hidden_return_param) {
				call_op.return_slot = result_var;

				FLASH_LOG_FORMAT(Codegen, Debug,
								 "Binary operator overload returns large struct by value (size={} bits) - using return slot",
								 actual_return_size);
			} else if (returns_struct_by_value) {
				// Small struct return - no return slot needed
				FLASH_LOG_FORMAT(Codegen, Debug,
								 "Binary operator overload returns small struct by value (size={} bits) - will return in RAX",
								 actual_return_size);
			}

			// Adjust the object to the selected declaration's base subobject.
			ExprResult this_pointer = makeExprResult(lhs_type_index.withCategory(TypeCategory::Struct), SizeInBits{POINTER_SIZE_BITS},
				IrOperand{lhs_addr}, PointerDepth{1}, ValueStorage::ContainsData);
			if (owner_type_index != lhs_type_index) {
				this_pointer = adjustDerivedToBasePointer(this_pointer, lhs_type_index.withCategory(TypeCategory::Struct),
					owner_type_index.withCategory(TypeCategory::Struct), PointerDepth{1}, binaryOperatorNode.get_token());
			}
			call_op.args.push_back(makeMemberThisCallArgument(owner_type_index, toIrValue(this_pointer.value)));

			// Add RHS as the second argument
			// Check if the parameter is a reference - if so, we need to pass the address
			if (!param_types.empty() && param_types[0].is_reference()) {
				if (auto rhs_arg = makeReferenceArgument(rhsExprResult, rhsCat, rhsSize, &param_types[0]); rhs_arg.has_value()) {
					call_op.args.push_back(*rhs_arg);
				} else {
					FLASH_LOG(Codegen, Error, "Cannot materialize binary operator RHS reference argument");
					return ExprResult{};
				}
			} else {
				// Parameter is not a reference - pass the value directly
				call_op.args.push_back(toTypedValue(rhsExprResult));
			}
			fillInDefaultArguments(call_op, func_decl.parameter_nodes(), 1);

			// Capture return metadata before the move invalidates call_op.
			TypeIndex result_type_index = call_op.return_type_index;
			SizeInBits result_size = call_op.return_size_in_bits;
			ir_.addInstruction(IrInstruction(IrOpcode::FunctionCall, std::move(call_op), binaryOperatorNode.get_token()));

			if (equality_rewrite_negate)
				return emitEqualityRewriteNegate(result_var);

			// Return the result with resolved types
			return makeExprResult(result_type_index, result_size, IrOperand{result_var}, PointerDepth{}, ValueStorage::ContainsData);
		}
	}

	// Special handling for spaceship-based comparisons on struct types.
	// Direct <=> returns the comparison result; relational/equality operators
	// are rewritten to compare that result against zero when no direct overload matched.
	FLASH_LOG_FORMAT(Codegen, Debug, "Binary operator check: op='{}', lhsType={}", op, static_cast<int>(lhsCat));

	// Only a struct object takes the spaceship rewrite ([over.match.oper]); a
	// pointer-to-struct comparison is a built-in pointer comparison. The
	// operand of the latter may be absent from the codegen symbol table (for
	// example a namespace-scope pointer), so treating it as a struct lookup
	// would leave the comparison without a result.
	const bool lhs_is_struct_object =
		lhs_has_user_defined_identity &&
		!lhsExprResult.pointer_depth.is_pointer();

	if (op == "<=>" || op == "<" || op == "<=" || op == ">" || op == ">=" || op == "==" || op == "!=") {
		FLASH_LOG_FORMAT(Codegen, Debug, "Spaceship operator detected: lhsType={}, is_struct={}",
						 static_cast<int>(lhsCat), lhsCat == TypeCategory::Struct);

		// Check if LHS is a struct type
		if (lhs_is_struct_object && lhsCat == TypeCategory::Struct && binaryOperatorNode.get_lhs().is<ExpressionNode>()) {
			const ExpressionNode& lhs_expr = binaryOperatorNode.get_lhs().as<ExpressionNode>();

			// Get the LHS value - can be an identifier, member access, or other expression
			std::variant<StringHandle, TempVar, LocalVarId> lhs_value;
			TypeIndex spaceship_lhs_type_index{};

			if (std::holds_alternative<IdentifierNode>(lhs_expr)) {
				// Simple identifier case: p1 <=> p2
				const auto& lhs_id = std::get<IdentifierNode>(lhs_expr);
				std::string_view lhs_name = lhs_id.name();
				// Named locals carry numeric identity, so pass the resolved key
				// rather than the spelling; parameters/globals keep the spelling.
				lhs_value = toVariableBase(resolvedVariableKey(lhs_name));

				// Get the struct type info from symbol table
				auto symbol = symbol_table.lookup(lhs_name);
				if (symbol && symbol->is<VariableDeclarationNode>()) {
					const auto& var_decl = symbol->as<VariableDeclarationNode>();
					const auto& decl = var_decl.declaration();
					const auto& type_node = decl.type_specifier_node();
					spaceship_lhs_type_index = type_node.type_index();
				} else if (symbol && symbol->is<DeclarationNode>()) {
					const auto& decl = symbol->as<DeclarationNode>();
					const auto& type_node = decl.type_specifier_node();
					spaceship_lhs_type_index = type_node.type_index();
				} else {
					// Can't find the variable declaration
					return ExprResult{};
				}
			} else if (std::holds_alternative<MemberAccessNode>(lhs_expr)) {
				// Member access case: p.member <=> q.member
				const auto& member_access = std::get<MemberAccessNode>(lhs_expr);

				// Generate IR for the member access expression
				ExprResult member_ir = generateMemberAccessIr(member_access);
				if (member_ir.effectiveIrType() == IrType::Void && !member_ir.size_in_bits.is_set()) {
					return ExprResult{};
				}

				// Extract the result temp var and type index
				lhs_value = std::get<TempVar>(member_ir.value);
				spaceship_lhs_type_index = member_ir.type_index;
			} else {
				// Other expression types - use the already-generated ExprResult
				if (const auto* temp_var = std::get_if<TempVar>(&lhsExprResult.value)) {
					lhs_value = *temp_var;
				} else {
					// Complex expression that doesn't produce a temp var
					return ExprResult{};
				}

				// Try to get type index from the evaluated ExprResult if available
				if (lhsExprResult.type_index.is_valid()) {
					spaceship_lhs_type_index = lhsExprResult.type_index;
				} else {
					// Can't determine type index for complex expression
					return ExprResult{};
				}
			}

			// Look up the operator<=> function in the struct
			if (const StructTypeInfo* spaceship_struct = tryGetStructTypeInfo(spaceship_lhs_type_index)) {
				const StructTypeInfo& struct_info = *spaceship_struct;

				// Find operator<=> in member functions
				const StructMemberFunction* spaceship_op = nullptr;
				for (const auto& func : struct_info.member_functions) {
					if (func.operator_kind == OverloadableOperator::Spaceship) {
						spaceship_op = &func;
						break;
					}
				}

				if (spaceship_op && spaceship_op->function_decl.is<FunctionDeclarationNode>()) {
					const auto& func_decl = spaceship_op->function_decl.as<FunctionDeclarationNode>();
					requestInlineFunctionEmission(func_decl);

					// Generate a member function call: lhs.operator<=>(rhs)
					TempVar result_var = var_counter.next();

					// Get return type from the function declaration
					const auto& return_type_node = func_decl.decl_node().type_specifier_node();
					TypeCategory return_type = return_type_node.type();
					SizeInBits return_size = return_type_node.sizeBits();

					// Defaulted operator<=> with auto return type actually returns int
					if (isPlaceholderAutoType(return_type)) {
						return_type = TypeCategory::Int;
						return_size = SizeInBits{32};
					}

					TypeSpecifierNode resolved_return_type_node = return_type_node;
					if (resolved_return_type_node.type() != return_type) {
						resolved_return_type_node = TypeSpecifierNode(return_type, TypeQualifier::None, return_size, return_type_node.token(), CVQualifier::None);
					}

					// Generate mangled name for the operator<=> call
					std::vector<TypeSpecifierNode> param_types;
					for (const auto& param_node : func_decl.parameter_nodes()) {
						if (param_node.is<DeclarationNode>()) {
							const auto& param_decl = param_node.as<DeclarationNode>();
							TypeSpecifierNode param_type = param_decl.type_specifier_node();
							resolveSelfReferentialType(param_type, spaceship_lhs_type_index);
							param_types.push_back(param_type);
						}
					}

					std::string_view mangled_name = NameMangling::generateMangledName("operator<=>", resolved_return_type_node, param_types,
						false, spaceship_struct->name, NamespaceHandle{}, func_decl.linkage(), func_decl.is_const_member_function(),
						func_decl.is_static(), func_decl.function_reference_qualifier()).view();

					// Create the call operation
					CallOp call_op = createCallOp(
						result_var,
						StringTable::getOrInternStringHandle(mangled_name),
						nativeTypeIndex(return_type).withCategory(return_type),
						return_size,
						true,
						func_decl.is_variadic());
					call_op.applyFunctionControlFlow(func_decl);

					// Determine if return slot is needed (same logic as generateFunctionCallIr)
					bool returns_struct_by_value = returnsStructByValue(return_type_node);
					bool needs_hidden_return_param = needsHiddenReturnParam(
						return_type_node, context_->isLLP64());

					FLASH_LOG_FORMAT(Codegen, Debug,
									 "Spaceship operator call: return_size={}, threshold={}, returns_struct={}, needs_hidden={}",
									 return_size, getStructReturnThreshold(context_->isLLP64()), returns_struct_by_value, needs_hidden_return_param);

					if (needs_hidden_return_param) {
						call_op.return_slot = result_var;
						FLASH_LOG(Codegen, Debug, "Using return slot for spaceship operator");
					} else {
						FLASH_LOG(Codegen, Debug, "No return slot for spaceship operator (small struct return in RAX)");
					}

					// Add the LHS object as the first argument (this pointer).
					// Member 'this' is always a pointer — never a by-value aggregate.
					IrValue this_ptr_value;
					if (const auto* string = std::get_if<StringHandle>(&lhs_value)) {
						this_ptr_value = IrValue(emitAddressOf(
							lhsCat,
							lhsSize,
							IrValue(*string),
							binaryOperatorNode.get_token()));
					} else if (const auto* local_id = std::get_if<LocalVarId>(&lhs_value)) {
						this_ptr_value = IrValue(emitAddressOf(
							lhsCat,
							lhsSize,
							IrValue(*local_id),
							binaryOperatorNode.get_token()));
					} else {
						TempVar lhs_temp = std::get<TempVar>(lhs_value);
						const bool temp_already_holds_address =
							std::holds_alternative<TempVar>(lhsExprResult.value) &&
							std::get<TempVar>(lhsExprResult.value).var_number == lhs_temp.var_number &&
							lhsExprResult.storage == ValueStorage::ContainsAddress;
						if (temp_already_holds_address) {
							this_ptr_value = IrValue(lhs_temp);
						} else {
							this_ptr_value = IrValue(emitAddressOf(
								lhsCat,
								lhsSize,
								IrValue(lhs_temp),
								binaryOperatorNode.get_token()));
						}
					}
					call_op.args.push_back(makeMemberThisCallArgument(
						spaceship_lhs_type_index.withCategory(lhsCat),
						this_ptr_value));

					// Add the RHS as the second argument
					// Check if parameter expects a reference
					TypedValue rhs_arg = toTypedValue(rhsExprResult);
					if (param_types.size() > 0) {
						// Check if first parameter is a reference
						const TypeSpecifierNode& param_type = param_types[0];
						if (param_type.is_rvalue_reference()) {
							rhs_arg.ref_qualifier = ReferenceQualifier::RValueReference;
							rhs_arg.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
						} else if (param_type.is_reference()) {
							rhs_arg.ref_qualifier = ReferenceQualifier::LValueReference;
							rhs_arg.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
						}
						if (param_type.type_index().is_valid()) {
							rhs_arg.type_index = param_type.type_index().withCategory(param_type.type());
						} else if (rhsExprResult.type_index.is_valid()) {
							rhs_arg.type_index = rhsExprResult.type_index.withCategory(rhsCat);
						}
					}
					call_op.args.push_back(rhs_arg);

					ir_.addInstruction(IrInstruction(IrOpcode::FunctionCall, std::move(call_op), binaryOperatorNode.get_token()));

					if (op == "<=>") {
						return makeExprResult(nativeTypeIndex(return_type), return_size, IrOperand{result_var}, PointerDepth{}, ValueStorage::ContainsData);
					}
					throw InternalError("rewritten comparison reached lowering without a published rewrite fact");
				}
			}
		}

		// Built-in three-way comparison for primitive types (C++20 [expr.spaceship]).
		// Integral types return std::strong_ordering; floating-point types return
		// std::partial_ordering.
		if (op == "<=>" && lhsCat != TypeCategory::Struct && rhsCat != TypeCategory::Struct) {
			const bool is_float = is_floating_point_type(lhsCat) || is_floating_point_type(rhsCat);
			const char* qualified_name = is_float ? "std::partial_ordering" : "std::strong_ordering";
			const char* unqualified_name = is_float ? "partial_ordering" : "strong_ordering";
			const StringHandle ordering_handle = StringTable::getOrInternStringHandle(qualified_name);
			const TypeInfo* ordering_type = findTypeByName(ordering_handle);
			if (!ordering_type) {
				ordering_type = findTypeByName(StringTable::getOrInternStringHandle(unqualified_name));
			}

			if (ordering_type) {
				const int ordering_size = static_cast<int>(ordering_type->getStructInfo()
															   ? ordering_type->getStructInfo()->sizeInBits().value
															   : 8);

				// Compute three-way result: (a > b) - (a < b) -> -1, 0, or 1.
				TempVar gt_temp = var_counter.next();
				TempVar lt_temp = var_counter.next();
				TempVar result_temp = var_counter.next();

				if (is_float) {
					BinaryOp gt_op{
						.lhs = toTypedValue(lhsExprResult),
						.rhs = toTypedValue(rhsExprResult),
						.result = gt_temp,
					};
					ir_.addInstruction(IrInstruction(IrOpcode::FloatGreaterThan, std::move(gt_op), binaryOperatorNode.get_token()));

					BinaryOp lt_op{
						.lhs = toTypedValue(lhsExprResult),
						.rhs = toTypedValue(rhsExprResult),
						.result = lt_temp,
					};
					ir_.addInstruction(IrInstruction(IrOpcode::FloatLessThan, std::move(lt_op), binaryOperatorNode.get_token()));

					BinaryOp sub_op{
						.lhs = makeTypedValue(TypeCategory::Char, SizeInBits{8}, gt_temp),
						.rhs = makeTypedValue(TypeCategory::Char, SizeInBits{8}, lt_temp),
						.result = result_temp,
					};
					ir_.addInstruction(IrInstruction(IrOpcode::Subtract, std::move(sub_op), binaryOperatorNode.get_token()));

					TempVar lhs_nan_temp = var_counter.next();
					TempVar rhs_nan_temp = var_counter.next();
					TempVar unordered_temp = var_counter.next();

					BinaryOp lhs_nan_op{
						.lhs = toTypedValue(lhsExprResult),
						.rhs = toTypedValue(lhsExprResult),
						.result = lhs_nan_temp,
					};
					ir_.addInstruction(IrInstruction(IrOpcode::FloatNotEqual, std::move(lhs_nan_op), binaryOperatorNode.get_token()));

					BinaryOp rhs_nan_op{
						.lhs = toTypedValue(rhsExprResult),
						.rhs = toTypedValue(rhsExprResult),
						.result = rhs_nan_temp,
					};
					ir_.addInstruction(IrInstruction(IrOpcode::FloatNotEqual, std::move(rhs_nan_op), binaryOperatorNode.get_token()));

					BinaryOp unordered_op{
						.lhs = makeTypedValue(TypeCategory::Bool, SizeInBits{8}, lhs_nan_temp),
						.rhs = makeTypedValue(TypeCategory::Bool, SizeInBits{8}, rhs_nan_temp),
						.result = unordered_temp,
					};
					ir_.addInstruction(IrInstruction(IrOpcode::BitwiseOr, std::move(unordered_op), binaryOperatorNode.get_token()));

					static size_t builtin_spaceship_counter = 0;
					auto unordered_label = StringTable::createStringHandle(
						StringBuilder().append("spaceship_unordered_").append(builtin_spaceship_counter));
					auto end_label = StringTable::createStringHandle(
						StringBuilder().append("spaceship_end_").append(builtin_spaceship_counter));
					builtin_spaceship_counter++;

					CondBranchOp unordered_branch;
					unordered_branch.label_true = unordered_label;
					unordered_branch.label_false = end_label;
					unordered_branch.condition = makeTypedValue(TypeCategory::Bool, SizeInBits{8}, unordered_temp);
					ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, std::move(unordered_branch), binaryOperatorNode.get_token()));

					ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = unordered_label}, binaryOperatorNode.get_token()));

					AssignmentOp assign_unordered_op;
					assign_unordered_op.result = result_temp;
					assign_unordered_op.lhs = makeTypedValue(TypeCategory::Char, SizeInBits{8}, result_temp);
					assign_unordered_op.rhs = makeTypedValue(TypeCategory::Char, SizeInBits{8}, 0x80ULL);
					ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_unordered_op), binaryOperatorNode.get_token()));

					ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = end_label}, binaryOperatorNode.get_token()));
				} else {
					const bool is_unsigned = is_unsigned_integer_type(lhsCat) || is_unsigned_integer_type(rhsCat);
					const IrOpcode gt_opcode = is_unsigned ? IrOpcode::UnsignedGreaterThan : IrOpcode::GreaterThan;
					const IrOpcode lt_opcode = is_unsigned ? IrOpcode::UnsignedLessThan : IrOpcode::LessThan;

					BinaryOp gt_op{
						.lhs = toTypedValue(lhsExprResult),
						.rhs = toTypedValue(rhsExprResult),
						.result = gt_temp,
					};
					ir_.addInstruction(IrInstruction(gt_opcode, std::move(gt_op), binaryOperatorNode.get_token()));

					BinaryOp lt_op{
						.lhs = toTypedValue(lhsExprResult),
						.rhs = toTypedValue(rhsExprResult),
						.result = lt_temp,
					};
					ir_.addInstruction(IrInstruction(lt_opcode, std::move(lt_op), binaryOperatorNode.get_token()));
					BinaryOp sub_op{
						.lhs = makeTypedValue(TypeCategory::Char, SizeInBits{8}, gt_temp),
						.rhs = makeTypedValue(TypeCategory::Char, SizeInBits{8}, lt_temp),
						.result = result_temp,
					};
					ir_.addInstruction(IrInstruction(IrOpcode::Subtract, std::move(sub_op), binaryOperatorNode.get_token()));
				}

				return makeExprResult(ordering_type->type_index_, SizeInBits{ordering_size},
									  IrOperand{result_temp}, PointerDepth{}, ValueStorage::ContainsData);
			}
		}

		// If we get here, operator<=> is not defined or not found
		if (can_try_spaceship_rewrite) {
			throwOperatorOverloadNotFoundDiagnostic(*context_, binaryOperatorNode.get_token(), op);
		}
	}

	// Try to get pointer depth for pointer arithmetic
	int lhs_pointer_depth = 0;
	bool lhs_is_array_object = false;
	const TypeSpecifierNode* lhs_type_node = nullptr;
	std::optional<TypeSpecifierNode> lhs_fallback_type_node;
	if (binaryOperatorNode.get_lhs().is<ExpressionNode>()) {
		const ExpressionNode& lhs_expr = binaryOperatorNode.get_lhs().as<ExpressionNode>();
		if (std::holds_alternative<IdentifierNode>(lhs_expr)) {
			const auto& lhs_id = std::get<IdentifierNode>(lhs_expr);
			auto symbol = lookupSymbol(lhs_id.name());
			if (symbol && symbol->is<VariableDeclarationNode>()) {
				const auto& var_decl = symbol->as<VariableDeclarationNode>();
				const auto& decl = var_decl.declaration();
				const auto& type_node = decl.type_specifier_node();
				lhs_pointer_depth = static_cast<int>(type_node.runtime_pointer_depth());
				// Arrays decay to pointers in expressions - treat them as pointer_depth == 1
				lhs_is_array_object = sema_.declarationDenotesArrayObject(decl);
				if (lhs_pointer_depth == 0 && lhs_is_array_object) {
					lhs_pointer_depth = 1;
				}
				lhs_type_node = &type_node;
			} else if (symbol && symbol->is<DeclarationNode>()) {
				const auto& decl = symbol->as<DeclarationNode>();
				const auto& type_node = decl.type_specifier_node();
				lhs_pointer_depth = static_cast<int>(type_node.runtime_pointer_depth());
				// Arrays decay to pointers in expressions - treat them as pointer_depth == 1
				lhs_is_array_object = sema_.declarationDenotesArrayObject(decl);
				if (lhs_pointer_depth == 0 && lhs_is_array_object) {
					lhs_pointer_depth = 1;
				}
				lhs_type_node = &type_node;
			}
		}
	}

	// Fallback: use the evaluated ExprResult pointer depth for expressions like
	// &member or function calls returning pointers.
	if (lhs_pointer_depth == 0) {
		lhs_pointer_depth = lhsExprResult.pointer_depth.value;
	}
	if (lhs_pointer_depth == 0) {
		TypeSpecifierQueryResult lhs_type_query = sema_.parserSemanticServices().getExpressionTypeQuery(binaryOperatorNode.get_lhs());
		if (lhs_type_query.state == TypeSpecifierQueryResult::State::Available &&
			lhs_type_query.type.has_value()) {
			lhs_pointer_depth = static_cast<int>(lhs_type_query.type->runtime_pointer_depth());
		}
	}

	// Try to get pointer depth and type node for RHS as well (for ptr - ptr and int + ptr)
	int rhs_pointer_depth = 0;
	bool rhs_is_array_object = false;
	const TypeSpecifierNode* rhs_type_node = nullptr;
	std::optional<TypeSpecifierNode> rhs_fallback_type_node;
	if (binaryOperatorNode.get_rhs().is<ExpressionNode>()) {
		const ExpressionNode& rhs_expr = binaryOperatorNode.get_rhs().as<ExpressionNode>();
		if (std::holds_alternative<IdentifierNode>(rhs_expr)) {
			const auto& rhs_id = std::get<IdentifierNode>(rhs_expr);
			auto symbol = lookupSymbol(rhs_id.name());
			if (symbol && symbol->is<VariableDeclarationNode>()) {
				const auto& var_decl = symbol->as<VariableDeclarationNode>();
				const auto& decl = var_decl.declaration();
				const auto& type_node = decl.type_specifier_node();
				rhs_is_array_object = sema_.declarationDenotesArrayObject(decl);
				rhs_pointer_depth = rhs_is_array_object
					? 1
					: static_cast<int>(type_node.runtime_pointer_depth());
				rhs_type_node = &type_node;
			} else if (symbol && symbol->is<DeclarationNode>()) {
				const auto& decl = symbol->as<DeclarationNode>();
				const auto& type_node = decl.type_specifier_node();
				rhs_is_array_object = sema_.declarationDenotesArrayObject(decl);
				rhs_pointer_depth = rhs_is_array_object
					? 1
					: static_cast<int>(type_node.runtime_pointer_depth());
				rhs_type_node = &type_node;
			}
		}
	}
	if (rhs_pointer_depth == 0) {
		rhs_pointer_depth = rhsExprResult.pointer_depth.value;
	}
	if (rhs_pointer_depth == 0) {
		TypeSpecifierQueryResult rhs_type_query = sema_.parserSemanticServices().getExpressionTypeQuery(binaryOperatorNode.get_rhs());
		if (rhs_type_query.state == TypeSpecifierQueryResult::State::Available &&
			rhs_type_query.type.has_value()) {
			rhs_pointer_depth = static_cast<int>(rhs_type_query.type->runtime_pointer_depth());
		}
	}
	if (auto binary_type_specs = tryGetBinaryOperatorTypeSpecs(); binary_type_specs.has_value()) {
		if (lhs_pointer_depth == 0 && binary_type_specs->first.runtime_pointer_depth() > 0) {
			lhs_fallback_type_node = binary_type_specs->first;
			lhs_pointer_depth = static_cast<int>(lhs_fallback_type_node->runtime_pointer_depth());
			if (!lhs_type_node) {
				lhs_type_node = &*lhs_fallback_type_node;
			}
		}
		if (rhs_pointer_depth == 0 && binary_type_specs->second.runtime_pointer_depth() > 0) {
			rhs_fallback_type_node = binary_type_specs->second;
			rhs_pointer_depth = static_cast<int>(rhs_fallback_type_node->runtime_pointer_depth());
			if (!rhs_type_node) {
				rhs_type_node = &*rhs_fallback_type_node;
			}
		}
	}
	// The canonical shape is the last word on pointer presence. A reference to a
	// pointer-to-array and any other pointer shape the flat declarator depth
	// missed still enters pointer comparison and pointer arithmetic at its real
	// depth, never as a 32-bit scalar.
	if (lhs_pointer_depth == 0 && lhs_pointer_shape.isPointer()) {
		lhs_pointer_depth = lhs_pointer_shape.depth;
	}
	if (rhs_pointer_depth == 0 && rhs_pointer_shape.isPointer()) {
		rhs_pointer_depth = rhs_pointer_shape.depth;
	}
	// [conv.array] turns an array operand into a one-level pointer before
	// pointer arithmetic selects its candidate, including subscripts such as
	// `grid[1]` whose own result type is still the row array.
	if (lhs_pointer_depth == 0 && lhs_operand_is_array) {
		lhs_pointer_depth = 1;
	}
	if (rhs_pointer_depth == 0 && rhs_operand_is_array) {
		rhs_pointer_depth = 1;
	}
	// C++20 [expr.add]/1 defines pointer plus integer and pointer minus pointer;
	// two pointer operands have no built-in candidate.
	if (op == "+" && lhs_operand_is_pointer && rhs_operand_is_pointer) {
		throwOperatorOverloadNotFoundDiagnostic(*context_, binaryOperatorNode.get_token(), op);
	}

	auto makeNullPointerExpr = [&](const ExprResult& pointer_expr, int pointer_depth) {
		TypeIndex pointer_type_index = pointer_expr.type_index;
		if (!pointer_type_index.is_valid()) {
			pointer_type_index = nativeTypeIndex(pointer_expr.category());
		}
		return makeExprResult(
			pointer_type_index,
			SizeInBits{64},
			IrOperand{0ULL},
			PointerDepth{pointer_depth > 0 ? pointer_depth : 1},
			ValueStorage::ContainsData);
	};

	// A null pointer constant compared with a data-member pointer must use the
	// all-bits-one sentinel that null member-pointer initialization stores, not
	// a raw zero offset: `&D::first` designates the member at offset zero and is
	// therefore a valid non-null pointer-to-member.
	bool is_member_object_pointer_null_comparison = false;
	if (op == "==" || op == "!=") {
		const bool lhs_is_null_pointer_constant = AstToIr::isNullPointerConstantExpr(lhsExprResult, binaryOperatorNode.get_lhs());
		const bool rhs_is_null_pointer_constant = AstToIr::isNullPointerConstantExpr(rhsExprResult, binaryOperatorNode.get_rhs());
		if (operandIsMemberObjectPointer(lhsExprResult, binaryOperatorNode.get_lhs()) && rhs_is_null_pointer_constant) {
			rhsExprResult = generateTypeConversion(rhsExprResult, TypeCategory::Nullptr, TypeCategory::MemberObjectPointer, binaryOperatorNode.get_token());
			rhsSize = rhsExprResult.size_in_bits.value;
			lhsCat = TypeCategory::MemberObjectPointer;
			rhsCat = TypeCategory::MemberObjectPointer;
			is_member_object_pointer_null_comparison = true;
		} else if (operandIsMemberObjectPointer(rhsExprResult, binaryOperatorNode.get_rhs()) && lhs_is_null_pointer_constant) {
			lhsExprResult = generateTypeConversion(lhsExprResult, TypeCategory::Nullptr, TypeCategory::MemberObjectPointer, binaryOperatorNode.get_token());
			lhsSize = lhsExprResult.size_in_bits.value;
			lhsCat = TypeCategory::MemberObjectPointer;
			rhsCat = TypeCategory::MemberObjectPointer;
			is_member_object_pointer_null_comparison = true;
		} else if (lhs_pointer_depth > 0 && rhs_is_null_pointer_constant) {
			rhsExprResult = makeNullPointerExpr(lhsExprResult, lhs_pointer_depth);
			rhs_pointer_depth = lhs_pointer_depth;
			rhsSize = rhsExprResult.size_in_bits.value;
			rhsCat = rhsExprResult.category();
		} else if (rhs_pointer_depth > 0 && lhs_is_null_pointer_constant) {
			lhsExprResult = makeNullPointerExpr(rhsExprResult, rhs_pointer_depth);
			lhs_pointer_depth = rhs_pointer_depth;
			lhsSize = lhsExprResult.size_in_bits.value;
			lhsCat = lhsExprResult.category();
		}
	}
	const bool is_pointer_comparison =
		(op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=") &&
		lhs_pointer_depth > 0 &&
		rhs_pointer_depth > 0;

	// Special handling for pointer subtraction (ptr - ptr)
	// Result is ptrdiff_t (number of elements between pointers)
	if (op == "-" && lhs_pointer_depth > 0 && rhs_pointer_depth > 0) {
		// Both sides are pointers - this is pointer difference
		// C++ standard: (ptr1 - ptr2) / sizeof(*ptr1) gives element count
		// Result type is ptrdiff_t (signed long, 64-bit on x64)

		// Step 1: Subtract the pointers (gives byte difference)
		TempVar byte_diff = var_counter.next();
		BinaryOp sub_op{
			.lhs = makeTypedValue(lhsCat, SizeInBits{64}, toIrValue(lhsExprResult.value)),
			.rhs = makeTypedValue(rhsCat, SizeInBits{64}, toIrValue(rhsExprResult.value)),
			.result = byte_diff,
		};
		ir_.addInstruction(IrInstruction(IrOpcode::Subtract, std::move(sub_op), binaryOperatorNode.get_token()));

		// Step 2: Determine element size using existing getPointerElementSize function
		// Note: lhs_type_node->size_in_bits() returns the POINTER size (64), not the
		// pointee size. Use getPointerElementSize which correctly uses the base type size.
		size_t element_size;
		if (lhs_array_decay_step.has_value()) {
			element_size = static_cast<size_t>(lhs_array_decay_step->element_size_bits / 8);
		} else if (lhs_pointer_depth > 1) {
			element_size = 8; // Multi-level pointer: element is a pointer
		} else if (lhs_type_node) {
			element_size = static_cast<size_t>(getPointerElementSize(lhs_type_node->type_index(), lhs_pointer_depth));
		} else {
			int base_size_bits = get_type_size_bits(lhsCat);
			element_size = static_cast<size_t>(base_size_bits / 8);
			if (element_size == 0)
				element_size = 1;
		}

		// Step 3: Divide byte difference by element size to get element count
		TempVar result_var = var_counter.next();
		BinaryOp div_op{
			.lhs = makeTypedValue(TypeCategory::Long, SizeInBits{64}, byte_diff),
			.rhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, static_cast<unsigned long long>(element_size)),
			.result = result_var,
		};
		ir_.addInstruction(IrInstruction(IrOpcode::Divide, std::move(div_op), binaryOperatorNode.get_token()));

		const TypeCategory diff_cat = (g_target_data_model == TargetDataModel::LLP64) ? TypeCategory::LongLong : TypeCategory::Long;
		return makeExprResult(nativeTypeIndex(diff_cat), SizeInBits{64}, IrOperand{result_var}, PointerDepth{}, ValueStorage::ContainsData);
	}

	// Special handling for pointer arithmetic (ptr + int or ptr - int)
	// Only apply if LHS is actually a pointer (has pointer_depth > 0)
	// NOT for regular 64-bit integers like long, even though they are also 64 bits
	if ((op == "+" || op == "-") && lhsSize == 64 && lhs_pointer_depth > 0 && is_integer_type(rhsCat)) {
		// Left side is a pointer (64-bit with pointer_depth > 0), right side is integer
		// Result should be a pointer (64-bit)
		// Need to scale the offset by sizeof(pointed-to-type)

		// Determine element size
		// Note: lhs_type_node->size_in_bits() returns the POINTER size (64), not the
		// pointee size. Use getPointerElementSize which correctly uses the base type size.
		size_t element_size = 0;
		if (lhs_array_decay_step.has_value()) {
			element_size = static_cast<size_t>(lhs_array_decay_step->element_size_bits / 8);
		} else if (lhs_type_node) {
			if (const std::optional<TypeSpecifierNode> pointee =
					sema_.builtinDereferenceResultType(*lhs_type_node);
				pointee.has_value()) {
				const int pointee_size_bits = getTypeSpecSizeBits(*pointee);
				if (pointee_size_bits > 0) {
					element_size = static_cast<size_t>(pointee_size_bits / 8);
				}
			}
		}
		if (element_size == 0 && lhs_pointer_depth > 1) {
			// Multi-level pointer: element is a pointer, so 8 bytes
			element_size = 8;
		} else if (element_size == 0 && lhs_type_node) {
			element_size = static_cast<size_t>(getPointerElementSize(lhs_type_node->type_index(), lhs_pointer_depth));
		} else if (element_size == 0) {
			// Fallback: derive element size from operand's base type
			int base_size_bits = get_type_size_bits(lhsCat);
			element_size = base_size_bits / 8;
			if (element_size == 0)
				element_size = 1; // Safety: avoid zero-size elements
		}

		// Scale the offset: offset_scaled = offset * element_size
		TempVar scaled_offset = var_counter.next();

		// Use typed BinaryOp for the multiply operation
		BinaryOp scale_op{
			.lhs = toTypedValue(rhsExprResult),
			.rhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, static_cast<unsigned long long>(element_size)),
			.result = scaled_offset,
		};
		ir_.addInstruction(IrInstruction(IrOpcode::Multiply, std::move(scale_op), binaryOperatorNode.get_token()));

		// Now add the scaled offset to the pointer
		TempVar result_var = var_counter.next();

		// Use typed BinaryOp for pointer addition/subtraction
		BinaryOp ptr_arith_op{
			.lhs = makeTypedValue(lhsCat, SizeInBits{lhsSize}, toIrValue(lhsExprResult.value)),
			.rhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, scaled_offset),
			.result = result_var,
		};

		IrOpcode ptr_opcode = (op == "+") ? IrOpcode::Add : IrOpcode::Subtract;
		ir_.addInstruction(IrInstruction(ptr_opcode, std::move(ptr_arith_op), binaryOperatorNode.get_token()));

		if (lhs_operand_is_array && lhs_array_decay_step.has_value()) {
			// Publish the decayed pointer-to-element type from the canonical
			// operand shape, not a pointer to the flat base category.
			const TypeSpecifierNode source = operandTypeSource(lhs_type_node, lhsExprResult.type_index, lhsCat);
			const TypeSpecifierNode result_type = buildDecayedOperandType(source, *lhs_array_decay_step);
			return makeExprResult(result_type.type_index().withCategory(result_type.type()), SizeInBits{64}, IrOperand{result_var},
				PointerDepth{static_cast<int>(result_type.runtime_pointer_depth())}, ValueStorage::ContainsData);
		}
		// A pointer expression keeps its own pointer depth. An array operand that
		// lost its declaration type keeps the decayed one-level pointer.
		const int result_pointer_depth = lhs_operand_is_array ? 1 : lhs_pointer_depth;
		return makeExprResult(nativeTypeIndex(lhsCat), SizeInBits{64}, IrOperand{result_var}, PointerDepth{result_pointer_depth}, ValueStorage::ContainsData);
	}

	// Special handling for commutative pointer arithmetic: int + ptr
	// C++20 [expr.add]/4: addition is commutative for pointer + integer.
	// Sema correctly returns the pointer type for this form; codegen must
	// mirror the ptr + int path but take type metadata from the RHS.
	if (op == "+" && rhsSize == 64 && rhs_pointer_depth > 0 && is_integer_type(lhsCat)) {
		// Right side is the pointer, left side is the integer offset.
		size_t element_size = 0;
		if (rhs_array_decay_step.has_value()) {
			element_size = static_cast<size_t>(rhs_array_decay_step->element_size_bits / 8);
		} else if (rhs_type_node) {
			if (const std::optional<TypeSpecifierNode> pointee =
					sema_.builtinDereferenceResultType(*rhs_type_node);
				pointee.has_value()) {
				const int pointee_size_bits = getTypeSpecSizeBits(*pointee);
				if (pointee_size_bits > 0) {
					element_size = static_cast<size_t>(pointee_size_bits / 8);
				}
			}
		}
		if (element_size == 0 && rhs_pointer_depth > 1) {
			element_size = 8;
		} else if (element_size == 0 && rhs_type_node) {
			element_size = static_cast<size_t>(getPointerElementSize(rhs_type_node->type_index(), rhs_pointer_depth));
		} else if (element_size == 0) {
			int base_size_bits = get_type_size_bits(rhsCat);
			element_size = base_size_bits / 8;
			if (element_size == 0)
				element_size = 1;
		}

		TempVar scaled_offset = var_counter.next();
		BinaryOp scale_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, static_cast<unsigned long long>(element_size)),
			.result = scaled_offset,
		};
		ir_.addInstruction(IrInstruction(IrOpcode::Multiply, std::move(scale_op), binaryOperatorNode.get_token()));

		TempVar result_var = var_counter.next();
		BinaryOp ptr_arith_op{
			.lhs = makeTypedValue(rhsCat, SizeInBits{rhsSize}, toIrValue(rhsExprResult.value)),
			.rhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, scaled_offset),
			.result = result_var,
		};
		ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(ptr_arith_op), binaryOperatorNode.get_token()));

		if (rhs_operand_is_array && rhs_array_decay_step.has_value()) {
			const TypeSpecifierNode source = operandTypeSource(rhs_type_node, rhsExprResult.type_index, rhsCat);
			const TypeSpecifierNode result_type = buildDecayedOperandType(source, *rhs_array_decay_step);
			return makeExprResult(result_type.type_index().withCategory(result_type.type()), SizeInBits{64}, IrOperand{result_var},
				PointerDepth{static_cast<int>(result_type.runtime_pointer_depth())}, ValueStorage::ContainsData);
		}
		// Return pointer type with 64-bit size, preserving pointer depth from RHS
		const int result_pointer_depth = rhs_operand_is_array ? 1 : rhs_pointer_depth;
		return makeExprResult(nativeTypeIndex(rhsCat), SizeInBits{64}, IrOperand{result_var}, PointerDepth{result_pointer_depth}, ValueStorage::ContainsData);
	}

	// Special handling for pointer compound assignment (ptr += int or ptr -= int)
	// MUST be before type promotions to avoid truncating the pointer
	auto markReferenceLhs = [&](TypedValue& lhs) {
		bool is_reference = false;
		if (const auto* string = std::get_if<StringHandle>(&lhs.value)) {
			is_reference = isVariableReference(StringTable::getStringView(*string));
		} else if (const auto* local_id = std::get_if<LocalVarId>(&lhs.value)) {
			if (const DeclarationNode* decl = localDeclarationFor(*local_id)) {
				is_reference = decl->type_specifier_node().is_reference() ||
					decl->type_specifier_node().is_rvalue_reference();
			}
		}
		if (is_reference) {
			lhs.ref_qualifier = ReferenceQualifier::LValueReference;
		}
	};

	if ((op == "+=" || op == "-=") && lhsSize == 64 && lhs_pointer_depth > 0 && is_integer_type(rhsCat) && lhs_type_node) {
		// Left side is a pointer (64-bit), right side is integer
		// Need to scale the offset by sizeof(pointed-to-type)
		FLASH_LOG_FORMAT(Codegen, Debug, "[PTR_ARITH_DEBUG] Compound assignment: lhsSize={}, pointer_depth={}, rhsType={}", lhsSize, lhs_pointer_depth, static_cast<int>(rhsCat));

		// Determine element size using the pointee type, not the pointer object size.
		size_t element_size;
		if (lhs_pointer_depth > 1) {
			element_size = 8; // Multi-level pointer
		} else {
			element_size = static_cast<size_t>(getPointerElementSize(lhs_type_node->type_index(), lhs_pointer_depth));
		}

		// Scale the offset: offset_scaled = offset * element_size
		TempVar scaled_offset = var_counter.next();
		BinaryOp scale_op{
			.lhs = toTypedValue(rhsExprResult),
			.rhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, static_cast<unsigned long long>(element_size)),
			.result = scaled_offset,
		};
		ir_.addInstruction(IrInstruction(IrOpcode::Multiply, std::move(scale_op), binaryOperatorNode.get_token()));

		// ptr = ptr + scaled_offset (or ptr - scaled_offset)
		TempVar result_var = var_counter.next();
		BinaryOp ptr_arith_op{
			.lhs = makeTypedValue(lhsCat, SizeInBits{lhsSize}, toIrValue(lhsExprResult.value)),
			.rhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, scaled_offset),
			.result = result_var,
		};

		IrOpcode ptr_opcode = (op == "+=") ? IrOpcode::Add : IrOpcode::Subtract;
		ir_.addInstruction(IrInstruction(ptr_opcode, std::move(ptr_arith_op), binaryOperatorNode.get_token()));

		// Store result back to LHS (must be a variable)
		if (std::holds_alternative<StringHandle>(lhsExprResult.value) ||
			std::holds_alternative<LocalVarId>(lhsExprResult.value)) {
			const IrValue lhs_value = toIrValue(lhsExprResult.value);
			AssignmentOp assign_op;
			if (const auto* string = std::get_if<StringHandle>(&lhs_value)) {
				assign_op.result = *string;
			} else {
				assign_op.result = std::get<LocalVarId>(lhs_value);
			}
			assign_op.lhs = makeTypedValue(lhsCat, SizeInBits{lhsSize}, lhs_value);
			markReferenceLhs(assign_op.lhs);

			assign_op.rhs = makeTypedValue(lhsCat, SizeInBits{lhsSize}, result_var);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), binaryOperatorNode.get_token()));
		} else if (std::holds_alternative<TempVar>(lhsExprResult.value)) {
			AssignmentOp assign_op;
			assign_op.result = std::get<TempVar>(lhsExprResult.value);
			assign_op.lhs = toTypedValue(lhsExprResult);

			TempVar lhs_temp = std::get<TempVar>(lhsExprResult.value);
			if (isTempVarReference(lhs_temp)) {
				assign_op.lhs.ref_qualifier = isTempVarRValueReference(lhs_temp)
					? ReferenceQualifier::RValueReference : ReferenceQualifier::LValueReference;
			}

			assign_op.rhs = makeTypedValue(lhsCat, SizeInBits{lhsSize}, result_var);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), binaryOperatorNode.get_token()));
		}

		// Return the pointer result
		return makeExprResult(nativeTypeIndex(lhsCat), SizeInBits{lhsSize}, IrOperand{result_var}, PointerDepth{}, ValueStorage::ContainsData);
	}

	// Apply integer promotions and find common type
	// BUT: Skip type promotion for pointer assignments (ptr = ptr_expr)
	// Pointers should not be converted to common types
	if (op == "=" && lhsSize == 64 && lhs_pointer_depth > 0 &&
		!(lhsExprResult.storage == ValueStorage::ContainsAddress && resultHoldsAddressOnlyValue(lhsExprResult))) {
		// This is a pointer assignment - no type conversions needed
		// Just assign the RHS to the LHS directly
		FLASH_LOG_FORMAT(Codegen, Debug, "[PTR_ARITH_DEBUG] Pointer assignment: lhsSize={}, pointer_depth={}", lhsSize, lhs_pointer_depth);

		// Get the assignment target (must be a variable)
		if (std::holds_alternative<StringHandle>(lhsExprResult.value) ||
			std::holds_alternative<LocalVarId>(lhsExprResult.value)) {
			const IrValue lhs_value = toIrValue(lhsExprResult.value);
			AssignmentOp assign_op;
			if (const auto* string = std::get_if<StringHandle>(&lhs_value)) {
				assign_op.result = *string;
			} else {
				assign_op.result = std::get<LocalVarId>(lhs_value);
			}
			assign_op.lhs = makeTypedValue(lhsCat, SizeInBits{lhsSize}, lhs_value);
			markReferenceLhs(assign_op.lhs);

			assign_op.rhs = toTypedValue(rhsExprResult);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), binaryOperatorNode.get_token()));
			// Return the assigned value
			return makeExprResult(nativeTypeIndex(lhsCat), SizeInBits{lhsSize}, lhsExprResult.value, PointerDepth{}, ValueStorage::ContainsData);
		} else if (std::holds_alternative<TempVar>(lhsExprResult.value)) {
			// A qualified global/static member lowers to a loaded temp that still
			// carries Global lvalue metadata; store through the global rather than
			// overwriting the loaded value.
			if (auto global_name = tryGetGlobalLValueName(lhsExprResult); global_name.has_value()) {
				TempVar store_temp = var_counter.next();
				AssignmentOp materialize_store;
				materialize_store.result = store_temp;
				materialize_store.lhs = makeTypedValue(lhsCat, SizeInBits{lhsSize}, store_temp);
				materialize_store.rhs = toTypedValue(rhsExprResult);
				ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(materialize_store), binaryOperatorNode.get_token()));

				std::vector<IrOperand> store_operands;
				store_operands.emplace_back(*global_name);
				store_operands.emplace_back(store_temp);
				ir_.addInstruction(IrOpcode::GlobalStore, std::move(store_operands), binaryOperatorNode.get_token());

				GlobalStaticBindingInfo binding;
				binding.is_global_or_static = true;
				binding.store_name = *global_name;
				binding.type_index = TypeIndex{0, lhsCat};
				binding.size_in_bits = SizeInBits{lhsSize};
				return makeGlobalAssignmentResultLValue(binding);
			}
			[[maybe_unused]] TempVar result_var = var_counter.next();
			AssignmentOp assign_op;
			assign_op.result = std::get<TempVar>(lhsExprResult.value);
			assign_op.lhs = toTypedValue(lhsExprResult);

			TempVar lhs_temp = std::get<TempVar>(lhsExprResult.value);
			if (isTempVarReference(lhs_temp)) {
				assign_op.lhs.ref_qualifier = isTempVarRValueReference(lhs_temp)
					? ReferenceQualifier::RValueReference : ReferenceQualifier::LValueReference;
			}

			assign_op.rhs = toTypedValue(rhsExprResult);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), binaryOperatorNode.get_token()));
			// Return the assigned value
			return makeExprResult(nativeTypeIndex(lhsCat), SizeInBits{lhsSize}, IrOperand{std::get<TempVar>(lhsExprResult.value)}, PointerDepth{}, ValueStorage::ContainsData);
		}
	}

	// Special handling for assignment: convert RHS to LHS type instead of finding common type
	// For assignment, we don't want to promote the LHS
	if (op == "=") {
		if (lhsCat == TypeCategory::Struct && rhsCat == TypeCategory::Struct && lhsExprResult.type_index.is_valid() && rhsExprResult.type_index.is_valid() && lhsExprResult.type_index == rhsExprResult.type_index) {
			if (const StructTypeInfo* struct_info = tryGetStructTypeInfo(lhsExprResult.type_index)) {
				diagnoseDeletedSameTypeAssignmentUsage(
					*context_, *struct_info, shouldPreferMoveAssignment(rhsExprResult), binaryOperatorNode.get_token());
			}
		}

		// Convert RHS to LHS type if they differ — lhsType is the ground truth for the destination.
		// Phase 15: prefer sema annotation; log warning on fallback for arithmetic types.
		if (rhsCat != lhsCat && !member_object_pointer_null_assignment) {
			if (!tryGlobalSemaConv(rhsExprResult, binaryOperatorNode.get_rhs(), lhsCat)) {
				if (sema_normalized_current_function_ &&
					(is_standard_arithmetic_type(rhsCat) || rhsCat == TypeCategory::Enum) &&
					is_standard_arithmetic_type(lhsCat))
					throw InternalError(std::string("Phase 15: sema missed local assignment (") + std::string(getTypeName(rhsCat)) + " -> " + std::string(getTypeName(lhsCat)) + ")");
				rhsExprResult = generateTypeConversion(rhsExprResult, rhsCat, lhsCat, binaryOperatorNode.get_token());
			}
		}

		// A conditional glvalue evaluated in LValueAddress context carries the
		// selected object's address in an address-only temporary. Store through
		// that address; assigning to the temporary itself would only overwrite
		// the selector slot and would violate [expr.cond]'s glvalue semantics.
		if (lhsExprResult.storage == ValueStorage::ContainsAddress &&
			resultHoldsAddressOnlyValue(lhsExprResult)) {
			// Sema rejects a non-lvalue assignment target before codegen
			// (AssignmentRequiresModifiableLvalue), so the selected conditional
			// glvalue is a modifiable lvalue here.
			const auto* lhs_address = std::get_if<TempVar>(&lhsExprResult.value);
			if (!lhs_address) {
				throw InternalError("Address-only assignment LHS must be held in a temporary");
			}

			ExprResult materialized_rhs = materializeAddressResultForValueContext(
				rhsExprResult,
				lhsExprResult.type_index,
				lhsCat,
				SizeInBits{lhsSize},
				lhsExprResult.pointer_depth,
				ReferenceQualifier::None,
				binaryOperatorNode.get_token());
			TypedValue value = toTypedValue(materialized_rhs);
			value.type_index = lhsExprResult.type_index.withCategory(lhsCat);
			value.setType(lhsCat);
			value.size_in_bits = SizeInBits{lhsSize};
			value.pointer_depth = lhsExprResult.pointer_depth;
			emitDereferenceStore(
				value,
				lhsCat,
				lhsSize,
				*lhs_address,
				binaryOperatorNode.get_token());
			return rhsExprResult;
		}

		// Now both are the same type, create assignment
		AssignmentOp assign_op;
		// Extract the LHS value directly (it's either StringHandle or TempVar)
		if (const auto* string = std::get_if<StringHandle>(&lhsExprResult.value)) {
			assign_op.result = *string;
		} else if (const auto* temp_var = std::get_if<TempVar>(&lhsExprResult.value)) {
			assign_op.result = *temp_var;
		} else if (const auto* local_id = std::get_if<LocalVarId>(&lhsExprResult.value)) {
			assign_op.result = *local_id;
		} else {
			// LHS is an immediate value - this shouldn't happen for valid assignments
			throw InternalError("Assignment LHS cannot be an immediate value");
			return ExprResult{};
		}
		assign_op.lhs = toTypedValue(lhsExprResult);
		assign_op.rhs = toTypedValue(rhsExprResult);
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), binaryOperatorNode.get_token()));
		// Assignment expression returns the LHS (the assigned-to value)
		if (auto global_name = tryGetGlobalLValueName(lhsExprResult); global_name.has_value()) {
			TempVar store_temp = var_counter.next();
			AssignmentOp materialize_store;
			materialize_store.result = store_temp;
			materialize_store.lhs = makeTypedValue(lhsCat, SizeInBits{lhsSize}, store_temp);
			materialize_store.rhs = toTypedValue(rhsExprResult);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(materialize_store), binaryOperatorNode.get_token()));

			std::vector<IrOperand> store_operands;
			store_operands.emplace_back(*global_name);
			store_operands.emplace_back(store_temp);
			ir_.addInstruction(IrOpcode::GlobalStore, std::move(store_operands), binaryOperatorNode.get_token());

			GlobalStaticBindingInfo binding;
			binding.is_global_or_static = true;
			binding.store_name = *global_name;
			binding.type_index = TypeIndex{0, lhsCat};
			binding.size_in_bits = SizeInBits{lhsSize};
			return makeGlobalAssignmentResultLValue(binding);
		}
		return lhsExprResult;
	}

	// C++20 [expr.shift]: shift operands undergo independent integral promotions,
	// NOT usual arithmetic conversions.  The result type is the promoted LHS type.
	const bool is_shift_op = (op == "<<" || op == ">>" || op == "<<=" || op == ">>=");
	// The expression result type is a separate semantic fact from the operand
	// conversion type. Result-type consumers read it; it never drives operand
	// conversions.
	const std::optional<TypeSpecifierNode> published_result_type =
		sema_.getExpressionType(ASTNode(&expression_node));
	// Boundary 4: the operand conversion type is a semantic fact. It is distinct
	// from the expression result type (bool for comparisons, promoted LHS for
	// shifts, LHS for assignment), so the result never substitutes for it.
	// Opcode selection stays here because floating-point versus signed/unsigned
	// variants are machine-level decisions.
	const bool either_operand_is_floating_point =
		is_floating_point_type(lhsCat) || is_floating_point_type(rhsCat);
	if (is_shift_op &&
		either_operand_is_floating_point &&
		!binaryOperatorNode.has_resolved_operator_overload()) {
		throwFloatingPointShiftDiagnostic(*context_, binaryOperatorNode.get_token(), op);
	}
	if (isBitwiseOperator(op) &&
		!isBitwiseCompoundAssignment(op) &&
		either_operand_is_floating_point &&
		!binaryOperatorNode.has_resolved_operator_overload()) {
		throwFloatingPointBitwiseDiagnostic(*context_, binaryOperatorNode.get_token(), op);
	}
	TypeCategory commonType = TypeCategory::Invalid;
	if (published_binary_facts.has_value() && published_binary_facts->operand_common_type) {
		commonType = publishedFactCategory(published_binary_facts->operand_common_type);
	} else if (published_result_type.has_value() &&
		(tok::isArithmeticBinaryOp(op) || tok::isBitwiseBinaryOp(op) || is_shift_op)) {
		// A builtin arithmetic, bitwise, or shift result is its operation type:
		// [expr.arith.conv] for arithmetic and bitwise, the promoted LHS for
		// [expr.shift]. Codegen-synthesized expressions have no normalization
		// slot, so the published result is the only semantic authority left.
		commonType = published_result_type->category();
	} else if (lhsCat == rhsCat) {
		// Both operands already have the same type, so no conversion is applied
		// and that type is the operation type. This is the identity conversion,
		// not a re-derived usual arithmetic conversion.
		commonType = lhsCat;
	} else {
		throw InternalError(std::string(StringBuilder()
			.append("sema did not publish the operand common type for binary operator "sv)
			.append(op)
			.append(" (lhs="sv)
			.append(getTypeName(lhsCat))
			.append("["sv)
			.append(static_cast<int64_t>(static_cast<uint8_t>(lhsCat)))
			.append("]#"sv)
			.append(static_cast<int64_t>(lhsExprResult.type_index.index()))
			.append(", rhs="sv)
			.append(getTypeName(rhsCat))
			.append("["sv)
			.append(static_cast<int64_t>(static_cast<uint8_t>(rhsCat)))
			.append("]#"sv)
			.append(static_cast<int64_t>(rhsExprResult.type_index.index()))
			.append(")"sv)
			.commit()));
	}
	if (isBitwiseCompoundAssignment(op) &&
		is_floating_point_type(commonType) &&
		is_standard_arithmetic_type(lhsCat) &&
		is_standard_arithmetic_type(rhsCat)) {
		throwFloatingPointBitwiseCompoundDiagnostic(*context_, binaryOperatorNode.get_token());
	}
	const bool is_comparison_op =
		op == "==" || op == "!=" || op == "<" || op == ">" || op == "<=" || op == ">=";
	auto isScopedEnumTypeIndex = [&](TypeIndex type_index) {
		if (type_index.category() != TypeCategory::Enum || !type_index.is_valid()) {
			return false;
		}
		const TypeInfo* type_info = tryGetTypeInfo(type_index);
		const EnumTypeInfo* enum_info = type_info ? type_info->getEnumInfo() : nullptr;
		return enum_info && enum_info->is_scoped;
	};
	const bool is_same_scoped_enum_comparison =
		is_comparison_op &&
		lhsExprResult.type_index.category() == TypeCategory::Enum &&
		rhsExprResult.type_index.category() == TypeCategory::Enum &&
		lhsExprResult.type_index == rhsExprResult.type_index &&
		isScopedEnumTypeIndex(lhsExprResult.type_index);

	// Save original LHS value binding before type conversion — only needed for compound assignment store-back.
	const IrOperand original_lhs_value = (isCompoundAssignmentOp(op)) ? lhsExprResult.value : IrOperand{};

	// Phase 15: generate conversions — prefer sema annotations; assert on fallback
	// for any type that sema is expected to cover (arithmetic).
	// Reuse tryGlobalSemaConv (defined above) which performs sema slot lookup, struct-type
	// guard, expected-target verification, enum type mismatch handling, and conversion.
	if (!is_pointer_comparison && !is_member_object_pointer_null_comparison && lhsCat != commonType) {
		if (!tryGlobalSemaConv(lhsExprResult, binaryOperatorNode.get_lhs(), commonType)) {
			if (sema_normalized_current_function_ && is_same_scoped_enum_comparison) {
				throw InternalError("Phase 15: expected sema annotation for scoped-enum comparison LHS promotion");
			}
			if (sema_normalized_current_function_ &&
				is_standard_arithmetic_type(lhsCat) &&
				is_standard_arithmetic_type(commonType))
				throw InternalError(std::string(StringBuilder()
					.append("Phase 15: sema missed binary LHS conversion ("sv)
					.append(getTypeName(lhsCat))
					.append(" -> "sv)
					.append(getTypeName(commonType))
					.append(")"sv)
					.commit()));
			// Remaining fallback: handles legitimate non-sema-covered implicit conversions:
			//   - static local / global variable address derefs (Pointer category)
			//   - unscoped/scoped enum operands (sema annotations are partial for these)
			lhsExprResult = generateTypeConversion(lhsExprResult, lhsCat, commonType, binaryOperatorNode.get_token());
		}
	}
	// C++20 [expr.shift]: shift RHS undergoes independent integral promotion,
	// NOT conversion to the LHS/result type.  Only apply sema-annotated promotion
	// (e.g. short→int) — never widen to commonType (which is the promoted LHS type).
	// Phase 15: if sema missed the promotion and it's needed, assert.
	if (is_shift_op) {
		if (!published_binary_facts.has_value() || !published_binary_facts->rhs_conversion_type) {
			throw InternalError(std::string(StringBuilder()
				.append("sema did not publish the shift RHS promotion for binary operator "sv)
				.append(op)
				.commit()));
		}
		const TypeCategory promoted_rhs = publishedFactCategory(published_binary_facts->rhs_conversion_type);
		if (rhsCat != promoted_rhs) {
			if (!tryGlobalSemaConv(rhsExprResult, binaryOperatorNode.get_rhs())) {
				if (sema_normalized_current_function_ &&
					is_standard_arithmetic_type(rhsCat))
					throw InternalError(std::string("Phase 15: sema missed shift RHS promotion (") + std::string(getTypeName(rhsCat)) + " -> " + std::string(getTypeName(promoted_rhs)) + ")");
				rhsExprResult = generateTypeConversion(rhsExprResult, rhsCat, promoted_rhs, binaryOperatorNode.get_token());
			}
		}
	} else if (!is_pointer_comparison && !is_member_object_pointer_null_comparison && rhsCat != commonType) {
		if (!tryGlobalSemaConv(rhsExprResult, binaryOperatorNode.get_rhs(), commonType)) {
			if (sema_normalized_current_function_ && is_same_scoped_enum_comparison) {
				throw InternalError("Phase 15: expected sema annotation for scoped-enum comparison RHS promotion");
			}
			if (sema_normalized_current_function_ &&
				is_standard_arithmetic_type(rhsCat) &&
				is_standard_arithmetic_type(commonType))
				throw InternalError(std::string(StringBuilder()
					.append("Phase 15: sema missed binary RHS conversion ("sv)
					.append(getTypeName(rhsCat))
					.append(" -> "sv)
					.append(getTypeName(commonType))
					.append(")"sv)
					.commit()));
			rhsExprResult = generateTypeConversion(rhsExprResult, rhsCat, commonType, binaryOperatorNode.get_token());
		}
	}

	// C++20 [expr.ass]/7: for compound assignment E1 op= E2, the behavior is equivalent
	// to E1 = static_cast<T1>(E1 op E2) where T1 is the type of E1. When the LHS was
	// promoted/converted for the operation, the compound-assign opcodes would store the
	// result into the temporary (losing the original variable binding). Fix: perform the
	// binary operation explicitly, convert the result back to LHS type, and store it.
	if (isCompoundAssignmentOp(op) && lhsCat != commonType) {
		if (const auto base_opcode = compoundOpToBaseOpcode(op); base_opcode.has_value()) {
			IrOpcode arith_opcode = *base_opcode;
			// Upgrade to the correct opcode for the common type.
			if (is_floating_point_type(commonType)) {
				// C++20 [expr.mul]/4: % requires integral operands; diagnose ill-formed code.
				if (arith_opcode == IrOpcode::Modulo)
					throwFloatingPointModuloDiagnostic(*context_, binaryOperatorNode.get_token(), true);
				// C++20 [expr.bit.and], [expr.bit.or], [expr.bit.xor]: bitwise ops require integral operands.
				if (arith_opcode == IrOpcode::BitwiseAnd || arith_opcode == IrOpcode::BitwiseOr || arith_opcode == IrOpcode::BitwiseXor)
					throwFloatingPointBitwiseCompoundDiagnostic(*context_, binaryOperatorNode.get_token());
				if (arith_opcode == IrOpcode::Add)
					arith_opcode = IrOpcode::FloatAdd;
				else if (arith_opcode == IrOpcode::Subtract)
					arith_opcode = IrOpcode::FloatSubtract;
				else if (arith_opcode == IrOpcode::Multiply)
					arith_opcode = IrOpcode::FloatMultiply;
				else if (arith_opcode == IrOpcode::Divide)
					arith_opcode = IrOpcode::FloatDivide;
			} else if (is_unsigned_integer_type(commonType)) {
				if (arith_opcode == IrOpcode::Divide)
					arith_opcode = IrOpcode::UnsignedDivide;
				else if (arith_opcode == IrOpcode::Modulo)
					arith_opcode = IrOpcode::UnsignedModulo;
				else if (arith_opcode == IrOpcode::ShiftRight)
					arith_opcode = IrOpcode::UnsignedShiftRight;
			}

			// 1. Perform the arithmetic in common type
			TempVar op_result = var_counter.next();
			BinaryOp bin_op{
				.lhs = toTypedValue(lhsExprResult),
				.rhs = toTypedValue(rhsExprResult),
				.result = op_result,
			};
			ir_.addInstruction(IrInstruction(arith_opcode, std::move(bin_op), binaryOperatorNode.get_token()));

			// 2. Convert result back to original LHS type
			const bool has_published_back_conversion =
				published_binary_facts.has_value() && published_binary_facts->compound_back_conversion_type;
			// Verify sema published the back-conversion (ownership transfer).
			if (sema_normalized_current_function_ &&
				is_standard_arithmetic_type(commonType) && is_standard_arithmetic_type(lhsCat) &&
				!has_published_back_conversion)
				throw InternalError(std::string(StringBuilder()
					.append("sema missed compound assign back-conversion ("sv)
					.append(getTypeName(commonType))
					.append(" -> "sv)
					.append(getTypeName(lhsCat))
					.append(")"sv)
					.commit()));
			const TypeCategory back_conversion_type = has_published_back_conversion
				? publishedFactCategory(published_binary_facts->compound_back_conversion_type)
				: lhsCat;
			ExprResult op_expr = makeExprResult(nativeTypeIndex(commonType), SizeInBits{get_type_size_bits(commonType)}, IrOperand{op_result}, PointerDepth{}, ValueStorage::ContainsData);
			ExprResult converted = generateTypeConversion(op_expr, commonType, back_conversion_type, binaryOperatorNode.get_token());

			// 3. Store back to original LHS variable
			// original_lhs_value was the value of lhsExprResult before type conversion
			// (which is a StringHandle for local variables or TempVar for other lvalues).
			AssignmentOp assign_op;
			if (const auto* sh = std::get_if<StringHandle>(&original_lhs_value)) {
				assign_op.result = *sh;
				assign_op.lhs = makeTypedValue(lhsCat, SizeInBits{lhsSize}, *sh);
			} else if (const auto* id = std::get_if<LocalVarId>(&original_lhs_value)) {
				assign_op.result = *id;
				assign_op.lhs = makeTypedValue(lhsCat, SizeInBits{lhsSize}, *id);
			} else if (const auto* tv = std::get_if<TempVar>(&original_lhs_value)) {
				assign_op.result = *tv;
				assign_op.lhs = makeTypedValue(lhsCat, SizeInBits{lhsSize}, *tv);
			} else {
				throw InternalError("Compound assignment LHS must be a variable");
			}
			assign_op.rhs = toTypedValue(converted);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), binaryOperatorNode.get_token()));
			return makeExprResult(nativeTypeIndex(lhsCat), SizeInBits{lhsSize}, original_lhs_value, PointerDepth{}, ValueStorage::ContainsData);
		}
	}

	// The ExprResult of a builtin binary operation carries sema's result type,
	// not the operand common type. Opcode selection above stays machine-level.
	auto makeBinaryResult = [&](IrOperand value) -> ExprResult {
		const bool operation_result_is_expression_result =
			tok::isArithmeticBinaryOp(op) || tok::isBitwiseBinaryOp(op) || is_shift_op;
		if (!operation_result_is_expression_result && published_result_type.has_value()) {
			const int result_size_bits = getTypeSpecSizeBits(*published_result_type);
			if (result_size_bits <= 0) {
				throw InternalError(std::string(StringBuilder()
					.append("sema published an incomplete result type for binary operator "sv)
					.append(op)
					.commit()));
			}
			return makeExprResult(
				published_result_type->type_index(),
				SizeInBits{result_size_bits},
				std::move(value),
				PointerDepth{},
				ValueStorage::ContainsData);
		}
		// A builtin arithmetic, bitwise, or shift result is its operation type
		// ([expr.arith.conv], promoted LHS for [expr.shift]).
		return makeExprResult(
			nativeTypeIndex(commonType),
			SizeInBits{get_type_size_bits(commonType)},
			std::move(value),
			PointerDepth{},
			ValueStorage::ContainsData);
	};

	// Check if we're dealing with floating-point operations
	bool is_floating_point_op = !is_pointer_comparison && is_floating_point_type(commonType);

	// Create a temporary variable for the result
	TempVar result_var = var_counter.next();

	// Mark arithmetic/comparison result as prvalue (Option 2: Value Category Tracking)
	// Binary operations produce temporary values (prvalues) with no persistent identity
	setTempVarMetadata(result_var, TempVarMetadata::makePRValue());

	// Generate the IR for the operation based on the operator and operand types
	// Use a lookup table approach for better performance and maintainability
	IrOpcode opcode;

	// New typed operand goes in here. Goal is that all operands live here
	static const std::unordered_map<std::string_view, IrOpcode> bin_ops = {
		{"+", IrOpcode::Add}, {"-", IrOpcode::Subtract}, {"*", IrOpcode::Multiply}, {"<<", IrOpcode::ShiftLeft}, {"&", IrOpcode::BitwiseAnd}, {"|", IrOpcode::BitwiseOr}, {"^", IrOpcode::BitwiseXor}};

	auto bin_ops_it = !is_floating_point_op ? bin_ops.find(op) : bin_ops.end();
	if (bin_ops_it != bin_ops.end()) {
		opcode = bin_ops_it->second;

		// Use fully typed instruction (zero vector allocation!)
		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = result_var,
		};

		ir_.addInstruction(IrInstruction(opcode, std::move(bin_op), binaryOperatorNode.get_token()));
	}
	// Division operations (typed)
	else if (op == "/" && !is_floating_point_op) {
		opcode = is_unsigned_integer_type(commonType) ? IrOpcode::UnsignedDivide : IrOpcode::Divide;

		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = result_var,
		};

		ir_.addInstruction(IrInstruction(opcode, std::move(bin_op), binaryOperatorNode.get_token()));
	}
	// Modulo operations (typed): signed vs. unsigned; float is ill-formed (C++20 [expr.mul]/4)
	else if (op == "%") {
		if (is_floating_point_op)
			throwFloatingPointModuloDiagnostic(*context_, binaryOperatorNode.get_token(), false);
		opcode = is_unsigned_integer_type(commonType) ? IrOpcode::UnsignedModulo : IrOpcode::Modulo;

		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = result_var,
		};

		ir_.addInstruction(IrInstruction(opcode, std::move(bin_op), binaryOperatorNode.get_token()));
	}
	// Right shift operations (typed)
	else if (op == ">>") {
		opcode = is_unsigned_integer_type(commonType) ? IrOpcode::UnsignedShiftRight : IrOpcode::ShiftRight;

		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = result_var,
		};

		ir_.addInstruction(IrInstruction(opcode, std::move(bin_op), binaryOperatorNode.get_token()));
	}
	// Comparison operations (typed)
	// A pointer comparison compares the pointer values, never the pointee or a
	// narrowed scalar. Both operands are widened to the target pointer width
	// with unsigned ordering; pointer-to-array is one Pointer, not an aggregate.
	auto applyPointerComparisonOverride = [&](BinaryOp& bin_op, IrOpcode& op_ref) {
		if (lhs_pointer_depth > 0 && rhs_pointer_depth > 0) {
			bin_op.lhs.setType(TypeCategory::UnsignedLongLong);
			bin_op.lhs.ir_type = IrType::Integer;
			bin_op.lhs.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
			bin_op.rhs.setType(TypeCategory::UnsignedLongLong);
			bin_op.rhs.ir_type = IrType::Integer;
			bin_op.rhs.size_in_bits = SizeInBits{POINTER_SIZE_BITS};

			// For ordered comparisons, ensure we use unsigned comparison for pointers
			if (op_ref == IrOpcode::LessThan)
				op_ref = IrOpcode::UnsignedLessThan;
			else if (op_ref == IrOpcode::LessEqual)
				op_ref = IrOpcode::UnsignedLessEqual;
			else if (op_ref == IrOpcode::GreaterThan)
				op_ref = IrOpcode::UnsignedGreaterThan;
			else if (op_ref == IrOpcode::GreaterEqual)
				op_ref = IrOpcode::UnsignedGreaterEqual;
		} else if (is_member_object_pointer_comparison) {
			// Compare the full 64-bit member-pointer representation. The flat
			// pointee category must not turn the offsets into floats.
			bin_op.lhs.setType(TypeCategory::UnsignedLongLong);
			bin_op.lhs.ir_type = IrType::Integer;
			bin_op.lhs.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
			bin_op.rhs.setType(TypeCategory::UnsignedLongLong);
			bin_op.rhs.ir_type = IrType::Integer;
			bin_op.rhs.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
		} else if (is_member_object_pointer_null_comparison) {
			// Compare the full 64-bit member-pointer object representation, so
			// the arithmetic common-type path cannot narrow the sentinel.
			bin_op.lhs.setType(TypeCategory::UnsignedLongLong);
			bin_op.lhs.ir_type = IrType::Integer;
			bin_op.lhs.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
			bin_op.rhs.setType(TypeCategory::UnsignedLongLong);
			bin_op.rhs.ir_type = IrType::Integer;
			bin_op.rhs.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
		} else if (lhs_operand_is_pointer && rhs_operand_is_pointer) {
			// Both operands classify as pointers, so one of the depths is a
			// publication defect. Comparing them as scalars would silently
			// truncate; refuse to emit the comparison instead.
			throw InternalError("pointer comparison operands have no classifiable pointer depth");
		}
	};

	if (op == "==" && !is_floating_point_op) {
		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = result_var,
		};
		opcode = IrOpcode::Equal;
		applyPointerComparisonOverride(bin_op, opcode);
		ir_.addInstruction(IrInstruction(opcode, std::move(bin_op), binaryOperatorNode.get_token()));
	} else if (op == "!=" && !is_floating_point_op) {
		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = result_var,
		};
		opcode = IrOpcode::NotEqual;
		applyPointerComparisonOverride(bin_op, opcode);
		ir_.addInstruction(IrInstruction(opcode, std::move(bin_op), binaryOperatorNode.get_token()));
	} else if (op == "<" && !is_floating_point_op) {
		opcode = is_unsigned_integer_type(commonType) ? IrOpcode::UnsignedLessThan : IrOpcode::LessThan;
		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = result_var,
		};
		applyPointerComparisonOverride(bin_op, opcode);
		ir_.addInstruction(IrInstruction(opcode, std::move(bin_op), binaryOperatorNode.get_token()));
	} else if (op == "<=" && !is_floating_point_op) {
		opcode = is_unsigned_integer_type(commonType) ? IrOpcode::UnsignedLessEqual : IrOpcode::LessEqual;
		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = result_var,
		};
		applyPointerComparisonOverride(bin_op, opcode);
		ir_.addInstruction(IrInstruction(opcode, std::move(bin_op), binaryOperatorNode.get_token()));
	} else if (op == ">" && !is_floating_point_op) {
		opcode = is_unsigned_integer_type(commonType) ? IrOpcode::UnsignedGreaterThan : IrOpcode::GreaterThan;
		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = result_var,
		};
		applyPointerComparisonOverride(bin_op, opcode);
		ir_.addInstruction(IrInstruction(opcode, std::move(bin_op), binaryOperatorNode.get_token()));
	} else if (op == ">=" && !is_floating_point_op) {
		opcode = is_unsigned_integer_type(commonType) ? IrOpcode::UnsignedGreaterEqual : IrOpcode::GreaterEqual;
		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = result_var,
		};
		applyPointerComparisonOverride(bin_op, opcode);
		ir_.addInstruction(IrInstruction(opcode, std::move(bin_op), binaryOperatorNode.get_token()));
	}
	// Compound assignment operations (typed)
	// For compound assignments, result is stored back in LHS variable
	// NOTE: Pointer compound assignments (ptr += int, ptr -= int) are handled earlier,
	// before type promotions, to avoid truncating the pointer
	else if (op == "+=") {
		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = toIrValue(lhsExprResult.value), // Store result in LHS variable
		};
		ir_.addInstruction(IrInstruction(IrOpcode::AddAssign, std::move(bin_op), binaryOperatorNode.get_token()));
		return lhsExprResult;
	} else if (op == "-=") {
		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = toIrValue(lhsExprResult.value),
		};
		ir_.addInstruction(IrInstruction(IrOpcode::SubAssign, std::move(bin_op), binaryOperatorNode.get_token()));
		return lhsExprResult;
	} else if (op == "*=") {
		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = toIrValue(lhsExprResult.value),
		};
		ir_.addInstruction(IrInstruction(IrOpcode::MulAssign, std::move(bin_op), binaryOperatorNode.get_token()));
		return lhsExprResult;
	} else if (op == "/=") {
		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = toIrValue(lhsExprResult.value),
		};
		ir_.addInstruction(IrInstruction(IrOpcode::DivAssign, std::move(bin_op), binaryOperatorNode.get_token()));
		return lhsExprResult;
	} else if (op == "%=") {
		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = toIrValue(lhsExprResult.value),
		};
		ir_.addInstruction(IrInstruction(IrOpcode::ModAssign, std::move(bin_op), binaryOperatorNode.get_token()));
		return lhsExprResult;
	} else if (op == "&=") {
		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = toIrValue(lhsExprResult.value),
		};
		ir_.addInstruction(IrInstruction(IrOpcode::AndAssign, std::move(bin_op), binaryOperatorNode.get_token()));
		return lhsExprResult;
	} else if (op == "|=") {
		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = toIrValue(lhsExprResult.value),
		};
		ir_.addInstruction(IrInstruction(IrOpcode::OrAssign, std::move(bin_op), binaryOperatorNode.get_token()));
		return lhsExprResult;
	} else if (op == "^=") {
		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = toIrValue(lhsExprResult.value),
		};
		ir_.addInstruction(IrInstruction(IrOpcode::XorAssign, std::move(bin_op), binaryOperatorNode.get_token()));
		return lhsExprResult;
	} else if (op == "<<=") {
		BinaryOp bin_op{
			.lhs = toTypedValue(lhsExprResult),
			.rhs = toTypedValue(rhsExprResult),
			.result = toIrValue(lhsExprResult.value),
		};
		ir_.addInstruction(IrInstruction(IrOpcode::ShlAssign, std::move(bin_op), binaryOperatorNode.get_token()));
		return lhsExprResult;
	} else if (op == ">>=") {
		// For unsigned types, use logical shift right (SHR) instead of arithmetic (SAR).
		// ShrAssign always emits SAR which sign-extends the MSB — wrong for unsigned.
		if (is_unsigned_integer_type(commonType)) {
			// Decompose into: result = lhs >> rhs; store back to lhs
			TempVar shr_result = var_counter.next();
			BinaryOp shr_op{
				.lhs = toTypedValue(lhsExprResult),
				.rhs = toTypedValue(rhsExprResult),
				.result = shr_result,
			};
			ir_.addInstruction(IrInstruction(IrOpcode::UnsignedShiftRight, std::move(shr_op), binaryOperatorNode.get_token()));
			AssignmentOp assign_op;
			if (const auto* sh = std::get_if<StringHandle>(&lhsExprResult.value)) {
				assign_op.result = *sh;
				assign_op.lhs = toTypedValue(lhsExprResult);
			} else if (const auto* id = std::get_if<LocalVarId>(&lhsExprResult.value)) {
				assign_op.result = *id;
				assign_op.lhs = toTypedValue(lhsExprResult);
			} else if (const auto* tv = std::get_if<TempVar>(&lhsExprResult.value)) {
				assign_op.result = *tv;
				assign_op.lhs = toTypedValue(lhsExprResult);
			} else {
				throw InternalError("Compound assignment LHS must be a variable");
			}
			assign_op.rhs = makeTypedValue(commonType, SizeInBits{get_type_size_bits(commonType)}, shr_result);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), binaryOperatorNode.get_token()));
		} else {
			BinaryOp bin_op{
				.lhs = toTypedValue(lhsExprResult),
				.rhs = toTypedValue(rhsExprResult),
				.result = toIrValue(lhsExprResult.value),
			};
			ir_.addInstruction(IrInstruction(IrOpcode::ShrAssign, std::move(bin_op), binaryOperatorNode.get_token()));
		}
		return lhsExprResult;
	} else if (is_floating_point_op) { // Floating-point operations
		// Float operations use typed BinaryOp
		if (op == "+" || op == "-" || op == "*" || op == "/") {
			// Determine float opcode
			IrOpcode float_opcode;
			if (op == "+")
				float_opcode = IrOpcode::FloatAdd;
			else if (op == "-")
				float_opcode = IrOpcode::FloatSubtract;
			else if (op == "*")
				float_opcode = IrOpcode::FloatMultiply;
			else if (op == "/")
				float_opcode = IrOpcode::FloatDivide;
			else {
				throw InternalError("Unsupported float operator");
				return ExprResult{};
			}

			// Create typed BinaryOp for float arithmetic
			BinaryOp bin_op{
				.lhs = toTypedValue(lhsExprResult),
				.rhs = toTypedValue(rhsExprResult),
				.result = result_var,
			};

			ir_.addInstruction(IrInstruction(float_opcode, std::move(bin_op), binaryOperatorNode.get_token())); // Return the result variable with float type and size
			return makeBinaryResult(IrOperand{result_var});
		}

		// Float comparison operations use typed BinaryOp
		else if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=") {
			// Determine float comparison opcode
			IrOpcode float_cmp_opcode;
			if (op == "==")
				float_cmp_opcode = IrOpcode::FloatEqual;
			else if (op == "!=")
				float_cmp_opcode = IrOpcode::FloatNotEqual;
			else if (op == "<")
				float_cmp_opcode = IrOpcode::FloatLessThan;
			else if (op == "<=")
				float_cmp_opcode = IrOpcode::FloatLessEqual;
			else if (op == ">")
				float_cmp_opcode = IrOpcode::FloatGreaterThan;
			else if (op == ">=")
				float_cmp_opcode = IrOpcode::FloatGreaterEqual;
			else {
				throw InternalError("Unsupported float comparison operator");
				return ExprResult{};
			}

			// Create typed BinaryOp for float comparison
			BinaryOp bin_op{
				.lhs = toTypedValue(lhsExprResult),
				.rhs = toTypedValue(rhsExprResult),
				.result = result_var,
			};

			ir_.addInstruction(IrInstruction(float_cmp_opcode, std::move(bin_op), binaryOperatorNode.get_token()));

			// Float comparisons return boolean (bool8)
			return makeExprResult(nativeTypeIndex(TypeCategory::Bool), SizeInBits{8}, IrOperand{result_var}, PointerDepth{}, ValueStorage::ContainsData);
		} else {
			// Unsupported floating-point operator
			throw InternalError("Unsupported floating-point binary operator");
			return ExprResult{};
		}
	}

	// For comparison operations, return boolean type (8 bits - bool size in C++)
	// For other operations, return the common type
	if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=") {
		return makeExprResult(nativeTypeIndex(TypeCategory::Bool), SizeInBits{8}, IrOperand{result_var}, PointerDepth{}, ValueStorage::ContainsData);
	} else {
		// Return the result variable with its type and size
		// Note: Assignment is handled earlier and returns before reaching this point
		return makeBinaryResult(IrOperand{result_var});
	}
}

std::string_view AstToIr::generateMangledNameForCall(std::string_view name, const TypeSpecifierNode& return_type, std::span<const TypeSpecifierNode> param_types, bool is_variadic, StringHandle struct_name, NamespaceHandle namespace_handle, bool is_const_method) {
	return NameMangling::generateMangledName(name, return_type, param_types, is_variadic, struct_name, namespace_handle, Linkage::CPlusPlus, is_const_method).view();
}

std::string_view AstToIr::generateMangledNameForCall(std::string_view name, const TypeSpecifierNode& return_type, std::span<const ASTNode> param_nodes, bool is_variadic, StringHandle struct_name, NamespaceHandle namespace_handle, bool is_const_method) {
	return NameMangling::generateMangledName(name, return_type, param_nodes, is_variadic, struct_name, namespace_handle, Linkage::CPlusPlus, is_const_method).view();
}

std::string_view AstToIr::generateMangledNameForCall(const FunctionDeclarationNode& func_node, StringHandle struct_name_override, NamespaceHandle namespace_handle) {
	if (const auto assignment = NameMangling::tryGenerateMsvcAssignmentName(func_node); !assignment.empty()) {
		return assignment.view();
	}
	const DeclarationNode& decl_node = func_node.decl_node();
	const TypeSpecifierNode& return_type = decl_node.type_specifier_node();
	std::string_view func_name = decl_node.identifier_token().value();

	StringHandle struct_name = struct_name_override.isValid() ? struct_name_override
															  : (func_node.is_member_function() ? StringTable::getOrInternStringHandle(func_node.parent_struct_name()) : StringHandle{});

	// For member functions, resolve parser-bound injected-class return and parameter
	// types to the exact instantiated owner before mangling the call.
	if (struct_name.isValid()) {
		auto struct_it = getTypesByNameMap().find(struct_name);
		if (struct_it != getTypesByNameMap().end()) {
			TypeIndex struct_type_index = struct_it->second->type_index_;
			std::vector<TypeSpecifierNode> resolved_params;
			resolved_params.reserve(func_node.parameter_nodes().size());
			bool resolved_self_reference = false;
			for (const auto& param : func_node.parameter_nodes()) {
				if (param.is<DeclarationNode>()) {
					const TypeSpecifierNode& original_param =
						param.as<DeclarationNode>().type_specifier_node();
					TypeSpecifierNode resolved_param = original_param;
					resolveSelfReferentialType(resolved_param, struct_type_index);
					resolved_self_reference = resolved_self_reference ||
						resolved_param.type_index() != original_param.type_index();
					resolved_params.push_back(std::move(resolved_param));
				}
			}
			TypeSpecifierNode resolved_return_type_copy = return_type;
			resolveSelfReferentialType(resolved_return_type_copy, struct_type_index);
			resolved_self_reference = resolved_self_reference ||
				resolved_return_type_copy.type_index() != return_type.type_index();
			if (resolved_self_reference) {
				return NameMangling::generateMangledName(func_name, resolved_return_type_copy, resolved_params, func_node.is_variadic(), struct_name,
					namespace_handle, func_node.linkage(), func_node.is_const_member_function(), func_node.is_static(), func_node.function_reference_qualifier())
					.view();
			}
		}
	}

	// Pass linkage from the function node to ensure extern "C" functions aren't mangled
	return NameMangling::generateMangledName(func_name, return_type, func_node.parameter_nodes(), func_node.is_variadic(), struct_name, namespace_handle,
		func_node.linkage(), func_node.is_const_member_function(), func_node.is_static(), func_node.function_reference_qualifier())
		.view();
}

std::optional<ExprResult> AstToIr::tryGenerateIntrinsicIr(std::string_view func_name, const CallExprNode& callExprNode) {
	// Lookup table for intrinsic handlers using if-else chain
	// More maintainable than multiple nested if statements

	// Variadic argument intrinsics
	if (func_name == "__builtin_va_start" || func_name == "__va_start") {
		return generateVaStartIntrinsic(callExprNode);
	}
	if (func_name == "__builtin_va_arg") {
		return generateVaArgIntrinsic(callExprNode);
	}
	if (func_name == "__builtin_bit_cast") {
		return generateBuiltinBitCastIntrinsic(callExprNode);
	}

	// Integer abs intrinsics
	if (func_name == "__builtin_labs" || func_name == "__builtin_llabs") {
		return generateBuiltinAbsIntIntrinsic(callExprNode);
	}

	// Floating point abs intrinsics
	if (func_name == "__builtin_fabs" || func_name == "__builtin_fabsf" || func_name == "__builtin_fabsl") {
		return generateBuiltinAbsFloatIntrinsic(callExprNode, func_name);
	}

	// Optimization hint intrinsics
	if (func_name == "__builtin_unreachable") {
		return generateBuiltinUnreachableIntrinsic(callExprNode);
	}
	if (func_name == "__builtin_assume") {
		return generateBuiltinAssumeIntrinsic(callExprNode);
	}
	if (func_name == "__builtin_expect") {
		return generateBuiltinExpectIntrinsic(callExprNode);
	}
	if (func_name == "__builtin_launder") {
		return generateBuiltinLaunderIntrinsic(callExprNode);
	}
	if (func_name == "__builtin_ia32_pause") {
		return generateBuiltinNoOpIntrinsic(callExprNode, func_name);
	}

	// __builtin_strlen - maps to libc strlen function, not an inline intrinsic
	// Return std::nullopt to fall through to regular function call handling,
	// but the function name will be remapped in generateFunctionCallIr

	// SEH exception intrinsics
	if (func_name == "GetExceptionCode" || func_name == "_exception_code") {
		return generateGetExceptionCodeIntrinsic(callExprNode);
	}
	if (func_name == "GetExceptionInformation" || func_name == "_exception_info") {
		return generateGetExceptionInformationIntrinsic(callExprNode);
	}
	if (func_name == "_abnormal_termination" || func_name == "AbnormalTermination") {
		return generateAbnormalTerminationIntrinsic(callExprNode);
	}

	// Floating-point infinity/NaN compiler builtins — return typed literal constants.
	// Keep representation aligned with other floating immediates (double payload in IrOperand).
	auto makeFloatingBuiltinResult = [&](TypeCategory cat, double value) -> ExprResult {
		const int size_bits = get_type_size_bits(cat);
		return makeExprResult(
			nativeTypeIndex(cat),
			SizeInBits{size_bits},
			IrOperand{value},
			PointerDepth{},
			ValueStorage::ContainsData);
	};
	auto signalingNan = [](auto tag) -> double {
		using T = decltype(tag);
		if constexpr (std::numeric_limits<T>::has_signaling_NaN) {
			return static_cast<double>(std::numeric_limits<T>::signaling_NaN());
		} else {
			return static_cast<double>(std::numeric_limits<T>::quiet_NaN());
		}
	};
	if (func_name == "__builtin_huge_valf" || func_name == "__builtin_huge_valf__") {
		return makeFloatingBuiltinResult(TypeCategory::Float, static_cast<double>(std::numeric_limits<float>::infinity()));
	}
	if (func_name == "__builtin_huge_val" || func_name == "__builtin_huge_val__") {
		return makeFloatingBuiltinResult(TypeCategory::Double, std::numeric_limits<double>::infinity());
	}
	if (func_name == "__builtin_huge_vall" || func_name == "__builtin_huge_vall__") {
		return makeFloatingBuiltinResult(TypeCategory::LongDouble, static_cast<double>(std::numeric_limits<long double>::infinity()));
	}
	if (func_name == "__builtin_nanf" || func_name == "__builtin_nanf__") {
		return makeFloatingBuiltinResult(TypeCategory::Float, static_cast<double>(std::numeric_limits<float>::quiet_NaN()));
	}
	if (func_name == "__builtin_nan" || func_name == "__builtin_nan__") {
		return makeFloatingBuiltinResult(TypeCategory::Double, std::numeric_limits<double>::quiet_NaN());
	}
	if (func_name == "__builtin_nanl" || func_name == "__builtin_nanl__") {
		return makeFloatingBuiltinResult(TypeCategory::LongDouble, static_cast<double>(std::numeric_limits<long double>::quiet_NaN()));
	}
	if (func_name == "__builtin_nansf" || func_name == "__builtin_nansf__") {
		return makeFloatingBuiltinResult(TypeCategory::Float, signalingNan(float{}));
	}
	if (func_name == "__builtin_nans" || func_name == "__builtin_nans__") {
		return makeFloatingBuiltinResult(TypeCategory::Double, signalingNan(double{}));
	}
	if (func_name == "__builtin_nansl" || func_name == "__builtin_nansl__") {
		return makeFloatingBuiltinResult(TypeCategory::LongDouble, signalingNan((long double)0.0L));
	}

	return std::nullopt; // Not an intrinsic
}

ExprResult AstToIr::generateBuiltinBitCastIntrinsic(const CallExprNode& callExprNode) {
	if (callExprNode.arguments().size() != 2 ||
		!callExprNode.arguments()[0].is<TypeSpecifierNode>() ||
		!callExprNode.arguments()[1].is<ExpressionNode>()) {
		throw InternalError("Sema-normalized __builtin_bit_cast requires a type operand and a value operand");
	}

	const TypeSpecifierNode& target_type = callExprNode.arguments()[0].as<TypeSpecifierNode>();
	if (target_type.is_reference() || target_type.is_rvalue_reference()) {
		throw makeStructuredCompileError(
			context_->diagnostics(),
			DiagnosticId::BitCastReferenceDestination,
			DiagnosticSeverity::Error,
			SourceLocation::fromToken(callExprNode.called_from()),
			"__builtin_bit_cast destination type cannot be a reference",
			{});
	}

	ExprResult source = visitExpressionNode(callExprNode.arguments()[1].as<ExpressionNode>());
	int target_size_bits = target_type.runtime_pointer_depth() > 0
		? POINTER_SIZE_BITS
		: queryConcreteAliasResolvedTypeSizeBits(target_type).size_bits;
	if (target_size_bits <= 0) {
		target_size_bits = static_cast<int>(target_type.size_in_bits());
	}
	if (target_size_bits <= 0 || source.size_in_bits.value != target_size_bits) {
		throw makeStructuredCompileError(
			context_->diagnostics(),
			DiagnosticId::BitCastSizeMismatch,
			DiagnosticSeverity::Error,
			SourceLocation::fromToken(callExprNode.called_from()),
			"__builtin_bit_cast source and destination types must have the same size (source=" +
				std::to_string(source.size_in_bits.value) + ", destination=" +
				std::to_string(target_size_bits) + ")",
			{});
	}

	const TypeIndex target_type_index = canonicalize_conversion_target_type(
		target_type.type_index(),
		target_type.type());
	return makeExprResult(
		target_type_index,
		SizeInBits{target_size_bits},
		source.value,
		PointerDepth{static_cast<int>(target_type.runtime_pointer_depth())},
		ValueStorage::ContainsData);
}

ExprResult AstToIr::generateBuiltinAbsIntIntrinsic(const CallExprNode& callExprNode) {
	if (callExprNode.arguments().size() != 1) {
		FLASH_LOG(Codegen, Error, "__builtin_labs/__builtin_llabs requires exactly 1 argument");
		return makeExprResult(nativeTypeIndex(TypeCategory::Long), SizeInBits{64}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
	}

	// Get the argument
	ASTNode arg = callExprNode.arguments()[0];
	ExprResult arg_result = visitExpressionNode(arg.as<ExpressionNode>());

	// Extract argument details
	TypeCategory arg_type = arg_result.typeEnum();
	int arg_size = arg_result.size_in_bits.value;
	TypedValue arg_value = toTypedValue(arg_result);

	// Step 1: Arithmetic shift right by 63 to get sign mask (all 1s if negative, all 0s if positive)
	TempVar sign_mask = var_counter.next();
	BinaryOp shift_op{
		.lhs = arg_value,
		.rhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, 63ULL),
		.result = sign_mask};
	ir_.addInstruction(IrInstruction(IrOpcode::ShiftRight, std::move(shift_op), callExprNode.called_from()));

	// Step 2: XOR with sign mask
	TempVar xor_result = var_counter.next();
	BinaryOp xor_op{
		.lhs = arg_value,
		.rhs = makeTypedValue(arg_type, SizeInBits{static_cast<int>(arg_size)}, sign_mask),
		.result = xor_result};
	ir_.addInstruction(IrInstruction(IrOpcode::BitwiseXor, std::move(xor_op), callExprNode.called_from()));

	// Step 3: Subtract sign mask
	TempVar abs_result = var_counter.next();
	BinaryOp sub_op{
		.lhs = makeTypedValue(arg_type, SizeInBits{static_cast<int>(arg_size)}, xor_result),
		.rhs = makeTypedValue(arg_type, SizeInBits{static_cast<int>(arg_size)}, sign_mask),
		.result = abs_result};
	ir_.addInstruction(IrInstruction(IrOpcode::Subtract, std::move(sub_op), callExprNode.called_from()));

	return makeExprResult(nativeTypeIndex(arg_type), SizeInBits{static_cast<int>(arg_size)}, IrOperand{abs_result}, PointerDepth{}, ValueStorage::ContainsData);
}

ExprResult AstToIr::generateBuiltinAbsFloatIntrinsic(const CallExprNode& callExprNode, std::string_view func_name) {
	if (callExprNode.arguments().size() != 1) {
		FLASH_LOG(Codegen, Error, func_name, " requires exactly 1 argument");
		return makeExprResult(nativeTypeIndex(TypeCategory::Double), SizeInBits{64}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
	}

	// Get the argument
	ASTNode arg = callExprNode.arguments()[0];
	ExprResult arg_result = visitExpressionNode(arg.as<ExpressionNode>());

	// Extract argument details
	TypeCategory arg_type = arg_result.typeEnum();
	int arg_size = arg_result.size_in_bits.value;
	TypedValue arg_value = toTypedValue(arg_result);

	// For floating point abs, clear the sign bit using bitwise AND
	// Float (32-bit): AND with 0x7FFFFFFF
	// Double (64-bit): AND with 0x7FFFFFFFFFFFFFFF
	unsigned long long mask = (arg_size == 32) ? 0x7FFFFFFFULL : 0x7FFFFFFFFFFFFFFFULL;

	TempVar abs_result = var_counter.next();
	BinaryOp and_op{
		.lhs = arg_value,
		.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{static_cast<int>(arg_size)}, mask),
		.result = abs_result};
	ir_.addInstruction(IrInstruction(IrOpcode::BitwiseAnd, std::move(and_op), callExprNode.called_from()));

	return makeExprResult(nativeTypeIndex(arg_type), SizeInBits{static_cast<int>(arg_size)}, IrOperand{abs_result}, PointerDepth{}, ValueStorage::ContainsData);
}

bool AstToIr::isVaListPointerType(const ASTNode& arg, const ExprResult& ir_result) const {
	// Check if the argument is an identifier with pointer type
	if (arg.is<ExpressionNode>() && std::holds_alternative<IdentifierNode>(arg.as<ExpressionNode>())) {
		const auto& id = std::get<IdentifierNode>(arg.as<ExpressionNode>());
		if (auto sym = symbol_table.lookup(id.name())) {
			if (sym->is<DeclarationNode>()) {
				const auto& ty = sym->as<DeclarationNode>().type_specifier_node();
				if (ty.runtime_pointer_depth() > 0)
					return true;
			} else if (sym->is<VariableDeclarationNode>()) {
				const auto& ty = sym->as<VariableDeclarationNode>().declaration().type_specifier_node();
				if (ty.runtime_pointer_depth() > 0)
					return true;
			}
		}
	}

	// Fallback: treat as pointer when operand size is pointer sized (common for typedef char*)
	if (ir_result.size_in_bits == SizeInBits{POINTER_SIZE_BITS}) {
		return true;
	}

	return false;
}

ExprResult AstToIr::generateVaArgIntrinsic(const CallExprNode& callExprNode) {
	// __builtin_va_arg takes 2 arguments: va_list variable and type
	// After preprocessing: __builtin_va_arg(args, int) - parser sees this as function call with 2 args
	if (callExprNode.arguments().size() != 2) {
		FLASH_LOG(Codegen, Error, "__builtin_va_arg requires exactly 2 arguments (va_list and type)");
		return makeExprResult(nativeTypeIndex(TypeCategory::Void), SizeInBits{0}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
	}

	// Get the first argument (va_list variable)
	ASTNode arg0 = callExprNode.arguments()[0];
	ExprResult vaListExprResult = visitExpressionNode(arg0.as<ExpressionNode>());

	// Get the second argument (type identifier or type specifier)
	ASTNode arg1 = callExprNode.arguments()[1];

	// Extract type information from the second argument
	TypeCategory requested_type = TypeCategory::Int;
	int requested_size = 32;
	bool is_float_type = false;

	// The second argument can be either an IdentifierNode (from old macro) or TypeSpecifierNode (from new parser)
	// TypeSpecifierNode is stored directly in ASTNode, not in ExpressionNode
	if (arg1.is<TypeSpecifierNode>()) {
		// New parser path: TypeSpecifierNode passed directly
		const auto& type_spec = arg1.as<TypeSpecifierNode>();
		requested_type = type_spec.type();
		requested_size = static_cast<int>(type_spec.size_in_bits());
		is_float_type = (requested_type == TypeCategory::Float || requested_type == TypeCategory::Double);
	} else if (arg1.is<ExpressionNode>() && std::holds_alternative<IdentifierNode>(arg1.as<ExpressionNode>())) {
		// Old path: IdentifierNode with type name
		std::string_view type_name = std::get<IdentifierNode>(arg1.as<ExpressionNode>()).name();

		// Map type names to Type enum
		if (type_name == "int") {
			requested_type = TypeCategory::Int;
			requested_size = 32;
		} else if (type_name == "double") {
			requested_type = TypeCategory::Double;
			requested_size = 64;
			is_float_type = true;
		} else if (type_name == "float") {
			requested_type = TypeCategory::Float;
			requested_size = 32;
			is_float_type = true;
		} else if (type_name == "long") {
			requested_type = TypeCategory::Long;
			requested_size = 64;
		} else if (type_name == "char") {
			requested_type = TypeCategory::Char;
			requested_size = 8;
		} else {
			// Default to int
			requested_type = TypeCategory::Int;
			requested_size = 32;
		}
	}

	// va_list_ir[2] contains the variable/temp identifier
	std::variant<StringHandle, TempVar, LocalVarId> va_list_var;
	if (const auto* temp_var = std::get_if<TempVar>(&vaListExprResult.value)) {
		va_list_var = *temp_var;
	} else if (const auto* string = std::get_if<StringHandle>(&vaListExprResult.value)) {
		va_list_var = *string;
	} else if (const auto* local_id = std::get_if<LocalVarId>(&vaListExprResult.value)) {
		va_list_var = *local_id;
	} else {
		FLASH_LOG(Codegen, Error, "__builtin_va_arg first argument must be a variable");
		return makeExprResult(nativeTypeIndex(TypeCategory::Void), SizeInBits{0}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
	}
	const IrValue va_list_value = std::visit(
		[](const auto& value) -> IrValue { return IrValue{value}; },
		va_list_var);

	// Detect if the user's va_list is a pointer type (e.g., typedef char* va_list;)
	// This must match the detection logic in generateVaStartIntrinsic
	bool va_list_is_pointer = isVaListPointerType(arg0, vaListExprResult);

	if (context_->isItaniumMangling() && !va_list_is_pointer) {
		// Linux/System V AMD64 ABI: Use va_list structure
		// va_list points to a structure with:
		//   unsigned int gp_offset;      (offset 0)
		//   unsigned int fp_offset;      (offset 4)
		//   void *overflow_arg_area;     (offset 8)
		//   void *reg_save_area;         (offset 16)

		// The va_list variable is a char* that points to the va_list structure.
		// We need to load this pointer value into a TempVar.
		TempVar va_list_struct_ptr;
		if (const auto* temp_var = std::get_if<TempVar>(&va_list_var)) {
			// va_list is already a TempVar - use it directly
			va_list_struct_ptr = *temp_var;
		} else {
			// va_list is a variable name - load its value (which is a pointer) into a TempVar
			va_list_struct_ptr = var_counter.next();
			// Use Assignment to load the pointer value from the variable
			AssignmentOp load_pointer;
			load_pointer.result = va_list_struct_ptr;
			load_pointer.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_struct_ptr);
			load_pointer.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_value);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(load_pointer), callExprNode.called_from()));
		}

		// Step 2: Compute address of the appropriate offset field (gp_offset for ints, fp_offset for floats)
		// Step 3: Load current offset value (32-bit unsigned) from the offset field
		TempVar current_offset = var_counter.next();
		DereferenceOp load_offset;
		load_offset.result = current_offset;
		load_offset.pointer.setType(TypeCategory::UnsignedInt); // Reading a 32-bit unsigned offset
		load_offset.pointer.type_index = nativeTypeIndex(TypeCategory::UnsignedInt);
		load_offset.pointer.ir_type = IrType::Integer;
		load_offset.pointer.size_in_bits = SizeInBits{32}; // gp_offset/fp_offset is 32 bits
		load_offset.pointer.pointer_depth = PointerDepth{1};

		if (is_float_type) {
			// fp_offset is at offset 4 - compute va_list_struct_ptr + 4
			TempVar fp_offset_addr = var_counter.next();
			BinaryOp fp_offset_calc;
			fp_offset_calc.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_struct_ptr);
			fp_offset_calc.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, 4ULL);
			fp_offset_calc.result = fp_offset_addr;
			ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(fp_offset_calc), callExprNode.called_from()));

			// Materialize the address before using it
			TempVar materialized_fp_addr = var_counter.next();
			AssignmentOp materialize;
			materialize.result = materialized_fp_addr;
			materialize.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, materialized_fp_addr);
			materialize.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, fp_offset_addr);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(materialize), callExprNode.called_from()));

			// Read 32-bit fp_offset value from [va_list_struct + 4]
			load_offset.pointer.value = materialized_fp_addr;
		} else {
			// gp_offset is at offset 0 - read directly from va_list_struct_ptr
			// Read 32-bit gp_offset value from [va_list_struct + 0]
			load_offset.pointer.value = va_list_struct_ptr;
		}

		ir_.addInstruction(IrInstruction(IrOpcode::Dereference, std::move(load_offset), callExprNode.called_from()));

		// Phase 4: Overflow support - check if offset >= limit and use overflow_arg_area if so
		// For integers: gp_offset limit is 48 (6 registers * 8 bytes)
		// For floats: fp_offset limit is 176 (48 + 8 registers * 16 bytes)
		static size_t va_arg_counter = 0;
		size_t current_va_arg = va_arg_counter++;
		auto reg_path_label = StringTable::createStringHandle(StringBuilder().append("va_arg_reg_").append(current_va_arg));
		auto overflow_path_label = StringTable::createStringHandle(StringBuilder().append("va_arg_overflow_").append(current_va_arg));
		auto va_arg_end_label = StringTable::createStringHandle(StringBuilder().append("va_arg_end_").append(current_va_arg));

		// Allocate result variable that will be assigned in both paths
		TempVar value = var_counter.next();

		// Calculate the slot size for integer types based on the type size
		// For floats: 16 bytes (XMM register), for integers: round up to 8-byte boundary
		// System V AMD64 ABI: structs up to 16 bytes use 1-2 register slots
		unsigned long long slot_size = is_float_type ? 16ULL : ((requested_size + 63) / 64) * 8;

		// Compare current_offset < limit (48 for int, 176 for float)
		// For larger types, we need to check if there's enough space for the full type
		unsigned long long offset_limit = is_float_type ? 176ULL : 48ULL;
		TempVar cmp_result = var_counter.next();
		BinaryOp compare_op;
		compare_op.lhs = makeTypedValue(TypeCategory::UnsignedInt, SizeInBits{32}, current_offset);
		// Adjust limit: need to have slot_size bytes remaining
		compare_op.rhs = makeTypedValue(TypeCategory::UnsignedInt, SizeInBits{32}, offset_limit - slot_size + 8);
		compare_op.result = cmp_result;
		ir_.addInstruction(IrInstruction(IrOpcode::UnsignedLessThan, std::move(compare_op), callExprNode.called_from()));

		// Conditional branch: if (current_offset < limit) goto reg_path else goto overflow_path
		CondBranchOp cond_branch;
		cond_branch.label_true = reg_path_label;
		cond_branch.label_false = overflow_path_label;
		cond_branch.condition = makeTypedValue(TypeCategory::Bool, SizeInBits{1}, cmp_result);
		ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, std::move(cond_branch), callExprNode.called_from()));

		// ============ REGISTER PATH ============
		ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = reg_path_label}, callExprNode.called_from()));

		// Step 4: Load reg_save_area pointer (at offset 16)
		TempVar reg_save_area_field_addr = var_counter.next();
		BinaryOp reg_save_addr;
		reg_save_addr.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_struct_ptr);
		reg_save_addr.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, 16ULL);
		reg_save_addr.result = reg_save_area_field_addr;
		ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(reg_save_addr), callExprNode.called_from()));

		// Materialize the address before using it
		TempVar materialized_reg_save_addr = var_counter.next();
		AssignmentOp materialize_reg;
		materialize_reg.result = materialized_reg_save_addr;
		materialize_reg.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, materialized_reg_save_addr);
		materialize_reg.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, reg_save_area_field_addr);
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(materialize_reg), callExprNode.called_from()));

		TempVar reg_save_area_ptr = var_counter.next();
		DereferenceOp load_reg_save_ptr;
		load_reg_save_ptr.result = reg_save_area_ptr;
		load_reg_save_ptr.pointer.setType(TypeCategory::UnsignedLongLong);
		load_reg_save_ptr.pointer.type_index = nativeTypeIndex(TypeCategory::UnsignedLongLong);
		load_reg_save_ptr.pointer.ir_type = IrType::Integer;
		load_reg_save_ptr.pointer.size_in_bits = SizeInBits{64}; // Pointer is always 64 bits
		load_reg_save_ptr.pointer.pointer_depth = PointerDepth{1};
		load_reg_save_ptr.pointer.value = materialized_reg_save_addr;
		ir_.addInstruction(IrInstruction(IrOpcode::Dereference, std::move(load_reg_save_ptr), callExprNode.called_from()));

		// Step 5: Compute address: reg_save_area + current_offset
		TempVar arg_addr = var_counter.next();
		BinaryOp compute_addr;
		compute_addr.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, reg_save_area_ptr);
		// Need to convert offset from uint32 to uint64 for addition
		TempVar offset_64 = var_counter.next();
		AssignmentOp convert_offset;
		convert_offset.result = offset_64;
		convert_offset.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, offset_64);
		convert_offset.rhs = makeTypedValue(TypeCategory::UnsignedInt, SizeInBits{32}, current_offset);
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(convert_offset), callExprNode.called_from()));

		compute_addr.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, offset_64);
		compute_addr.result = arg_addr;
		ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(compute_addr), callExprNode.called_from()));

		// Step 6: Read the value at arg_addr
		TempVar reg_value = var_counter.next();
		DereferenceOp read_reg_value;
		read_reg_value.result = reg_value;
		read_reg_value.pointer.setType(requested_type);
		read_reg_value.pointer.type_index = nativeTypeIndex(requested_type);
		read_reg_value.pointer.size_in_bits = SizeInBits{static_cast<int>(requested_size)};
		read_reg_value.pointer.pointer_depth = PointerDepth{1};
		read_reg_value.pointer.value = arg_addr;
		ir_.addInstruction(IrInstruction(IrOpcode::Dereference, std::move(read_reg_value), callExprNode.called_from()));

		// Assign to result variable
		AssignmentOp assign_reg_result;
		assign_reg_result.result = value;
		assign_reg_result.lhs = makeTypedValue(requested_type, SizeInBits{static_cast<int>(requested_size)}, value);
		assign_reg_result.rhs = makeTypedValue(requested_type, SizeInBits{static_cast<int>(requested_size)}, reg_value);
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_reg_result), callExprNode.called_from()));

		// Step 7: Increment the offset by slot_size and store back
		// slot_size is 16 for floats (XMM regs), or rounded up to 8-byte boundary for integers/structs
		TempVar new_offset = var_counter.next();
		BinaryOp increment_offset;
		increment_offset.lhs = makeTypedValue(TypeCategory::UnsignedInt, SizeInBits{32}, current_offset);
		increment_offset.rhs = makeTypedValue(TypeCategory::UnsignedInt, SizeInBits{32}, slot_size);
		increment_offset.result = new_offset;
		ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(increment_offset), callExprNode.called_from()));

		// Step 8: Store updated offset back to the appropriate field in the structure
		TempVar materialized_offset = var_counter.next();
		AssignmentOp materialize;
		materialize.result = materialized_offset;
		materialize.lhs = makeTypedValue(TypeCategory::UnsignedInt, SizeInBits{32}, materialized_offset);
		materialize.rhs = makeTypedValue(TypeCategory::UnsignedInt, SizeInBits{32}, new_offset);
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(materialize), callExprNode.called_from()));

		DereferenceStoreOp store_offset;
		store_offset.pointer.setType(TypeCategory::UnsignedInt);
		store_offset.pointer.type_index = nativeTypeIndex(TypeCategory::UnsignedInt);
		store_offset.pointer.ir_type = IrType::Integer;
		store_offset.pointer.size_in_bits = SizeInBits{64}; // Pointer is always 64 bits
		store_offset.pointer.pointer_depth = PointerDepth{1};
		if (is_float_type) {
			// Store to fp_offset field at offset 4
			TempVar fp_offset_store_addr = var_counter.next();
			BinaryOp fp_store_addr_calc;
			fp_store_addr_calc.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_struct_ptr);
			fp_store_addr_calc.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, 4ULL);
			fp_store_addr_calc.result = fp_offset_store_addr;
			ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(fp_store_addr_calc), callExprNode.called_from()));

			TempVar materialized_addr = var_counter.next();
			AssignmentOp materialize_addr;
			materialize_addr.result = materialized_addr;
			materialize_addr.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, materialized_addr);
			materialize_addr.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, fp_offset_store_addr);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(materialize_addr), callExprNode.called_from()));

			store_offset.pointer.value = materialized_addr;
		} else {
			// Store to gp_offset field at offset 0
			store_offset.pointer.value = va_list_struct_ptr;
		}
		store_offset.value = makeTypedValue(TypeCategory::UnsignedInt, SizeInBits{32}, materialized_offset);
		ir_.addInstruction(IrInstruction(IrOpcode::DereferenceStore, std::move(store_offset), callExprNode.called_from()));

		// Jump to end
		ir_.addInstruction(IrInstruction(IrOpcode::Branch, BranchOp{.target_label = va_arg_end_label}, callExprNode.called_from()));

		// ============ OVERFLOW PATH ============
		ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = overflow_path_label}, callExprNode.called_from()));

		// Load overflow_arg_area pointer (at offset 8)
		TempVar overflow_field_addr = var_counter.next();
		BinaryOp overflow_addr_calc;
		overflow_addr_calc.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_struct_ptr);
		overflow_addr_calc.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, 8ULL);
		overflow_addr_calc.result = overflow_field_addr;
		ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(overflow_addr_calc), callExprNode.called_from()));

		// Materialize before dereferencing
		TempVar materialized_overflow_addr = var_counter.next();
		AssignmentOp materialize_overflow;
		materialize_overflow.result = materialized_overflow_addr;
		materialize_overflow.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, materialized_overflow_addr);
		materialize_overflow.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, overflow_field_addr);
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(materialize_overflow), callExprNode.called_from()));

		TempVar overflow_ptr = var_counter.next();
		DereferenceOp load_overflow_ptr;
		load_overflow_ptr.result = overflow_ptr;
		load_overflow_ptr.pointer.setType(TypeCategory::UnsignedLongLong);
		load_overflow_ptr.pointer.type_index = nativeTypeIndex(TypeCategory::UnsignedLongLong);
		load_overflow_ptr.pointer.ir_type = IrType::Integer;
		load_overflow_ptr.pointer.size_in_bits = SizeInBits{64};
		load_overflow_ptr.pointer.pointer_depth = PointerDepth{1};
		load_overflow_ptr.pointer.value = materialized_overflow_addr;
		ir_.addInstruction(IrInstruction(IrOpcode::Dereference, std::move(load_overflow_ptr), callExprNode.called_from()));

		// Read value from overflow_arg_area
		TempVar overflow_value = var_counter.next();
		DereferenceOp read_overflow_value;
		read_overflow_value.result = overflow_value;
		read_overflow_value.pointer.setType(requested_type);
		read_overflow_value.pointer.type_index = nativeTypeIndex(requested_type);
		read_overflow_value.pointer.size_in_bits = SizeInBits{static_cast<int>(requested_size)};
		read_overflow_value.pointer.pointer_depth = PointerDepth{1};
		read_overflow_value.pointer.value = overflow_ptr;
		ir_.addInstruction(IrInstruction(IrOpcode::Dereference, std::move(read_overflow_value), callExprNode.called_from()));

		// Assign to result variable
		AssignmentOp assign_overflow_result;
		assign_overflow_result.result = value;
		assign_overflow_result.lhs = makeTypedValue(requested_type, SizeInBits{static_cast<int>(requested_size)}, value);
		assign_overflow_result.rhs = makeTypedValue(requested_type, SizeInBits{static_cast<int>(requested_size)}, overflow_value);
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_overflow_result), callExprNode.called_from()));

		// Advance overflow_arg_area by the actual stack argument size (always 8 bytes on x64 stack)
		// Note: slot_size is for register save area; stack always uses 8-byte slots
		unsigned long long overflow_advance = (requested_size + 63) / 64 * 8; // Round up to 8-byte boundary
		TempVar new_overflow_ptr = var_counter.next();
		BinaryOp advance_overflow;
		advance_overflow.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, overflow_ptr);
		advance_overflow.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, overflow_advance);
		advance_overflow.result = new_overflow_ptr;
		ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(advance_overflow), callExprNode.called_from()));

		// Store updated overflow_arg_area back to structure
		DereferenceStoreOp store_overflow;
		store_overflow.pointer.setType(TypeCategory::UnsignedLongLong);
		store_overflow.pointer.type_index = nativeTypeIndex(TypeCategory::UnsignedLongLong);
		store_overflow.pointer.ir_type = IrType::Integer;
		store_overflow.pointer.size_in_bits = SizeInBits{64};
		store_overflow.pointer.pointer_depth = PointerDepth{1};
		store_overflow.pointer.value = materialized_overflow_addr;
		store_overflow.value = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, new_overflow_ptr);
		ir_.addInstruction(IrInstruction(IrOpcode::DereferenceStore, std::move(store_overflow), callExprNode.called_from()));

		// ============ END LABEL ============
		ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = va_arg_end_label}, callExprNode.called_from()));

		return makeExprResult(nativeTypeIndex(requested_type), SizeInBits{static_cast<int>(requested_size)}, IrOperand{value}, PointerDepth{}, ValueStorage::ContainsData);

	} else {
		// Windows/MSVC ABI or Linux with simple char* va_list
		// On Linux: va_start now points to the va_list structure, so use structure-based approach
		// On Windows: va_list is a simple pointer, use pointer-based approach

		if (context_->isItaniumMangling()) {
			// Linux/System V AMD64: char* va_list now points to va_list structure
			// Use the same structure-based approach with overflow support

			// Step 1: Load the va_list pointer (points to va_list structure)
			TempVar va_list_struct_ptr = var_counter.next();
			AssignmentOp load_ptr_op;
			load_ptr_op.result = va_list_struct_ptr;
			load_ptr_op.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_struct_ptr);
			load_ptr_op.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_value);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(load_ptr_op), callExprNode.called_from()));

			// Load gp_offset (offset 0) for integers, or fp_offset (offset 4) for floats
			TempVar current_offset = var_counter.next();
			DereferenceOp load_offset;
			load_offset.result = current_offset;
			load_offset.pointer.setType(TypeCategory::UnsignedInt);
			load_offset.pointer.type_index = nativeTypeIndex(TypeCategory::UnsignedInt);
			load_offset.pointer.ir_type = IrType::Integer;
			load_offset.pointer.size_in_bits = SizeInBits{32};
			load_offset.pointer.pointer_depth = PointerDepth{1};

			if (is_float_type) {
				// fp_offset is at offset 4 - compute va_list_struct_ptr + 4
				TempVar fp_offset_addr = var_counter.next();
				BinaryOp fp_offset_calc;
				fp_offset_calc.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_struct_ptr);
				fp_offset_calc.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, 4ULL);
				fp_offset_calc.result = fp_offset_addr;
				ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(fp_offset_calc), callExprNode.called_from()));

				// Materialize the address before using it
				TempVar materialized_fp_addr = var_counter.next();
				AssignmentOp materialize;
				materialize.result = materialized_fp_addr;
				materialize.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, materialized_fp_addr);
				materialize.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, fp_offset_addr);
				ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(materialize), callExprNode.called_from()));

				// Read 32-bit fp_offset value from [va_list_struct + 4]
				load_offset.pointer.value = materialized_fp_addr;
			} else {
				// gp_offset is at offset 0 - read directly from va_list_struct_ptr
				load_offset.pointer.value = va_list_struct_ptr;
			}
			ir_.addInstruction(IrInstruction(IrOpcode::Dereference, std::move(load_offset), callExprNode.called_from()));

			// Phase 4: Overflow support with conditional branch
			static size_t va_arg_ptr_counter = 0;
			size_t current_va_arg = va_arg_ptr_counter++;
			auto reg_path_label = StringTable::createStringHandle(StringBuilder().append("va_arg_ptr_reg_").append(current_va_arg));
			auto overflow_path_label = StringTable::createStringHandle(StringBuilder().append("va_arg_ptr_overflow_").append(current_va_arg));
			auto va_arg_end_label = StringTable::createStringHandle(StringBuilder().append("va_arg_ptr_end_").append(current_va_arg));

			// Allocate result variable
			TempVar value = var_counter.next();

			// Calculate the slot size for integer types based on the type size
			// For floats: 16 bytes (XMM register), for integers: round up to 8-byte boundary
			unsigned long long slot_size = is_float_type ? 16ULL : ((requested_size + 63) / 64) * 8;

			// Compare current_offset < limit (48 for int, 176 for float)
			// For larger types, we need to check if there's enough space for the full type
			unsigned long long offset_limit = is_float_type ? 176ULL : 48ULL;
			TempVar cmp_result = var_counter.next();
			BinaryOp compare_op;
			compare_op.lhs = makeTypedValue(TypeCategory::UnsignedInt, SizeInBits{32}, current_offset);
			// Adjust limit: need to have slot_size bytes remaining
			compare_op.rhs = makeTypedValue(TypeCategory::UnsignedInt, SizeInBits{32}, offset_limit - slot_size + 8);
			compare_op.result = cmp_result;
			ir_.addInstruction(IrInstruction(IrOpcode::UnsignedLessThan, std::move(compare_op), callExprNode.called_from()));

			// Conditional branch
			CondBranchOp cond_branch;
			cond_branch.label_true = reg_path_label;
			cond_branch.label_false = overflow_path_label;
			cond_branch.condition = makeTypedValue(TypeCategory::Bool, SizeInBits{1}, cmp_result);
			ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, std::move(cond_branch), callExprNode.called_from()));

			// ============ REGISTER PATH ============
			ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = reg_path_label}, callExprNode.called_from()));

			// Load reg_save_area pointer (at offset 16)
			TempVar reg_save_area_field_addr = var_counter.next();
			BinaryOp reg_save_addr;
			reg_save_addr.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_struct_ptr);
			reg_save_addr.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, 16ULL);
			reg_save_addr.result = reg_save_area_field_addr;
			ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(reg_save_addr), callExprNode.called_from()));

			TempVar materialized_reg_save_addr = var_counter.next();
			AssignmentOp materialize_reg;
			materialize_reg.result = materialized_reg_save_addr;
			materialize_reg.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, materialized_reg_save_addr);
			materialize_reg.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, reg_save_area_field_addr);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(materialize_reg), callExprNode.called_from()));

			TempVar reg_save_area_ptr = var_counter.next();
			DereferenceOp load_reg_save_ptr;
			load_reg_save_ptr.result = reg_save_area_ptr;
			load_reg_save_ptr.pointer.setType(TypeCategory::UnsignedLongLong);
			load_reg_save_ptr.pointer.type_index = nativeTypeIndex(TypeCategory::UnsignedLongLong);
			load_reg_save_ptr.pointer.ir_type = IrType::Integer;
			load_reg_save_ptr.pointer.size_in_bits = SizeInBits{64};
			load_reg_save_ptr.pointer.pointer_depth = PointerDepth{1};
			load_reg_save_ptr.pointer.value = materialized_reg_save_addr;
			ir_.addInstruction(IrInstruction(IrOpcode::Dereference, std::move(load_reg_save_ptr), callExprNode.called_from()));

			// Compute address: reg_save_area + current_offset
			TempVar offset_64 = var_counter.next();
			AssignmentOp convert_offset;
			convert_offset.result = offset_64;
			convert_offset.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, offset_64);
			convert_offset.rhs = makeTypedValue(TypeCategory::UnsignedInt, SizeInBits{32}, current_offset);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(convert_offset), callExprNode.called_from()));

			TempVar arg_addr = var_counter.next();
			BinaryOp compute_addr;
			compute_addr.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, reg_save_area_ptr);
			compute_addr.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, offset_64);
			compute_addr.result = arg_addr;
			ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(compute_addr), callExprNode.called_from()));

			// Read value
			TempVar reg_value = var_counter.next();
			DereferenceOp read_reg_value;
			read_reg_value.result = reg_value;
			read_reg_value.pointer.setType(requested_type);
			read_reg_value.pointer.type_index = nativeTypeIndex(requested_type);
			read_reg_value.pointer.size_in_bits = SizeInBits{static_cast<int>(requested_size)};
			read_reg_value.pointer.pointer_depth = PointerDepth{1};
			read_reg_value.pointer.value = arg_addr;
			ir_.addInstruction(IrInstruction(IrOpcode::Dereference, std::move(read_reg_value), callExprNode.called_from()));

			// Assign to result
			AssignmentOp assign_reg_result;
			assign_reg_result.result = value;
			assign_reg_result.lhs = makeTypedValue(requested_type, SizeInBits{static_cast<int>(requested_size)}, value);
			assign_reg_result.rhs = makeTypedValue(requested_type, SizeInBits{static_cast<int>(requested_size)}, reg_value);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_reg_result), callExprNode.called_from()));

			// Increment gp_offset by slot_size, or fp_offset by 16
			TempVar new_offset = var_counter.next();
			BinaryOp increment_offset;
			increment_offset.lhs = makeTypedValue(TypeCategory::UnsignedInt, SizeInBits{32}, current_offset);
			increment_offset.rhs = makeTypedValue(TypeCategory::UnsignedInt, SizeInBits{32}, slot_size);
			increment_offset.result = new_offset;
			ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(increment_offset), callExprNode.called_from()));

			TempVar materialized_offset = var_counter.next();
			AssignmentOp materialize_off;
			materialize_off.result = materialized_offset;
			materialize_off.lhs = makeTypedValue(TypeCategory::UnsignedInt, SizeInBits{32}, materialized_offset);
			materialize_off.rhs = makeTypedValue(TypeCategory::UnsignedInt, SizeInBits{32}, new_offset);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(materialize_off), callExprNode.called_from()));

			DereferenceStoreOp store_offset;
			store_offset.pointer.setType(TypeCategory::UnsignedInt);
			store_offset.pointer.type_index = nativeTypeIndex(TypeCategory::UnsignedInt);
			store_offset.pointer.ir_type = IrType::Integer;
			store_offset.pointer.size_in_bits = SizeInBits{64};
			store_offset.pointer.pointer_depth = PointerDepth{1};
			if (is_float_type) {
				// Store to fp_offset field at offset 4
				TempVar fp_offset_store_addr = var_counter.next();
				BinaryOp fp_store_addr_calc;
				fp_store_addr_calc.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_struct_ptr);
				fp_store_addr_calc.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, 4ULL);
				fp_store_addr_calc.result = fp_offset_store_addr;
				ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(fp_store_addr_calc), callExprNode.called_from()));

				TempVar materialized_addr = var_counter.next();
				AssignmentOp materialize_addr;
				materialize_addr.result = materialized_addr;
				materialize_addr.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, materialized_addr);
				materialize_addr.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, fp_offset_store_addr);
				ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(materialize_addr), callExprNode.called_from()));

				store_offset.pointer.value = materialized_addr;
			} else {
				// Store to gp_offset field at offset 0
				store_offset.pointer.value = va_list_struct_ptr;
			}
			store_offset.value = makeTypedValue(TypeCategory::UnsignedInt, SizeInBits{32}, materialized_offset);
			ir_.addInstruction(IrInstruction(IrOpcode::DereferenceStore, std::move(store_offset), callExprNode.called_from()));

			// Jump to end
			ir_.addInstruction(IrInstruction(IrOpcode::Branch, BranchOp{.target_label = va_arg_end_label}, callExprNode.called_from()));

			// ============ OVERFLOW PATH ============
			ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = overflow_path_label}, callExprNode.called_from()));

			// Load overflow_arg_area (at offset 8)
			TempVar overflow_field_addr = var_counter.next();
			BinaryOp overflow_addr_calc;
			overflow_addr_calc.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_struct_ptr);
			overflow_addr_calc.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, 8ULL);
			overflow_addr_calc.result = overflow_field_addr;
			ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(overflow_addr_calc), callExprNode.called_from()));

			TempVar materialized_overflow_addr = var_counter.next();
			AssignmentOp materialize_overflow;
			materialize_overflow.result = materialized_overflow_addr;
			materialize_overflow.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, materialized_overflow_addr);
			materialize_overflow.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, overflow_field_addr);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(materialize_overflow), callExprNode.called_from()));

			TempVar overflow_ptr = var_counter.next();
			DereferenceOp load_overflow_ptr;
			load_overflow_ptr.result = overflow_ptr;
			load_overflow_ptr.pointer.setType(TypeCategory::UnsignedLongLong);
			load_overflow_ptr.pointer.type_index = nativeTypeIndex(TypeCategory::UnsignedLongLong);
			load_overflow_ptr.pointer.ir_type = IrType::Integer;
			load_overflow_ptr.pointer.size_in_bits = SizeInBits{64};
			load_overflow_ptr.pointer.pointer_depth = PointerDepth{1};
			load_overflow_ptr.pointer.value = materialized_overflow_addr;
			ir_.addInstruction(IrInstruction(IrOpcode::Dereference, std::move(load_overflow_ptr), callExprNode.called_from()));

			// Read value from overflow area
			TempVar overflow_value = var_counter.next();
			DereferenceOp read_overflow_value;
			read_overflow_value.result = overflow_value;
			read_overflow_value.pointer.setType(requested_type);
			read_overflow_value.pointer.type_index = nativeTypeIndex(requested_type);
			read_overflow_value.pointer.size_in_bits = SizeInBits{static_cast<int>(requested_size)};
			read_overflow_value.pointer.pointer_depth = PointerDepth{1};
			read_overflow_value.pointer.value = overflow_ptr;
			ir_.addInstruction(IrInstruction(IrOpcode::Dereference, std::move(read_overflow_value), callExprNode.called_from()));

			// Assign to result
			AssignmentOp assign_overflow_result;
			assign_overflow_result.result = value;
			assign_overflow_result.lhs = makeTypedValue(requested_type, SizeInBits{static_cast<int>(requested_size)}, value);
			assign_overflow_result.rhs = makeTypedValue(requested_type, SizeInBits{static_cast<int>(requested_size)}, overflow_value);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_overflow_result), callExprNode.called_from()));

			// Advance overflow_arg_area by the actual stack argument size (always 8 bytes per slot on x64 stack)
			unsigned long long overflow_advance = (requested_size + 63) / 64 * 8; // Round up to 8-byte boundary
			TempVar new_overflow_ptr = var_counter.next();
			BinaryOp advance_overflow;
			advance_overflow.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, overflow_ptr);
			advance_overflow.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, overflow_advance);
			advance_overflow.result = new_overflow_ptr;
			ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(advance_overflow), callExprNode.called_from()));

			DereferenceStoreOp store_overflow;
			store_overflow.pointer.setType(TypeCategory::UnsignedLongLong);
			store_overflow.pointer.type_index = nativeTypeIndex(TypeCategory::UnsignedLongLong);
			store_overflow.pointer.ir_type = IrType::Integer;
			store_overflow.pointer.size_in_bits = SizeInBits{64};
			store_overflow.pointer.pointer_depth = PointerDepth{1};
			store_overflow.pointer.value = materialized_overflow_addr;
			store_overflow.value = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, new_overflow_ptr);
			ir_.addInstruction(IrInstruction(IrOpcode::DereferenceStore, std::move(store_overflow), callExprNode.called_from()));

			// ============ END LABEL ============
			ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = va_arg_end_label}, callExprNode.called_from()));

			return makeExprResult(nativeTypeIndex(requested_type), SizeInBits{static_cast<int>(requested_size)}, IrOperand{value}, PointerDepth{}, ValueStorage::ContainsData);

		} else {
			// Windows/MSVC ABI: Simple pointer-based approach
			// va_list is a char* that directly holds the address of the next variadic argument

			// Step 1: Load the current pointer value from va_list variable
			TempVar current_ptr = var_counter.next();
			AssignmentOp load_ptr_op;
			load_ptr_op.result = current_ptr;
			load_ptr_op.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, current_ptr);
			load_ptr_op.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_value);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(load_ptr_op), callExprNode.called_from()));

			// Step 2: Read the value at the current pointer
			// Win64 ABI: structs > 8 bytes are passed by pointer in variadic calls,
			// so the stack slot holds a pointer to the struct, not the struct itself.
			// We need to read the pointer first, then dereference it.
			bool is_indirect_struct = (requested_type == TypeCategory::Struct && requested_size > 64);

			TempVar value = var_counter.next();
			if (is_indirect_struct) {
				// Large struct: stack slot contains a pointer to the struct
				// Step 2a: Read the pointer from the stack slot
				TempVar struct_ptr = var_counter.next();
				DereferenceOp deref_ptr_op;
				deref_ptr_op.result = struct_ptr;
				deref_ptr_op.pointer.setType(TypeCategory::UnsignedLongLong);
				deref_ptr_op.pointer.type_index = nativeTypeIndex(TypeCategory::UnsignedLongLong);
				deref_ptr_op.pointer.ir_type = IrType::Integer;
				deref_ptr_op.pointer.size_in_bits = SizeInBits{64};
				deref_ptr_op.pointer.pointer_depth = PointerDepth{1};
				deref_ptr_op.pointer.value = current_ptr;
				ir_.addInstruction(IrInstruction(IrOpcode::Dereference, std::move(deref_ptr_op), callExprNode.called_from()));

				// Step 2b: Dereference the struct pointer to get the actual struct
				DereferenceOp deref_struct_op;
				deref_struct_op.result = value;
				deref_struct_op.pointer.setType(requested_type);
				deref_struct_op.pointer.type_index = nativeTypeIndex(requested_type);
				deref_struct_op.pointer.size_in_bits = SizeInBits{static_cast<int>(requested_size)};
				deref_struct_op.pointer.pointer_depth = PointerDepth{1};
				deref_struct_op.pointer.value = struct_ptr;
				ir_.addInstruction(IrInstruction(IrOpcode::Dereference, std::move(deref_struct_op), callExprNode.called_from()));
			} else {
				// Small types (≤8 bytes): read value directly from stack slot
				DereferenceOp deref_value_op;
				deref_value_op.result = value;
				deref_value_op.pointer.setType(requested_type);
				deref_value_op.pointer.type_index = nativeTypeIndex(requested_type);
				deref_value_op.pointer.size_in_bits = SizeInBits{static_cast<int>(requested_size)};
				deref_value_op.pointer.pointer_depth = PointerDepth{1};
				deref_value_op.pointer.value = current_ptr;
				ir_.addInstruction(IrInstruction(IrOpcode::Dereference, std::move(deref_value_op), callExprNode.called_from()));
			}

			// Step 3: Advance va_list by 8 bytes (always 8 - even for large structs,
			// since the stack slot holds a pointer, not the struct itself)
			TempVar next_ptr = var_counter.next();
			BinaryOp add_op;
			add_op.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, current_ptr);
			add_op.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, 8ULL);
			add_op.result = next_ptr;
			ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(add_op), callExprNode.called_from()));

			// Step 4: Store the updated pointer back to va_list
			AssignmentOp assign_op;
			assign_op.result = var_counter.next(); // unused but required
			assign_op.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_value);
			assign_op.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, next_ptr);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), callExprNode.called_from()));

			return makeExprResult(nativeTypeIndex(requested_type), SizeInBits{static_cast<int>(requested_size)}, IrOperand{value}, PointerDepth{}, ValueStorage::ContainsData);
		}
	}
}

ExprResult AstToIr::generateVaStartIntrinsic(const CallExprNode& callExprNode) {
	// __builtin_va_start takes 2 arguments: va_list (not pointer!), and last fixed parameter
	if (callExprNode.arguments().size() != 2) {
		FLASH_LOG(Codegen, Error, "__builtin_va_start requires exactly 2 arguments");
		return makeExprResult(nativeTypeIndex(TypeCategory::Void), SizeInBits{0}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
	}

	// Get the first argument (va_list variable)
	ASTNode arg0 = callExprNode.arguments()[0];
	ExprResult arg0ExprResult = visitExpressionNode(arg0.as<ExpressionNode>());

	// Detect if the user's va_list is a pointer type (e.g., typedef char* va_list;)
	bool va_list_is_pointer = isVaListPointerType(arg0, arg0ExprResult);

	// Get the second argument (last fixed parameter)
	ASTNode arg1 = callExprNode.arguments()[1];
	[[maybe_unused]] auto arg1_ir = visitExpressionNode(arg1.as<ExpressionNode>());

	// The second argument should be an identifier (the parameter name)
	std::string_view last_param_name;
	if (std::holds_alternative<IdentifierNode>(arg1.as<ExpressionNode>())) {
		last_param_name = std::get<IdentifierNode>(arg1.as<ExpressionNode>()).name();
	} else {
		FLASH_LOG(Codegen, Error, "__builtin_va_start second argument must be a parameter name");
		return makeExprResult(nativeTypeIndex(TypeCategory::Void), SizeInBits{0}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
	}

	// Platform-specific varargs implementation:
	// - Windows (MSVC mangling): variadic args on stack, use &last_param + 8
	// - Linux (Itanium mangling): variadic args in registers, initialize va_list structure

	if (context_->isItaniumMangling() && !va_list_is_pointer) {
		// Linux/System V AMD64 ABI: Use va_list structure
		// The structure has already been initialized in the function prologue by IRConverter.
		// We just need to assign the address of the va_list structure to the user's va_list variable.

		// Get address of the va_list structure
		TempVar va_list_struct_addr = emitAddressOf(TypeCategory::Char, 8, IrValue(StringTable::getOrInternStringHandle("__varargs_va_list_struct__"sv)), callExprNode.called_from());

		// Finally, assign the address of the va_list structure to the user's va_list variable (char* pointer)
		// Get the va_list variable from arg0ExprResult.value
		std::variant<StringHandle, TempVar, LocalVarId> va_list_var;
		if (std::holds_alternative<IdentifierNode>(arg0.as<ExpressionNode>())) {
			const auto& id = std::get<IdentifierNode>(arg0.as<ExpressionNode>());
			const VariableKey va_list_key = resolvedVariableKey(id.name());
			if (const auto* string = std::get_if<StringHandle>(&va_list_key)) {
				va_list_var = *string;
			} else {
				va_list_var = std::get<LocalVarId>(va_list_key);
			}
		} else if (const auto* temp_var = std::get_if<TempVar>(&arg0ExprResult.value)) {
			va_list_var = *temp_var;
		} else if (const auto* string = std::get_if<StringHandle>(&arg0ExprResult.value)) {
			va_list_var = *string;
		} else if (const auto* local_id = std::get_if<LocalVarId>(&arg0ExprResult.value)) {
			va_list_var = *local_id;
		} else {
			FLASH_LOG(Codegen, Error, "__builtin_va_start first argument must be a variable or temp");
			return makeExprResult(nativeTypeIndex(TypeCategory::Void), SizeInBits{0}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
		}
		const IrValue va_list_value = std::visit(
			[](const auto& value) -> IrValue { return IrValue{value}; },
			va_list_var);

		AssignmentOp final_assign;
		std::visit([&](const auto& variable) { final_assign.result = variable; }, va_list_var);
		final_assign.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_value);
		final_assign.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_struct_addr);
		ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(final_assign), callExprNode.called_from()));

	} else {
		// va_list is a simple char* pointer type (typedef char* va_list;)
		// On Windows: variadic args are on the stack, so use &last_param + 8
		// On Linux: variadic args are in registers saved to reg_save_area, point there instead

		std::variant<StringHandle, TempVar, LocalVarId> va_list_var;
		if (std::holds_alternative<IdentifierNode>(arg0.as<ExpressionNode>())) {
			const auto& id = std::get<IdentifierNode>(arg0.as<ExpressionNode>());
			const VariableKey va_list_key = resolvedVariableKey(id.name());
			if (const auto* string = std::get_if<StringHandle>(&va_list_key)) {
				va_list_var = *string;
			} else {
				va_list_var = std::get<LocalVarId>(va_list_key);
			}
		} else if (const auto* temp_var = std::get_if<TempVar>(&arg0ExprResult.value)) {
			va_list_var = *temp_var;
		} else if (const auto* string = std::get_if<StringHandle>(&arg0ExprResult.value)) {
			va_list_var = *string;
		} else if (const auto* local_id = std::get_if<LocalVarId>(&arg0ExprResult.value)) {
			va_list_var = *local_id;
		} else {
			FLASH_LOG(Codegen, Error, "__builtin_va_start first argument must be a variable or temp");
			return makeExprResult(nativeTypeIndex(TypeCategory::Void), SizeInBits{0}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
		}
		const IrValue va_list_value = std::visit(
			[](const auto& value) -> IrValue { return IrValue{value}; },
			va_list_var);

		if (context_->isItaniumMangling()) {
			// Linux/System V AMD64: Use va_list structure internally even for char* va_list
			// Phase 4: Point to the va_list structure so va_arg can access gp_offset and overflow_arg_area
			// This enables proper overflow support when >5 variadic int args are passed

			// Get address of va_list structure
			TempVar va_struct_addr = emitAddressOf(TypeCategory::Char, 8, IrValue(StringTable::getOrInternStringHandle("__varargs_va_list_struct__"sv)), callExprNode.called_from());

			// Assign to va_list variable
			AssignmentOp assign_op;
			std::visit([&](const auto& variable) { assign_op.result = variable; }, va_list_var);
			assign_op.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_value);
			assign_op.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_struct_addr);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), callExprNode.called_from()));
		} else {
			// Windows/MSVC ABI: Compute &last_param + 8 (variadic args are on stack)
			TempVar last_param_addr = var_counter.next();

			// Generate AddressOf IR for the last parameter
			AddressOfOp addr_op;
			addr_op.result = last_param_addr;
			// Get the type of the last parameter from the symbol table
			auto param_symbol = symbol_table.lookup(last_param_name);
			if (!param_symbol.has_value()) {
				FLASH_LOG(Codegen, Error, "Parameter '", last_param_name, "' not found in __builtin_va_start");
				return makeExprResult(nativeTypeIndex(TypeCategory::Void), SizeInBits{0}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
			}
			const DeclarationNode& param_decl = param_symbol->as<DeclarationNode>();
			const TypeSpecifierNode& param_type = param_decl.type_specifier_node();

			addr_op.operand.setType(param_type.category());
			addr_op.operand.ir_type = toIrType(param_type.type());
			addr_op.operand.size_in_bits = SizeInBits{param_type.size_in_bits()};
			addr_op.operand.pointer_depth = PointerDepth{static_cast<int>(param_type.runtime_pointer_depth())};
			addr_op.operand.value = StringTable::getOrInternStringHandle(last_param_name);
			ir_.addInstruction(IrInstruction(IrOpcode::AddressOf, std::move(addr_op), callExprNode.called_from()));

			// Add 8 bytes (64 bits) to get to the next parameter slot
			TempVar va_start_addr = var_counter.next();
			BinaryOp add_op;
			add_op.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, last_param_addr);
			add_op.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, 8ULL);
			add_op.result = va_start_addr;
			ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(add_op), callExprNode.called_from()));

			// Assign to va_list variable
			AssignmentOp assign_op;
			std::visit([&](const auto& variable) { assign_op.result = variable; }, va_list_var);
			assign_op.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_list_value);
			assign_op.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, va_start_addr);
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(assign_op), callExprNode.called_from()));
		}
	}

	// __builtin_va_start returns void
	return makeExprResult(nativeTypeIndex(TypeCategory::Void), SizeInBits{0}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
}

ExprResult AstToIr::generateBuiltinUnreachableIntrinsic(const CallExprNode& callExprNode) {
	// Verify no arguments (some compilers allow it, we'll be strict)
	if (callExprNode.arguments().size() != 0) {
		FLASH_LOG(Codegen, Warning, "__builtin_unreachable should not have arguments (ignoring)");
	}

	// This compiler intrinsic asserts UB on reaching the call. Preserve it as
	// a terminator so graph analyses and the backend share the same semantics.
	ir_.addInstruction(IrInstruction(IrOpcode::Unreachable, std::vector<IrOperand>{}, callExprNode.called_from()));

	FLASH_LOG(Codegen, Debug, "__builtin_unreachable encountered - marking code path as unreachable");

	// Return void (this intrinsic doesn't produce a value)
	return makeExprResult(nativeTypeIndex(TypeCategory::Void), SizeInBits{0}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
}

ExprResult AstToIr::generateBuiltinNoOpIntrinsic(const CallExprNode& callExprNode, std::string_view func_name) {
	if (!callExprNode.arguments().empty()) {
		throw InternalError(std::string("Sema must reject ") + std::string(func_name) + " with arguments");
	}

	FLASH_LOG_FORMAT(Codegen, Debug, "{} encountered - no code emitted", func_name);
	return makeExprResult(nativeTypeIndex(TypeCategory::Void), SizeInBits{0}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
}

ExprResult AstToIr::generateBuiltinAssumeIntrinsic(const CallExprNode& callExprNode) {
	if (callExprNode.arguments().size() != 1) {
		FLASH_LOG(Codegen, Error, "__builtin_assume requires exactly 1 argument (condition)");
		return makeExprResult(nativeTypeIndex(TypeCategory::Void), SizeInBits{0}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
	}

	// Evaluate the condition expression (but we don't use the result)
	// In a real implementation, we'd use this to inform the optimizer
	ASTNode condition = callExprNode.arguments()[0];
	[[maybe_unused]] auto condition_ir = visitExpressionNode(condition.as<ExpressionNode>());

	// For now, we just evaluate the expression and ignore it
	// A more sophisticated implementation could:
	// 1. Track assumptions for later optimization passes
	// 2. Use assumptions for constant folding
	// 3. Enable more aggressive optimizations in conditional branches

	FLASH_LOG(Codegen, Debug, "__builtin_assume encountered - assumption recorded (not yet used for optimization)");

	// Return void (this intrinsic doesn't produce a value)
	return makeExprResult(nativeTypeIndex(TypeCategory::Void), SizeInBits{0}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
}

ExprResult AstToIr::generateBuiltinExpectIntrinsic(const CallExprNode& callExprNode) {
	if (callExprNode.arguments().size() != 2) {
		FLASH_LOG(Codegen, Error, "__builtin_expect requires exactly 2 arguments (expr, expected_value)");
		// Return a default value matching typical usage (long type)
		return makeExprResult(nativeTypeIndex(TypeCategory::LongLong), SizeInBits{64}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
	}

	// Evaluate the first argument (the expression)
	ASTNode expr = callExprNode.arguments()[0];
	auto expr_ir = visitExpressionNode(expr.as<ExpressionNode>());

	// Evaluate the second argument (the expected value) but don't use it for now
	ASTNode expected = callExprNode.arguments()[1];
	[[maybe_unused]] auto expected_ir = visitExpressionNode(expected.as<ExpressionNode>());

	// For now, we just return the expression value unchanged
	// A more sophisticated implementation could:
	// 1. Pass branch prediction hints to the code generator
	// 2. Reorder basic blocks to favor the expected path
	// 3. Use profile-guided optimization data

	FLASH_LOG(Codegen, Debug, "__builtin_expect encountered - branch prediction hint recorded (not yet used)");

	// Return the first argument (the expression value)
	return expr_ir;
}

ExprResult AstToIr::generateBuiltinIdentityIntrinsic(const CallExprNode& callExprNode, std::string_view func_name) {
	if (callExprNode.arguments().size() != 1) {
		throw InternalError(std::string("Sema must reject ") + std::string(func_name) + " with a non-single argument count");
	}

	ASTNode arg = callExprNode.arguments()[0];
	ExprResult arg_result = visitExpressionNode(arg.as<ExpressionNode>());
	FLASH_LOG_FORMAT(Codegen, Debug, "{} encountered - returning argument unchanged", func_name);
	return arg_result;
}

ExprResult AstToIr::generateBuiltinLaunderIntrinsic(const CallExprNode& callExprNode) {
	return generateBuiltinIdentityIntrinsic(callExprNode, "__builtin_launder");
}

ExprResult AstToIr::generateGetExceptionCodeIntrinsic(const CallExprNode& callExprNode) {
	// The IR opcode produces a 32-bit exception code value.  The declared return type
	// may differ (e.g., unsigned long vs unsigned int).  Derive the expression type
	// from the function declaration so the intrinsic result matches what the caller
	// expects — same as regular function calls derive their type from the declaration.
	const auto& ret_type_spec = callExprNode.callee().declaration().type_specifier_node();
	const TypeCategory result_type = ret_type_spec.type();
	const int result_size = static_cast<int>(ret_type_spec.size_in_bits());

	TempVar result = var_counter.next();
	if (seh_in_filter_funclet_) {
		// Filter context: EXCEPTION_POINTERS* is in [rsp+8], read ExceptionCode from there
		SehExceptionIntrinsicOp op;
		op.result = result;
		ir_.addInstruction(IrInstruction(IrOpcode::SehGetExceptionCode, std::move(op), callExprNode.called_from()));
	} else if (seh_has_saved_exception_code_) {
		// __except body context: read from parent-frame slot saved during filter evaluation
		SehGetExceptionCodeBodyOp op;
		op.saved_var = seh_saved_exception_code_var_;
		op.result = result;
		ir_.addInstruction(IrInstruction(IrOpcode::SehGetExceptionCodeBody, std::move(op), callExprNode.called_from()));
	} else {
		// Fallback (e.g. filter without a saved slot): use the direct filter path
		SehExceptionIntrinsicOp op;
		op.result = result;
		ir_.addInstruction(IrInstruction(IrOpcode::SehGetExceptionCode, std::move(op), callExprNode.called_from()));
	}
	return makeExprResult(nativeTypeIndex(result_type), SizeInBits{result_size}, IrOperand{result}, PointerDepth{}, ValueStorage::ContainsData);
}

ExprResult AstToIr::generateAbnormalTerminationIntrinsic(const CallExprNode& callExprNode) {
	const auto& ret_type_spec = callExprNode.callee().declaration().type_specifier_node();
	const TypeCategory result_type = ret_type_spec.type();
	const int result_size = static_cast<int>(ret_type_spec.size_in_bits());

	TempVar result = var_counter.next();
	SehAbnormalTerminationOp op;
	op.result = result;
	ir_.addInstruction(IrInstruction(IrOpcode::SehAbnormalTermination, std::move(op), callExprNode.called_from()));
	return makeExprResult(nativeTypeIndex(result_type), SizeInBits{result_size}, IrOperand{result}, PointerDepth{}, ValueStorage::ContainsData);
}

ExprResult AstToIr::generateGetExceptionInformationIntrinsic(const CallExprNode& callExprNode) {
	const auto& ret_type_spec = callExprNode.callee().declaration().type_specifier_node();
	const TypeCategory result_type = ret_type_spec.type();
	const int result_size = static_cast<int>(ret_type_spec.size_in_bits());

	TempVar result = var_counter.next();
	SehExceptionIntrinsicOp op;
	op.result = result;
	ir_.addInstruction(IrInstruction(IrOpcode::SehGetExceptionInfo, std::move(op), callExprNode.called_from()));
	return makeExprResult(nativeTypeIndex(result_type), SizeInBits{result_size}, IrOperand{result}, PointerDepth{}, ValueStorage::ContainsData);
}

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
bool AstToIr::handleLValueAssignment(const ExprResult& lhs_operands,
									 const ExprResult& rhs_operands,
									 const Token& token) {
	// Check if LHS has a TempVar with lvalue metadata
	if (!std::holds_alternative<TempVar>(lhs_operands.value)) {
		FLASH_LOG(Codegen, Info, "handleLValueAssignment: FAIL - has_tempvar=false");
		return false;
	}

	TempVar lhs_temp = std::get<TempVar>(lhs_operands.value);
	auto lvalue_info_opt = getTempVarLValueInfo(lhs_temp);
	TempVarMetadata lhs_meta = getTempVarMetadata(lhs_temp);

	if (!lvalue_info_opt.has_value()) {
		FLASH_LOG(Codegen, Info, "handleLValueAssignment: FAIL - no lvalue metadata for temp=", lhs_temp.var_number);
		return false;
	}

	const LValueInfo& lv_info = lvalue_info_opt.value();
	TypeCategory lvalue_cat = (lhs_meta.valueCategory() != TypeCategory::Invalid) ? lhs_meta.valueCategory() : lhs_operands.category();
	TypeCategory lvalue_type = lvalue_cat;
	auto inferLValueSizeBits = [&]() {
		int inferred_size_bits = 0;
		if (lhs_operands.pointer_depth.is_pointer()) {
			// The lvalue denotes a pointer object. Its width is the full pointer
			// width, not the pointee's base category size; a base-category size
			// would narrow the store and leave the upper half unchanged.
			return POINTER_SIZE_BITS;
		}
		// Use IrType to catch both Type::Struct and Type::UserDefined, so
		// typedef-to-struct aliases also use the struct-layout path.
		if (isIrStructType(toIrType(lvalue_cat))) {
			if (const TypeInfo* type_info = tryGetTypeInfo(lhs_operands.type_index)) {
				if (type_info->hasStoredSize()) {
					inferred_size_bits = type_info->sizeInBits().value;
				}
			}
		} else {
			inferred_size_bits = get_type_size_bits(lvalue_type);
		}
		if (inferred_size_bits == 0 && lhs_meta.value_size_bits.value > 0) {
			inferred_size_bits = lhs_meta.value_size_bits.value;
		}
		if (inferred_size_bits == 0) {
			inferred_size_bits = lhs_operands.size_in_bits.value;
		}
		return inferred_size_bits;
	};

	FLASH_LOG(Codegen, Debug, "handleLValueAssignment: kind=", static_cast<int>(lv_info.kind));

	auto tryResolveExprTypeIndex = [&](const ExprResult& expr_result) -> TypeIndex {
		if (expr_result.type_index.is_valid()) {
			return expr_result.type_index;
		}

		auto resolveBaseTypeIndex = [&](const auto& self, const std::variant<StringHandle, TempVar, LocalVarId>& base) -> TypeIndex {
			if (const auto* base_name = std::get_if<StringHandle>(&base)) {
				if (auto symbol = lookupSymbol(*base_name)) {
					if (const DeclarationNode* decl = get_decl_from_symbol(*symbol);
						decl) {
						return decl->type_specifier_node().type_index();
					}
				}
				return {};
			}
			if (const auto* local_id = std::get_if<LocalVarId>(&base)) {
				if (const DeclarationNode* decl = localDeclarationFor(*local_id)) {
					return decl->type_specifier_node().type_index();
				}
				return {};
			}

			const TempVar& base_temp = std::get<TempVar>(base);
			TempVarMetadata base_meta = getTempVarMetadata(base_temp);
			if (!base_meta.lvalue_info.has_value()) {
				return {};
			}
			return self(self, base_meta.lvalue_info->base);
		};

		if (const auto* base_name = std::get_if<StringHandle>(&expr_result.value)) {
			return resolveBaseTypeIndex(resolveBaseTypeIndex, *base_name);
		}

		const auto* temp_var = std::get_if<TempVar>(&expr_result.value);
		if (!temp_var) {
			return {};
		}

		TempVarMetadata expr_meta = getTempVarMetadata(*temp_var);
		if (!expr_meta.lvalue_info.has_value()) {
			return {};
		}
		return resolveBaseTypeIndex(resolveBaseTypeIndex, expr_meta.lvalue_info->base);
	};

	auto diagnoseDeletedMetadataAssignment = [&]() {
		if (lv_info.kind != LValueInfo::Kind::ArrayElement && lv_info.kind != LValueInfo::Kind::Member && lv_info.kind != LValueInfo::Kind::Indirect && lv_info.kind != LValueInfo::Kind::ReferenceDeref) {
			return;
		}

		if (lhs_operands.category() != TypeCategory::Struct || rhs_operands.category() != TypeCategory::Struct) {
			return;
		}

		TypeIndex lhs_type_index = tryResolveExprTypeIndex(lhs_operands);
		TypeIndex rhs_type_index = tryResolveExprTypeIndex(rhs_operands);
		if (!lhs_type_index.is_valid() || !rhs_type_index.is_valid() || lhs_type_index != rhs_type_index || lhs_type_index.index() >= getTypeInfoCount()) {
			return;
		}

		if (const StructTypeInfo* struct_info = getTypeInfo(lhs_type_index).getStructInfo()) {
			diagnoseDeletedSameTypeAssignmentUsage(
				*context_, *struct_info, shouldPreferMoveAssignment(rhs_operands), token);
		}
	};

	// The metadata path can emit stores directly and skip the regular assignment logic,
	// so preserve deleted special-member diagnostics here for handled lvalue forms.
	diagnoseDeletedMetadataAssignment();

	auto applyArrayDecayForPointerStore = [&](TypedValue& value_tv) {
		if (!lhs_operands.pointer_depth.is_pointer()) {
			return;
		}
		const auto* rhs_name = std::get_if<StringHandle>(&rhs_operands.value);
		if (!rhs_name) {
			return;
		}
		auto symbol = lookupSymbol(*rhs_name);
		const DeclarationNode* rhs_decl = symbol ? get_decl_from_symbol(*symbol) : nullptr;
		if (!rhs_decl) {
			return;
		}
		const TypeSpecifierNode& rhs_type = rhs_decl->type_specifier_node();
		if (!rhs_decl->is_array_object() && !rhs_type.is_array()) {
			// C++20 [dcl.ptr]/1: a pointer-to-array entity such as
			// T (*p)[N] records its bounds as pointee dimensions but is a
			// scalar pointer object; its value already designates storage,
			// so no array-to-pointer decay applies.
			return;
		}
		value_tv.pointer_depth = PointerDepth{1};
		value_tv.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
	};

	// Route to appropriate store instruction based on LValueInfo::Kind
	switch (lv_info.kind) {
	case LValueInfo::Kind::ArrayElement: {
		// Array element assignment: arr[i] = value
		FLASH_LOG(Codegen, Debug, "  -> ArrayStore (handled via metadata)");

		// Check if we have the index stored in metadata
		if (!lv_info.array_index.has_value()) {
			FLASH_LOG(Codegen, Info, "     ArrayElement: No index in metadata, falling back");
			return false;
		}

		FLASH_LOG(Codegen, Info, "     ArrayElement: Has index in metadata, proceeding with unified handler");

		// Build TypedValue for index from metadata
		IrValue index_value = lv_info.array_index.value();
		TypedValue index_tv;
		index_tv.value = index_value;
		index_tv.setType(TypeCategory::Int); // Index type (typically int)
		index_tv.ir_type = IrType::Integer;
		index_tv.size_in_bits = SizeInBits{32}; // Standard index size

		// Build TypedValue for value with LHS type/size but RHS value
		// This is important: the size must match the array element type
		TypedValue value_tv;
		value_tv.setType(lhs_operands.category());
		value_tv.ir_type = lhs_operands.effectiveIrType();
		value_tv.size_in_bits = lhs_operands.size_in_bits;
		value_tv.value = toIrValue(rhs_operands.value);
		applyArrayDecayForPointerStore(value_tv);

		// Emit the store using helper
		emitArrayStore(
			lhs_operands.category(), // element_type
			lhs_operands.size_in_bits.value, // element_size_bits
			lv_info.base, // array
			index_tv, // index
			value_tv, // value (with LHS type/size, RHS value)
			lv_info.offset, // member_offset
			lv_info.base_holds_address, // base_holds_address
			token);
		return true;
	}

	case LValueInfo::Kind::Member: {
		// Member assignment: obj.member = value
		FLASH_LOG(Codegen, Debug, "  -> MemberStore (handled via metadata)");

		// Check if we have member_name stored in metadata
		if (!lv_info.member_name.has_value()) {
			FLASH_LOG(Codegen, Debug, "     No member_name in metadata, falling back");
			return false;
		}

		// Safety check: validate size is reasonable (not 0 or negative)
		int lhs_size = lhs_operands.size_in_bits.value;
		if (lhs_size <= 0 || lhs_size > 1024) {
			FLASH_LOG(Codegen, Debug, "     Invalid size in metadata (", lhs_size, "), falling back");
			return false;
		}

		// Build TypedValue with LHS type/size but RHS value
		// This is important: the size must match the member being stored to, not the RHS.
		// A narrower arithmetic RHS must first be materialized at the member's width;
		// otherwise the backend loads a 16/32-bit spill slot as a 64-bit value and
		// the upper bits come from uninitialized stack memory.
		ExprResult stored_rhs = rhs_operands;
		if (rhs_operands.size_in_bits.value != lhs_size && isArithmeticType(rhs_operands.category()) &&
			isArithmeticType(lhs_operands.category())) {
			stored_rhs = generateTypeConversion(rhs_operands, rhs_operands.category(), lhs_operands.category(), token);
		}
		TypedValue value_tv;
		value_tv.setType(lhs_operands.category());
		value_tv.ir_type = lhs_operands.effectiveIrType();
		value_tv.size_in_bits = SizeInBits{static_cast<int>(lhs_size)};
		value_tv.value = toIrValue(stored_rhs.value);
		applyArrayDecayForPointerStore(value_tv);

		// Emit the store using helper
		emitMemberStore(
			value_tv, // value (with LHS type/size, RHS value)
			lv_info.base, // object
			lv_info.member_name.value(), // member_name
			lv_info.offset, // offset
			CVReferenceQualifier::None,
			lv_info.is_pointer_to_member, // is_pointer_to_member
			token,
			lv_info.bitfield_width, // bitfield_width
			lv_info.bitfield_bit_offset // bitfield_bit_offset
		);
		return true;
	}

	case LValueInfo::Kind::Indirect:
	case LValueInfo::Kind::ReferenceDeref: {
		// Dereference assignment: *ptr = value, or reference variable lvalue = value
		// This case works because we have all needed info in LValueInfo
		FLASH_LOG(Codegen, Debug, "  -> DereferenceStore (handled via metadata)");
		TypeCategory pointee_type = lvalue_type;
		int pointee_size_bits = inferLValueSizeBits();
		TypedValue value_tv;
		value_tv.setType(pointee_type);
		value_tv.ir_type = toIrType(pointee_type);
		value_tv.size_in_bits = SizeInBits{static_cast<int>(pointee_size_bits)};
		const int pointee_pointer_depth = lhs_operands.pointer_depth.value > 0
			? lhs_operands.pointer_depth.value - 1
			: 0;
		ExprResult materialized_rhs =
			materializeAddressResultForValueContext(
				rhs_operands,
				lhs_operands.type_index,
				pointee_type,
				SizeInBits{static_cast<int>(pointee_size_bits)},
				PointerDepth{pointee_pointer_depth},
				ReferenceQualifier::None,
				token);
		value_tv.value = toIrValue(materialized_rhs.value);
		applyArrayDecayForPointerStore(value_tv);

		// Emit the store using helper
		emitDereferenceStore(
			value_tv,
			pointee_type,
			pointee_size_bits,
			lv_info.base, // pointer
			token);
		return true;
	}

	case LValueInfo::Kind::Direct:
	case LValueInfo::Kind::Temporary:
		// Direct variable assignment - handled by regular assignment logic
		FLASH_LOG(Codegen, Debug, "  -> Regular assignment (Direct/Temporary)");
		return false;

	default:
		return false;
	}

	return false;
}

// Handle compound assignment to lvalues (e.g., v.x += 5, arr[i] += 5)
// Supports Member kind (struct member access), Indirect kind (dereferenced pointers - already supported), and ArrayElement kind (array subscripts - added in this function)
// This is similar to handleLValueAssignment but also performs the arithmetic operation
bool AstToIr::handleLValueCompoundAssignment(const ExprResult& lhs_operands,
											 const ExprResult& rhs_operands,
											 const Token& token,
											 std::string_view op,
											 const ExpressionNode& expression_node) {
	// Check if LHS has a TempVar with lvalue metadata
	if (!std::holds_alternative<TempVar>(lhs_operands.value)) {
		FLASH_LOG(Codegen, Info, "handleLValueCompoundAssignment: FAIL - has_tempvar=false");
		return false;
	}

	TempVar lhs_temp = std::get<TempVar>(lhs_operands.value);
	FLASH_LOG_FORMAT(Codegen, Debug, "handleLValueCompoundAssignment: Checking TempVar {} for metadata", lhs_temp.var_number);
	auto lvalue_info_opt = getTempVarLValueInfo(lhs_temp);
	TempVarMetadata lhs_meta = getTempVarMetadata(lhs_temp);

	if (!lvalue_info_opt.has_value()) {
		FLASH_LOG_FORMAT(Codegen, Debug, "handleLValueCompoundAssignment: FAIL - no lvalue metadata for TempVar {}", lhs_temp.var_number);
		return false;
	}

	const LValueInfo& lv_info = lvalue_info_opt.value();
	TypeCategory lvalue_cat = (lhs_meta.valueCategory() != TypeCategory::Invalid) ? lhs_meta.valueCategory() : lhs_operands.category();
	TypeCategory lvalue_type = lvalue_cat;
	auto inferLValueSizeBits = [&]() {
		int inferred_size_bits = 0;
		if (lhs_operands.pointer_depth.is_pointer()) {
			// The lvalue denotes a pointer object. Its width is the full pointer
			// width, not the pointee's base category size; a base-category size
			// would narrow the store and leave the upper half unchanged.
			return POINTER_SIZE_BITS;
		}
		// Use IrType to catch both Type::Struct and Type::UserDefined, so
		// typedef-to-struct aliases also use the struct-layout path.
		if (isIrStructType(toIrType(lvalue_cat))) {
			if (const TypeInfo* type_info = tryGetTypeInfo(lhs_operands.type_index)) {
				if (type_info->hasStoredSize()) {
					inferred_size_bits = type_info->sizeInBits().value;
				}
			}
		} else {
			inferred_size_bits = get_type_size_bits(lvalue_type);
		}
		if (inferred_size_bits == 0 && lhs_meta.value_size_bits.value > 0) {
			inferred_size_bits = lhs_meta.value_size_bits.value;
		}
		if (inferred_size_bits == 0) {
			inferred_size_bits = lhs_operands.size_in_bits.value;
		}
		return inferred_size_bits;
	};
	int lvalue_size_bits = inferLValueSizeBits();

	FLASH_LOG(Codegen, Debug, "handleLValueCompoundAssignment: kind=", static_cast<int>(lv_info.kind), " op=", op);

	// For compound assignments, we need to:
	// 1. The lhs_temp already contains the ADDRESS (from LValueAddress context)
	// 2. We need to LOAD the current value from that address
	// 3. Perform the operation with RHS
	// 4. Store the result back to the address

	// First, load the current value from the lvalue
	// The lhs_temp should contain the address, but we need to generate a Load instruction
	// to get the current value into a temp var
	TempVar current_value_temp = var_counter.next();

	// Map compound assignment operator to the corresponding IR opcode (defined once, used by all branches)
	const auto base_opcode = compoundOpToBaseOpcode(op);
	if (!base_opcode.has_value()) {
		FLASH_LOG(Codegen, Debug, "     Unsupported compound assignment operator: ", op);
		return false;
	}
	// Boundary 4: the operation common type is a semantic fact. It is read,
	// never re-derived here.
	const std::optional<SemanticBinaryOperationFacts> published_facts =
		sema_.getPublishedBinaryOperationFacts(expression_node);
	auto operationCommonType = [&]() -> TypeCategory {
		if (published_facts.has_value() && published_facts->operand_common_type) {
			return sema_.typeContext().get(published_facts->operand_common_type).category();
		}
		throw InternalError(std::string(StringBuilder()
			.append("sema did not publish the lvalue compound assignment operand type for "sv)
			.append(op)
			.commit()));
	};
	if (op == "%=") {
		if (is_floating_point_type(operationCommonType()))
			throwFloatingPointModuloDiagnostic(*context_, token, true);
	}
	if (op == "<<=" || op == ">>=") {
		const bool lhs_is_builtin_shift_operand =
			is_standard_arithmetic_type(lhs_operands.category()) ||
			lhs_operands.category() == TypeCategory::Enum;
		const bool rhs_is_builtin_shift_operand =
			is_standard_arithmetic_type(rhs_operands.category()) ||
			rhs_operands.category() == TypeCategory::Enum;
		if (lhs_is_builtin_shift_operand &&
			rhs_is_builtin_shift_operand &&
			(is_floating_point_type(lhs_operands.category()) ||
			 is_floating_point_type(rhs_operands.category()))) {
			throwFloatingPointShiftDiagnostic(*context_, token, op);
		}
	}
	if (isBitwiseCompoundAssignment(op)) {
		if (is_floating_point_type(operationCommonType()) &&
			is_standard_arithmetic_type(lhs_operands.category()) &&
			is_standard_arithmetic_type(rhs_operands.category())) {
			throwFloatingPointBitwiseCompoundDiagnostic(*context_, token);
		}
	}
	IrOpcode operation_opcode = *base_opcode;

	// Generate a Load instruction based on the lvalue kind
	// Support both Member kind and Indirect kind (for dereferenced pointers like &y in lambda captures)
	if (lv_info.kind == LValueInfo::Kind::Indirect || lv_info.kind == LValueInfo::Kind::ReferenceDeref) {
		// For Indirect kind (dereferenced pointer), the base can be a TempVar or named variable.
		// Generate a Dereference instruction to load the current value
		DereferenceOp deref_op;
		deref_op.result = current_value_temp;
		deref_op.pointer.setType(lvalue_type);
		deref_op.pointer.type_index = nativeTypeIndex(lvalue_type);
		deref_op.pointer.size_in_bits = SizeInBits{64}; // pointer size
		deref_op.pointer.pointer_depth = PointerDepth{1};

		// Extract the pointer storage identity without converting local identity back to spelling.
		std::variant<TempVar, StringHandle, LocalVarId> base_value;
		if (const auto* temp_var = std::get_if<TempVar>(&lv_info.base)) {
			deref_op.pointer.value = *temp_var;
			base_value = *temp_var;
		} else if (const auto* string = std::get_if<StringHandle>(&lv_info.base)) {
			deref_op.pointer.value = *string;
			base_value = *string;
		} else if (const auto* local_id = std::get_if<LocalVarId>(&lv_info.base)) {
			deref_op.pointer.value = *local_id;
			base_value = *local_id;
		} else {
			FLASH_LOG(Codegen, Debug, "     Indirect kind requires a variable or TempVar base");
			return false;
		}

		ir_.addInstruction(IrInstruction(IrOpcode::Dereference, std::move(deref_op), token));

		// Now perform the operation (e.g., Add for +=, Subtract for -=, etc.)
		TempVar result_temp = var_counter.next();

		// Create the binary operation
		BinaryOp bin_op;
		bin_op.lhs.setType(lvalue_type);
		bin_op.lhs.ir_type = toIrType(lvalue_type);
		bin_op.lhs.size_in_bits = SizeInBits{static_cast<int>(lvalue_size_bits)};
		bin_op.lhs.value = current_value_temp;
		bin_op.rhs = toTypedValue(rhs_operands);
		bin_op.result = result_temp;

		ir_.addInstruction(IrInstruction(operation_opcode, std::move(bin_op), token));

		// Store result back through the pointer using DereferenceStore
		TypedValue result_tv;
		result_tv.setType(lvalue_type);
		result_tv.ir_type = toIrType(lvalue_type);
		result_tv.size_in_bits = SizeInBits{static_cast<int>(lvalue_size_bits)};
		result_tv.value = result_temp;

		// Store through the same identity used to load the pointer value.
		if (std::holds_alternative<TempVar>(base_value)) {
			emitDereferenceStore(
				result_tv,
				lvalue_type,
				lvalue_size_bits,
				std::get<TempVar>(base_value),
				token);
		} else {
			DereferenceStoreOp store_op;
			store_op.pointer.setType(lvalue_type);
			store_op.pointer.type_index = nativeTypeIndex(lvalue_type);
			store_op.pointer.size_in_bits = SizeInBits{64};
			store_op.pointer.pointer_depth = PointerDepth{1};
			if (const auto* string = std::get_if<StringHandle>(&base_value)) {
				store_op.pointer.value = *string;
			} else {
				store_op.pointer.value = std::get<LocalVarId>(base_value);
			}
			store_op.value = result_tv;
			ir_.addInstruction(IrInstruction(IrOpcode::DereferenceStore, std::move(store_op), token));
		}

		return true;
	}

	// Handle ArrayElement kind for compound assignments (e.g., arr[i] += 5)
	if (lv_info.kind == LValueInfo::Kind::ArrayElement) {
		// Check if we have the index stored in metadata
		if (!lv_info.array_index.has_value()) {
			FLASH_LOG(Codegen, Debug, "     ArrayElement: No index in metadata for compound assignment");
			return false;
		}

		FLASH_LOG(Codegen, Debug, "     ArrayElement compound assignment: proceeding with unified handler");

		// Build TypedValue for index from metadata
		IrValue index_value = lv_info.array_index.value();
		TypedValue index_tv;
		index_tv.value = index_value;
		index_tv.setType(TypeCategory::Int); // Index type (typically int)
		index_tv.ir_type = IrType::Integer;
		index_tv.size_in_bits = SizeInBits{32}; // Standard index size

		// Create ArrayAccessOp to load current value
		ArrayAccessOp load_op;
		load_op.result = current_value_temp;
		load_op.element_type_index = lhs_operands.type_index;
		load_op.element_size_in_bits = lhs_operands.size_in_bits.value;
		load_op.array = lv_info.base;
		load_op.index = index_tv;
		load_op.member_offset = lv_info.offset;
		load_op.base_holds_address = lv_info.base_holds_address;

		ir_.addInstruction(IrInstruction(IrOpcode::ArrayAccess, std::move(load_op), token));

		// Now perform the operation (e.g., Add for +=, Subtract for -=, etc.)
		TempVar result_temp = var_counter.next();

		// Create the binary operation
		BinaryOp bin_op;
		bin_op.lhs.setType(lhs_operands.category());
		bin_op.lhs.ir_type = lhs_operands.effectiveIrType();
		bin_op.lhs.size_in_bits = lhs_operands.size_in_bits;
		bin_op.lhs.value = current_value_temp;
		bin_op.rhs = toTypedValue(rhs_operands);
		bin_op.result = result_temp;

		ir_.addInstruction(IrInstruction(operation_opcode, std::move(bin_op), token));

		// Finally, store the result back to the array element
		TypedValue result_tv;
		result_tv.setType(lhs_operands.category());
		result_tv.ir_type = lhs_operands.effectiveIrType();
		result_tv.size_in_bits = lhs_operands.size_in_bits;
		result_tv.value = result_temp;

		// Emit the store using helper
		emitArrayStore(
			lhs_operands.category(), // element_type
			lhs_operands.size_in_bits.value, // element_size_bits
			lv_info.base, // array
			index_tv, // index
			result_tv, // value (result of operation)
			lv_info.offset, // member_offset
			lv_info.base_holds_address, // base_holds_address
			token);

		return true;
	}

	// Handle Global kind for compound assignments (e.g., g_score += 20)
	if (lv_info.kind == LValueInfo::Kind::Global) {
		if (!std::holds_alternative<StringHandle>(lv_info.base)) {
			FLASH_LOG(Codegen, Debug, "     Global compound assignment: base is not a StringHandle");
			return false;
		}
		StringHandle global_name = std::get<StringHandle>(lv_info.base);
		FLASH_LOG(Codegen, Debug, "     Global compound assignment op=", op);

		// lhs_temp already holds the loaded value (from GlobalLoad in LHS evaluation)
		TempVar result_temp = var_counter.next();
		BinaryOp bin_op;
		bin_op.lhs.setType(lhs_operands.category());
		bin_op.lhs.ir_type = lhs_operands.effectiveIrType();
		bin_op.lhs.size_in_bits = lhs_operands.size_in_bits;
		bin_op.lhs.value = lhs_temp;
		bin_op.rhs = toTypedValue(rhs_operands);
		bin_op.result = result_temp;
		ir_.addInstruction(IrInstruction(operation_opcode, std::move(bin_op), token));

		// Store result back to global
		std::vector<IrOperand> store_operands;
		store_operands.emplace_back(global_name);
		store_operands.emplace_back(result_temp);
		ir_.addInstruction(IrOpcode::GlobalStore, std::move(store_operands), token);

		return true;
	}

	if (lv_info.kind != LValueInfo::Kind::Member) {
		FLASH_LOG(Codegen, Debug, "     Compound assignment only supports Member, Indirect, ArrayElement, or Global kind, got: ", static_cast<int>(lv_info.kind));
		return false;
	}

	// For member access, generate MemberAccess (Load) instruction
	if (!lv_info.member_name.has_value()) {
		FLASH_LOG(Codegen, Debug, "     No member_name in metadata for compound assignment");
		return false;
	}

	// Lookup member info to get is_reference flags
	bool member_is_reference = false;
	bool member_is_rvalue_reference = false;

	// Try to get struct type info from the base object
	if (std::holds_alternative<StringHandle>(lv_info.base)) {
		StringHandle base_name_handle = std::get<StringHandle>(lv_info.base);
		std::string_view base_name = StringTable::getStringView(base_name_handle);

		// Look up the base object in symbol table
		std::optional<ASTNode> symbol = lookupSymbol(base_name);

		if (symbol.has_value()) {
			const DeclarationNode* decl = get_decl_from_symbol(*symbol);
			if (decl) {
				const TypeSpecifierNode& type_node = decl->type_specifier_node();
				if (is_struct_type(type_node.category())) {
					TypeIndex type_index = type_node.type_index();
					if (type_index.is_valid()) {
						auto result = FlashCpp::gLazyMemberResolver.resolve(type_index, lv_info.member_name.value());
						if (result) {
							member_is_reference = result.member->is_reference();
							member_is_rvalue_reference = result.member->is_rvalue_reference();
						}
					}
				}
			}
		}
	}
	// Note: For TempVar base, we don't have easy access to type info, so we default to false
	// This is acceptable since most compound assignments don't involve reference members

	MemberLoadOp load_op;
	load_op.result.value = current_value_temp;
	load_op.result.setType(lhs_operands.category());
	load_op.result.ir_type = lhs_operands.effectiveIrType();
	load_op.result.size_in_bits = lhs_operands.size_in_bits;
	load_op.object = lv_info.base;
	load_op.member_name = lv_info.member_name.value();
	load_op.offset = lv_info.offset;
	load_op.ref_qualifier = ((member_is_rvalue_reference) ? CVReferenceQualifier::RValueReference : ((member_is_reference) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None));
	load_op.struct_type_info = nullptr;
	load_op.is_pointer_to_member = lv_info.is_pointer_to_member;
	load_op.bitfield_width = lv_info.bitfield_width;
	load_op.bitfield_bit_offset = lv_info.bitfield_bit_offset;

	ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(load_op), token));

	// Now perform the operation (e.g., Add for +=, Subtract for -=, etc.)
	TempVar result_temp = var_counter.next();

	// Create the binary operation (size_in_bits is already SizeInBits — direct assignment)
	BinaryOp bin_op;
	bin_op.lhs.setType(lhs_operands.category());
	bin_op.lhs.ir_type = lhs_operands.effectiveIrType();
	bin_op.lhs.size_in_bits = lhs_operands.size_in_bits;
	bin_op.lhs.value = current_value_temp;
	bin_op.rhs = toTypedValue(rhs_operands);
	bin_op.result = result_temp;

	ir_.addInstruction(IrInstruction(operation_opcode, std::move(bin_op), token));

	// Finally, store the result back to the lvalue
	TypedValue result_tv;
	result_tv.setType(lhs_operands.category());
	result_tv.ir_type = lhs_operands.effectiveIrType();
	result_tv.size_in_bits = lhs_operands.size_in_bits;
	result_tv.value = result_temp;
	CVReferenceQualifier member_ref_qualifier = member_is_rvalue_reference
													? CVReferenceQualifier::RValueReference
													: (member_is_reference ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None);

	emitMemberStore(
		result_tv,
		lv_info.base,
		lv_info.member_name.value(),
		lv_info.offset,
		member_ref_qualifier,
		lv_info.is_pointer_to_member, // is_pointer_to_member
		token,
		lv_info.bitfield_width,
		lv_info.bitfield_bit_offset);

	return true;
}
