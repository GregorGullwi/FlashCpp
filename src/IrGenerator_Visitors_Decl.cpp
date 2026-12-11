#include "Parser.h"
#include "IRControlFlow.h"
#include "IrGenerator.h"
#include "SemanticAnalysis.h"
#include "BuiltinListInitNarrowing.h"
#include <bit>
#include "CanonicalShapeTelemetry.h"

namespace {

const ConstructorDeclarationNode* selectImplicitSameTypeConstructor(SemanticAnalysis& sema, const StructTypeInfo& struct_info,
	bool is_move, CVQualifier copy_source_cv, const Token& token) {
	SemanticConstructorSelectionDetails selection_details;
	return sema.selectSameTypeConstructorForClass(struct_info, is_move ? ValueCategory::XValue : ValueCategory::LValue,
		is_move ? CVQualifier::None : copy_source_cv, token, selection_details);
}

[[noreturn]] void throwNarrowingBuiltinBraceInitCompileError(
	CompileContext& context,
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
	const std::string message = std::string(StringBuilder()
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
		SourceLocation(),
		message,
		{});
}

[[noreturn]] void reportMismatchedSemaResolvedConstructorInExpr(StringHandle struct_name, std::string_view init_kind) {
	throw InternalError(std::string(StringBuilder()
		.append("Sema-normalized ")
		.append(init_kind)
		.append(" resolved the wrong constructor target for '")
		.append(StringTable::getStringView(struct_name))
		.append("'")
		.commit()));
}

bool typeSpecStillNeedsTemplateMaterialization(const TypeSpecifierNode& type_spec) {
	if (isPlaceholderAutoType(type_spec.type())) {
		return true;
	}
	if (type_spec.type_index().is_valid() &&
		typeIndexContainsDependentPlaceholder(type_spec.type_index(), AstToIr::kMaxPlaceholderRecursionDepth)) {
		return true;
	}
	return false;
}

[[noreturn]] void reportUnresolvedFunctionTypeForCodegen(
	std::string_view function_name,
	std::string_view type_role,
	const TypeSpecifierNode& type_spec,
	std::string_view reason) {
	throw InternalError(std::string(StringBuilder()
		.append("Function '")
		.append(function_name)
		.append("' reached IR generation with unresolved ")
		.append(type_role)
		.append(" type (category=")
		.append(static_cast<int64_t>(type_spec.type()))
		.append(", type_index=")
		.append(static_cast<uint64_t>(type_spec.type_index().index()))
		.append("): ")
		.append(reason)
		.commit()));
}

void requireFunctionTypeReadyForCodegen(
	std::string_view function_name,
	std::string_view type_role,
	const TypeSpecifierNode& type_spec,
	int resolved_size_bits) {

	if (isPlaceholderAutoType(type_spec.type())) {
		reportUnresolvedFunctionTypeForCodegen(function_name, type_role, type_spec, "placeholder return/parameter type was not resolved by parser/sema");
	}

	if (resolved_size_bits <= 0) {
		const bool size_required =
			type_spec.type() != TypeCategory::Void &&
			type_spec.runtime_pointer_depth() == 0 &&
			!type_spec.is_reference() &&
			!type_spec.is_function_pointer() &&
			!type_spec.has_function_signature();
		if (size_required &&
			!type_spec.type_index().is_valid()) {
			reportUnresolvedFunctionTypeForCodegen(function_name, type_role, type_spec, "type did not resolve to a concrete runtime size");
		}
	}
}

bool functionSignatureStillNeedsTemplateMaterialization(const FunctionDeclarationNode& func_decl) {
	if (typeSpecStillNeedsTemplateMaterialization(func_decl.decl_node().type_specifier_node())) {
		return true;
	}
	for (const auto& param : func_decl.parameter_nodes()) {
		if (param.is<DeclarationNode>() &&
			typeSpecStillNeedsTemplateMaterialization(param.as<DeclarationNode>().type_specifier_node())) {
			return true;
		}
	}
	return false;
}

bool typeSpecHasRuntimeLoweringShape(const TypeSpecifierNode& type_spec) {
	if (isPlaceholderAutoType(type_spec.type())) {
		return false;
	}
	if (type_spec.runtime_pointer_depth() > 0 ||
		type_spec.is_reference() ||
		type_spec.is_rvalue_reference() ||
		type_spec.is_function_pointer() ||
		type_spec.has_function_signature()) {
		return true;
	}
	return getTypeSpecSizeBits(type_spec) > 0;
}

bool functionSignatureCanLowerForCodegen(const FunctionDeclarationNode& func_decl) {
	if (!typeSpecHasRuntimeLoweringShape(func_decl.decl_node().type_specifier_node())) {
		return false;
	}
	for (const auto& param : func_decl.parameter_nodes()) {
		if (!param.is<DeclarationNode>()) {
			return false;
		}
		if (!typeSpecHasRuntimeLoweringShape(param.as<DeclarationNode>().type_specifier_node())) {
			return false;
		}
	}
	return true;
}

} // namespace

void AstToIr::emitUnionObjectRepresentationCopy(
	const StructTypeInfo& struct_info,
	StringHandle source_object,
	StringHandle destination_object,
	const Token& token) {
	if (!struct_info.is_union) {
		throw InternalError("Union object representation copy requires union metadata");
	}
	const int size_in_bits = struct_info.sizeInBits().value;
	if (size_in_bits < 0) {
		throw InternalError("Union object representation copy has a negative size");
	}
	const size_t object_size = (static_cast<size_t>(size_in_bits) + 7) / 8;
	const StringHandle member_name = struct_info.members.empty() ? struct_info.name : struct_info.members.front().getName();
	size_t copied_bytes = 0;
	while (copied_bytes < object_size) {
		const size_t remaining_bytes = object_size - copied_bytes;
		const size_t chunk_bytes = remaining_bytes >= 8 ? 8 : remaining_bytes >= 4 ? 4 : remaining_bytes >= 2 ? 2 : 1;
		const TypeCategory chunk_type = chunk_bytes == 8 ? TypeCategory::UnsignedLongLong
			: chunk_bytes == 4 ? TypeCategory::UnsignedInt
			: chunk_bytes == 2 ? TypeCategory::UnsignedShort
			: TypeCategory::UnsignedChar;
		const TypeIndex chunk_type_index = nativeTypeIndex(chunk_type);
		const SizeInBits chunk_size{static_cast<int>(chunk_bytes * 8)};

		TempVar member_value = var_counter.next();
		MemberLoadOp member_load;
		member_load.result.value = member_value;
		member_load.result.type_index = chunk_type_index;
		member_load.result.setType(chunk_type);
		member_load.result.size_in_bits = chunk_size;
		member_load.object = source_object;
		member_load.member_name = member_name;
		member_load.offset = static_cast<int>(copied_bytes);
		member_load.struct_type_info = nullptr;
		ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(member_load), token));

		MemberStoreOp member_store;
		member_store.value.type_index = chunk_type_index;
		member_store.value.setType(chunk_type);
		member_store.value.size_in_bits = chunk_size;
		member_store.value.value = member_value;
		member_store.object = destination_object;
		member_store.member_name = member_name;
		member_store.offset = static_cast<int>(copied_bytes);
		member_store.struct_type_info = nullptr;
		ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(member_store), token));
		copied_bytes += chunk_bytes;
	}
}

void AstToIr::visitFunctionDeclarationNode(const FunctionDeclarationNode& node) {
	if (node.is_template_pattern()) {
		return;
	}
	if (!node.is_materialized()) {
		if (!node.is_implicit()) {
			return;
		}
	} else if (!node.is_implicit() &&
		node.ownership_phase() != AstOwnershipPhase::SemaNormalized) {
		throw InternalError("IR function root entered code generation before semantic normalization");
	}
	const FunctionDeclarationNode* saved_current_function_node = current_function_node_;
	current_function_node_ = &node;
	struct CurrentFunctionNodeGuard {
		const FunctionDeclarationNode*& current;
		const FunctionDeclarationNode* saved;
		~CurrentFunctionNodeGuard() { current = saved; }
	} current_function_node_guard{current_function_node_, saved_current_function_node};

	// C++20 [basic.def.odr]: an unused inline definition need not be emitted.
	// Defer free inline/__inline bodies (e.g. UCRT wmemchr) until a call marks
	// them needed, so unreferenced header helpers do not pull target intrinsics
	// into the object file.
	const void* node_key = static_cast<const void*>(&node);
	const bool is_free_inline =
		node.is_inline() &&
		!node.is_member_function() &&
		!node.is_hidden_friend() &&
		node.decl_node().identifier_token().value() != "main";
	if (is_free_inline && needed_inline_function_nodes_.count(node_key) == 0) {
		deferred_inline_function_nodes_.emplace(node_key, ASTNode(&node));
		FLASH_LOG(Codegen, Debug,
				  "Deferring unreferenced inline function: ",
				  node.decl_node().identifier_token().value());
		return;
	}

	// Phase 15: track whether sema normalized this function body.
	sema_normalized_current_function_ = false;
	if (node.is_materialized()) {
		sema_normalized_current_function_ = sema_.hasNormalizedBody(
			static_cast<const void*>(&(*node.get_definition())));
	}

	struct NamespaceStackGuard {
		std::vector<std::string>& target;
		std::vector<std::string> saved;
		explicit NamespaceStackGuard(std::vector<std::string>& stack)
			: target(stack), saved(stack) {}
		~NamespaceStackGuard() { target = std::move(saved); }
	} namespace_guard{current_namespace_stack_};

	// Deferred or synthesized function generation can lose namespace stack context.
	// Recover it from the declaration registry so unqualified lookup remains standard-compliant.
	if (current_namespace_stack_.empty() && global_symbol_table_) {
		if (auto ns_handle = global_symbol_table_->find_namespace_of_function(node); ns_handle.has_value() && !ns_handle->isGlobal()) {
			std::vector<NamespaceHandle> namespace_path;
			NamespaceHandle current = *ns_handle;
			while (current.isValid() && !current.isGlobal()) {
				namespace_path.push_back(current);
				current = gNamespaceRegistry.getParent(current);
			}
			for (auto it = namespace_path.rbegin(); it != namespace_path.rend(); ++it) {
				current_namespace_stack_.emplace_back(gNamespaceRegistry.getName(*it));
			}
		}
	}

	// Reset the temporary variable counter for each new function
	// For non-static member functions, reserve TempVar(1) for the implicit 'this' parameter
	// Static member functions have no 'this' pointer
	var_counter = (node.is_member_function() && !node.is_static()) ? TempVar(2) : TempVar();

	// Clear global TempVar metadata to prevent stale data from bleeding into this function
	GlobalTempVarMetadataStorage::instance().clear();
	ScopedLocalVarIdReset local_var_id_reset{*this};

	// Set current function name for static local variable mangling
	const DeclarationNode& func_decl = node.decl_node();
	const std::string_view func_name_view = func_decl.identifier_token().value();
	const OverloadableOperator function_operator_kind = overloadableOperatorFromFunctionName(func_name_view);
	current_function_name_ = StringTable::getOrInternStringHandle(func_name_view);
	current_function_mangled_name_ = StringHandle(); // will be set after mangled name is computed

	// Set current function return type and size for type checking in return statements
	const TypeSpecifierNode& ret_type_spec = func_decl.type_specifier_node();
	current_function_return_value_mode_ = ReturnValueMode::None;
	if (ret_type_spec.runtime_pointer_depth() > 0) {
		current_function_return_value_mode_ |= ReturnValueMode::Pointer;
	}
	if (ret_type_spec.is_reference()) {
		current_function_return_value_mode_ |= ReturnValueMode::Reference;
	}
	if (ret_type_spec.is_function_pointer() || ret_type_spec.has_function_signature()) {
		current_function_return_value_mode_ |= ReturnValueMode::FunctionPointer;
	}

	// Set or clear current_struct_name_ based on whether this declaration is owned by a struct.
	// This is critical for member variable and static member lookup in generateIdentifierIr.
	// Some instantiated member functions reach codegen with parent_struct_name set even when
	// is_member_function() is false, so parent_struct_name() is the reliable ownership signal.
	if (std::string_view parent_name = node.parent_struct_name(); !parent_name.empty()) {
		// Use the parent_struct_name directly (simple name like "Test") rather than
		// looking up the TypeInfo's name (which may be namespace-qualified like "ns::Test").
		// The namespace will be added during mangling from current_namespace_stack_.
		StringHandle parent_handle = StringTable::getOrInternStringHandle(parent_name);
		// If parent_struct_name is a template pattern but we have a valid struct context
		// from visitStructDeclarationNode, keep the instantiated struct context.
		if (!gTemplateRegistry.isPatternStructName(parent_handle)) {
			// For out-of-line definitions of nested classes inside a template, the
			// parent_struct_name may be a qualified pattern name like "Outer::Inner"
			// where "Outer" is a class template.  In that case we reconstruct the
			// instantiated qualified name (e.g. "Outer$hash::Inner") from the
			// currently-active struct context so the function definition is emitted
			// under the correct instantiated owner.
			bool resolved_to_instantiation = false;
			size_t scope_pos = parent_name.find("::");
			if (scope_pos != std::string_view::npos && current_struct_name_.isValid()) {
				std::string_view outer_component = parent_name.substr(0, scope_pos);
				StringHandle outer_handle = StringTable::getOrInternStringHandle(outer_component);
				if (gTemplateRegistry.isClassTemplate(outer_handle) ||
					gTemplateRegistry.isPatternStructName(outer_handle)) {
					std::string_view current_sv = StringTable::getStringView(current_struct_name_);
					// extractBaseTemplateName returns the part before the first '$'
					std::string_view current_base = extractBaseTemplateName(current_sv);
					if (current_base == outer_component) {
						// Build "Outer$hash::Inner" from current "Outer$hash" + rest of parent_name
						StringHandle inst_name = StringTable::getOrInternStringHandle(
							StringBuilder().append(current_sv).append("::").append(parent_name.substr(scope_pos + 2)));
						current_struct_name_ = inst_name;
						resolved_to_instantiation = true;
					}
				}
			}
			if (!resolved_to_instantiation) {
				current_struct_name_ = parent_handle;
			}
		}
	} else {
		// Clear current_struct_name_ for free functions (no parent struct association).
		// Previously this only cleared when current_struct_name_ was already invalid,
		// which caused free functions (like distance_like) to retain a stale struct
		// context from a previously-visited member function.
		// Some instantiated static member functions still lose their parent_struct_name()
		// flag by the time they reach codegen. Preserve the enclosing struct context only
		// for those static-member cases; free functions must still clear stale struct state.
		if (!node.is_static() || !current_struct_name_.isValid()) {
			current_struct_name_ = StringHandle();
		}
	}

	TypeIndex enclosing_struct_type_index{};
	std::string_view self_ref_owner_name =
		current_struct_name_.isValid()
			? StringTable::getStringView(current_struct_name_)
			: node.parent_struct_name();
	if (!self_ref_owner_name.empty()) {
		if (auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(self_ref_owner_name));
			type_it != getTypesByNameMap().end()) {
			enclosing_struct_type_index = type_it->second->type_index_;
		}
	}
	// Compiling a body for this class publishes its vftable, whose slots must name
	// emitted definitions rather than deferred ones.
	if (enclosing_struct_type_index.is_valid()) {
		if (const TypeInfo* owner_type_info = tryGetTypeInfo(enclosing_struct_type_index);
			owner_type_info != nullptr && owner_type_info->getStructInfo() != nullptr) {
			requestVtableSlotMemberBodies(*owner_type_info->getStructInfo());
		}
	}
	auto resolve_param_type_for_codegen = [&](const DeclarationNode& param_decl) {
		TypeSpecifierNode resolved = param_decl.type_specifier_node();
		if (enclosing_struct_type_index.is_valid()) {
			resolveSelfReferentialType(resolved, enclosing_struct_type_index);
		}
		return resolved;
	};
	TypeSpecifierNode resolved_ret_type = func_decl.type_specifier_node();
	if (enclosing_struct_type_index.is_valid()) {
		resolveSelfReferentialType(resolved_ret_type, enclosing_struct_type_index);
	}

	// Compute current_function_return_size_ from the resolved return type so that
	// emitReturn calls in the function body use the correct size.  Previously this
	// used the unresolved ret_type_spec, which could be 0 for self-referential types.
	int actual_ret_size = getTypeSpecSizeBits(resolved_ret_type);
	requireFunctionTypeReadyForCodegen(func_name_view, "return", resolved_ret_type, actual_ret_size);
	current_function_return_size_ = (resolved_ret_type.runtime_pointer_depth() > 0 || resolved_ret_type.is_reference() || currentFunctionReturnsFunctionPointer())
										? 64
										: actual_ret_size;

	if (FLASH_LOG_ENABLED(Codegen, Debug)) {
		FLASH_LOG(Codegen, Debug, "===== CODEGEN visitFunctionDeclarationNode: ", func_decl.identifier_token().value(), " =====");
		FLASH_LOG(Codegen, Debug, "  return_type: ", (int)resolved_ret_type.type(), " size: ", (int)resolved_ret_type.size_in_bits(), " ptr_depth: ", resolved_ret_type.runtime_pointer_depth(), " is_ref: ", resolved_ret_type.is_reference(), " is_rvalue_ref: ", resolved_ret_type.is_rvalue_reference());
		FLASH_LOG(Codegen, Debug, "  is_member_function: ", node.is_member_function());
		if (node.is_member_function()) {
			FLASH_LOG(Codegen, Debug, "  parent_struct_name: ", node.parent_struct_name());
		}
		FLASH_LOG(Codegen, Debug, "  parameter_count: ", node.parameter_nodes().size());
		for (size_t i = 0; i < node.parameter_nodes().size(); ++i) {
			const auto& param = node.parameter_nodes()[i];
			if (param.is<DeclarationNode>()) {
				const DeclarationNode& param_decl = param.as<DeclarationNode>();
				TypeSpecifierNode param_type = resolve_param_type_for_codegen(param_decl);
				FLASH_LOG(Codegen, Debug, "  param[", i, "]: name='", param_decl.identifier_token().value(), "' type=", (int)param_type.type(), " type_index=", param_type.type_index(), " size=", (int)param_type.size_in_bits(), " ptr_depth=", param_type.runtime_pointer_depth(), " base_cv=", (int)param_type.cv_qualifier(), " is_ref=", param_type.is_reference(), " is_rvalue_ref=", param_type.is_rvalue_reference());
				for (size_t j = 0; j < param_type.pointer_levels().size(); ++j) {
					FLASH_LOG(Codegen, Debug, " ptr[", j, "]_cv=", (int)param_type.pointer_levels()[j].cv_qualifier);
				}
			}
		}
		FLASH_LOG(Codegen, Debug, "=====");
	}

	// Clear static local names map for new function
	static_local_names_.clear();

	const TypeSpecifierNode& ret_type = resolved_ret_type;

	// Create function declaration with return type and name
	// Use FunctionDeclOp to store typed payload
	FunctionDeclOp func_decl_op;

	// Return type information
	func_decl_op.return_type_index = ret_type.type_index();

	int actual_return_size = getTypeSpecSizeBits(ret_type);

	// For pointer return types, use 64-bit size (pointer size on x64)
	// For reference return types, keep the base type size (the reference itself is 64-bit at ABI level,
	// but we display it as the base type with a reference qualifier)
	func_decl_op.return_size_in_bits = SizeInBits{(ret_type.runtime_pointer_depth() > 0 || ret_type.is_function_pointer() || ret_type.has_function_signature())
													  ? 64
													  : actual_return_size};
	func_decl_op.return_pointer_depth = PointerDepth{static_cast<int>(ret_type.runtime_pointer_depth())};
	func_decl_op.returns_reference = ret_type.is_reference();
	func_decl_op.returns_rvalue_reference = ret_type.is_rvalue_reference();
	func_decl_op.returns_member_pointer = isAbiMemberPointerType(ret_type);

	// Detect if function returns struct by value (needs hidden return parameter for RVO/NRVO)
	// Only non-pointer, non-reference struct returns need this (pointer/reference returns are in RAX like regular pointers)
	bool returns_struct_by_value = returnsStructByValue(ret_type);
	bool needs_hidden_return_param = needsHiddenReturnParam(ret_type, context_->isLLP64());
	func_decl_op.has_hidden_return_param = needs_hidden_return_param;

	// Track return type index and hidden parameter flag for current function context
	// Use the type_index which carries the TypeCategory.
	current_function_return_type_index_ = ret_type.type_index();
	current_function_has_hidden_return_param_ = needs_hidden_return_param;

	if (returns_struct_by_value) {
		if (needs_hidden_return_param) {
			FLASH_LOG_FORMAT(Codegen, Debug,
							 "Function {} returns struct by value (size={} bits) - will use hidden return parameter (RVO/NRVO)",
							 func_decl.identifier_token().value(), ret_type.size_in_bits());
		} else {
			FLASH_LOG_FORMAT(Codegen, Debug,
							 "Function {} returns small struct by value (size={} bits) - will return in RAX",
							 func_decl.identifier_token().value(), ret_type.size_in_bits());
		}
	}

	// Function name
	func_decl_op.function_name = func_decl.identifier_token().handle();

	// Add struct/class name for member functions
	// Use current_struct_name_ if set (for instantiated template specializations),
	// otherwise use the function node's parent_struct_name
	// For nested classes, we need to use the fully qualified name from TypeInfo
	std::string_view struct_name_for_function;
	if (current_struct_name_.isValid()) {
		struct_name_for_function = StringTable::getStringView(current_struct_name_);
	} else if (node.is_member_function()) {
		struct_name_for_function = node.parent_struct_name();
	} else {
		struct_name_for_function = ""sv;
	}
	func_decl_op.struct_name = StringTable::getOrInternStringHandle(struct_name_for_function);

	// Linkage and variadic flag
	func_decl_op.linkage = node.linkage();
	func_decl_op.is_variadic = node.is_variadic();
	func_decl_op.is_static_member = node.is_static();
	// Evaluate the noexcept specifier properly:
	// bare `noexcept` → true; `noexcept(false)` → false; `noexcept(true)` → true.
	// For explicit `noexcept(expr)`, evaluate the stored constant-expression AST and
	// fall back conservatively to "potentially throwing" if evaluation fails.
	// Leave implicit/synthesized special members on their existing parser-computed
	// noexcept bit until the constexpr evaluator supports every synthesized form.
	{
		bool is_truly_noexcept = node.is_noexcept();
		if (is_truly_noexcept && node.has_noexcept_expression() && !node.is_implicit()) {
			ConstExpr::EvaluationContext ctx = makeEvalContext(symbol_table);
			if (global_symbol_table_) {
				ctx.global_symbols = global_symbol_table_;
			}

			auto eval_result = ConstExpr::Evaluator::evaluate(
				node.noexcept_expression()->node(), ctx);
			is_truly_noexcept = eval_result.success() && eval_result.as_bool();
		}
		func_decl_op.is_noexcept = is_truly_noexcept;
	}

	// C++ vague linkage: explicit `inline`, in-class definition, first-declaration
	// `= default`, compiler-generated special members, constexpr/consteval, or a
	// template instantiation. Unique out-of-line members stay strong EXTERNAL defs.
	func_decl_op.is_inline = node.is_inline() || node.is_implicit() ||
		node.is_constexpr() || node.is_consteval() ||
		node.has_outer_template_bindings();

	// Use pre-computed mangled name from AST node if available (Phase 6 migration)
	// Fall back to generating it here if not (for backward compatibility during migration)
	std::string_view mangled_name;

	// Don't pass namespace_stack when struct_name already includes the namespace
	// (e.g., "std::simple" already has the namespace embedded, so we shouldn't also pass ["std"])
	// This avoids double-encoding the namespace in the mangled name
	NamespaceHandle namespace_for_mangling = NamespaceRegistry::GLOBAL_NAMESPACE;
	StringHandle mangling_struct_name = StringTable::getOrInternStringHandle(struct_name_for_function);
	if (node.is_member_function() && !struct_name_for_function.empty()) {
		// Resolve the owner type from the declaration namespace first so same-named
		// classes in different namespaces do not collide during mangling.
		const OwnerManglingInfo owner_info =
			resolveOwnerManglingInfoForMangling(struct_name_for_function, node.namespace_handle());
		mangling_struct_name = owner_info.owner_name_for_mangling;
		namespace_for_mangling = owner_info.owner_namespace_handle;
	} else if (node.namespace_handle().isValid()) {
		namespace_for_mangling = node.namespace_handle();
	} else {
		namespace_for_mangling = buildNamespaceHandleFromStrings(current_namespace_stack_);
	}

	if (const auto assignment = NameMangling::tryGenerateMsvcAssignmentName(node); !assignment.empty()) {
		mangled_name = assignment.view();
	} else if (node.has_mangled_name()) {
		mangled_name = node.mangled_name();
	} else if (node.has_non_type_template_args()) {
		// Generate mangled name with template arguments for template specializations (e.g., get<0>)
		const TypeSpecifierNode& return_type = resolved_ret_type;
		std::vector<TypeSpecifierNode> param_types;
		for (const auto& param : node.parameter_nodes()) {
			param_types.push_back(resolve_param_type_for_codegen(param.as<DeclarationNode>()));
		}
		auto mangled = NameMangling::generateMangledNameWithTemplateArgs(func_decl.identifier_token().value(), return_type, param_types,
			node.non_type_template_args(), node.is_variadic(), mangling_struct_name, namespace_for_mangling, node.is_const_member_function(),
			node.function_reference_qualifier());
		mangled_name = mangled.view();
	} else {
		// Generate mangled name using the FunctionDeclarationNode overload
		mangled_name = generateMangledNameForCall(node, mangling_struct_name, namespace_for_mangling);
	}
	func_decl_op.mangled_name = StringTable::getOrInternStringHandle(mangled_name);
	current_function_mangled_name_ = func_decl_op.mangled_name;

	// Skip duplicate function definitions to prevent multiple codegen of the same function
	// This is especially important for inline functions from standard headers (like std::abs)
	// that may be parsed multiple times
	if (generated_function_names_.count(func_decl_op.mangled_name) > 0) {
		FLASH_LOG(Codegen, Debug, "Skipping duplicate function definition: ", func_decl.identifier_token().value(), " (", mangled_name, ")");
		return;
	}
	generated_function_names_.insert(func_decl_op.mangled_name);

	// Add parameters to function declaration
	std::vector<CachedParamInfo> cached_params;
	cached_params.reserve(node.parameter_nodes().size());
	size_t unnamed_param_counter = 0;  // Counter for generating unique names for unnamed parameters
	for (const auto& param : node.parameter_nodes()) {
		const DeclarationNode& param_decl = param.as<DeclarationNode>();
		TypeSpecifierNode param_type = resolve_param_type_for_codegen(param_decl);

		FunctionParam param_info;
		param_info.type_index = param_type.type_index();
		param_info.size_in_bits = SizeInBits{getTypeSpecSizeBits(param_type)};

			// Lvalue references (&) are treated like pointers in the IR (address at the ABI level)
		int pointer_depth = static_cast<int>(param_type.runtime_pointer_depth());
		if (param_type.is_lvalue_reference()) {
			pointer_depth += 1;	// Add 1 for lvalue reference (ABI treats it as an additional pointer level)
		}
		// Note: Rvalue references (T&&) are tracked separately via is_rvalue_reference flag.
		// While lvalue references are always implemented as pointers at the ABI level,
		// rvalue references in the context of perfect forwarding can receive values directly
		// when bound to temporaries/literals. The pointer_depth increment is omitted to allow
		// this direct value passing, while the is_rvalue_reference flag enables proper handling
		// in both the caller (materialization + address-taking) and callee (dereferencing).
		param_info.pointer_depth = PointerDepth{pointer_depth};

		// Handle unnamed parameters (e.g., `operator=(const T&) = default;` without explicit param name)
		// Generate a unique name like "__param_0", "__param_1", etc. for unnamed parameters
		std::string_view param_name = param_decl.identifier_token().value();
		if (param_name.empty()) {
			bool is_defaulted_comparison_operator =
				function_operator_kind == OverloadableOperator::Spaceship ||
				function_operator_kind == OverloadableOperator::Equal ||
				function_operator_kind == OverloadableOperator::NotEqual ||
				function_operator_kind == OverloadableOperator::Less ||
				function_operator_kind == OverloadableOperator::Greater ||
				function_operator_kind == OverloadableOperator::LessEqual ||
				function_operator_kind == OverloadableOperator::GreaterEqual;
			if (unnamed_param_counter == 0 &&
				(function_operator_kind == OverloadableOperator::Assign ||
				 (node.is_member_function() && is_defaulted_comparison_operator))) {
				// For defaulted member operators, use the conventional "other" parameter name.
				param_info.name = StringTable::getOrInternStringHandle("other");
			} else if (!node.is_member_function() && is_defaulted_comparison_operator && unnamed_param_counter < 2) {
				// For defaulted non-member comparisons, use stable lhs/rhs names for generated bodies.
				param_info.name = StringTable::getOrInternStringHandle(unnamed_param_counter == 0 ? "lhs" : "rhs");
			} else {
				// Generate unique name for unnamed parameter
				param_info.name = StringTable::getOrInternStringHandle(
					StringBuilder().append("__param_").append(unnamed_param_counter).commit());
			}
			unnamed_param_counter++;
		} else {
			param_info.name = StringTable::getOrInternStringHandle(param_name);
		}

		param_info.ref_qualifier = ((param_type.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((param_type.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
		param_info.cv_qualifier = param_type.cv_qualifier();

		func_decl_op.parameters.push_back(std::move(param_info));
		var_counter.next();

		CachedParamInfo cache_entry;
		cache_entry.name = param_info.name;
		cache_entry.ref_qualifier = ((param_type.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((param_type.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
		cache_entry.is_parameter_pack = param_decl.is_parameter_pack();
		cache_entry.type_node = param_decl.type_node();
		if (param_decl.has_default_value()) {
			cache_entry.has_default_value = true;
			cache_entry.default_value = param_decl.default_value();
		}
		cached_params.push_back(cache_entry);
	}

	// Store cached parameter info keyed by mangled function name
	StringHandle cache_key = func_decl_op.mangled_name.isValid()
								 ? func_decl_op.mangled_name
								 : func_decl.identifier_token().handle();
	function_param_cache_[cache_key] = std::move(cached_params);

	ir_.addInstruction(IrInstruction(IrOpcode::FunctionDecl, std::move(func_decl_op), func_decl.identifier_token()));
	const size_t function_body_begin = ir_.instructionCount();

	// Generate memberwise three-way comparison for defaulted operator<=>
	if (function_operator_kind == OverloadableOperator::Spaceship && node.is_implicit()) {
		const StructTypeInfo* struct_info = nullptr;
		StringHandle lhs_object_handle;
		StringHandle rhs_object_handle;

		// Set up function scope and 'this' pointer
		symbol_table.enter_scope(ScopeType::Function);
		if (node.is_member_function()) {
			auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(node.parent_struct_name()));
			if (type_it != getTypesByNameMap().end()) {
				const TypeInfo* struct_type_info = type_it->second;
				struct_info = struct_type_info->getStructInfo();
				if (struct_info) {
					Token this_token = func_decl.identifier_token();
					auto this_type = ASTNode::emplace_node<TypeSpecifierNode>(
						struct_type_info->type_index_.withCategory(TypeCategory::Struct), 64, this_token, CVQualifier::None, ReferenceQualifier::None);
					this_type.as<TypeSpecifierNode>().add_pointer_level();
					auto this_decl = ASTNode::emplace_node<DeclarationNode>(this_type, this_token);
					symbol_table.insert("this"sv, this_decl);
					lhs_object_handle = StringTable::getOrInternStringHandle("this");
				}
			}
		}
		for (const auto& param : node.parameter_nodes()) {
			symbol_table.insert(param.as<DeclarationNode>().identifier_token().value(), param);
		}

		if (node.is_member_function()) {
			if (!node.parameter_nodes().empty()) {
				std::string_view param_name = node.parameter_nodes()[0].as<DeclarationNode>().identifier_token().value();
				if (!param_name.empty()) {
					rhs_object_handle = StringTable::getOrInternStringHandle(param_name);
				}
				if (!rhs_object_handle.isValid()) {
					rhs_object_handle = StringTable::getOrInternStringHandle("other");
				}
			}
		} else if (node.parameter_nodes().size() >= 2) {
			const auto& lhs_param_decl = node.parameter_nodes()[0].as<DeclarationNode>();
			const auto& rhs_param_decl = node.parameter_nodes()[1].as<DeclarationNode>();
			const auto& lhs_type = lhs_param_decl.type_specifier_node();
			const auto& rhs_type = rhs_param_decl.type_specifier_node();
			if (lhs_type.category() == TypeCategory::Struct &&
				rhs_type.category() == TypeCategory::Struct &&
				lhs_type.type_index() == rhs_type.type_index()) {
				if (const TypeInfo* struct_type_info = tryGetTypeInfo(lhs_type.type_index())) {
					struct_info = struct_type_info->getStructInfo();
				}
			}

			std::string_view lhs_param_name = lhs_param_decl.identifier_token().value();
			if (!lhs_param_name.empty()) {
				lhs_object_handle = StringTable::getOrInternStringHandle(lhs_param_name);
			} else {
				lhs_object_handle = StringTable::getOrInternStringHandle("lhs");
			}

			std::string_view rhs_param_name = rhs_param_decl.identifier_token().value();
			if (!rhs_param_name.empty()) {
				rhs_object_handle = StringTable::getOrInternStringHandle(rhs_param_name);
			} else {
				rhs_object_handle = StringTable::getOrInternStringHandle("rhs");
			}
		}

		if (struct_info && !struct_info->members.empty()) {
			static size_t spaceship_counter = 0;
			size_t current_spaceship = spaceship_counter++;

			for (size_t mi = 0; mi < struct_info->members.size(); ++mi) {
				const auto& member = struct_info->members[mi];
				int member_bits = static_cast<int>(member.size * 8);

						// Labels for this member's comparison
					auto diff_label = StringTable::createStringHandle(
						StringBuilder().append("spaceship_diff_").append(current_spaceship).append("_").append(mi));
					auto lt_label = StringTable::createStringHandle(
						StringBuilder().append("spaceship_lt_").append(current_spaceship).append("_").append(mi));
					auto gt_label = StringTable::createStringHandle(
						StringBuilder().append("spaceship_gt_").append(current_spaceship).append("_").append(mi));
					auto next_label = StringTable::createStringHandle(
						StringBuilder().append("spaceship_next_").append(current_spaceship).append("_").append(mi));

					// For struct members, delegate to the member's operator<=>
					if (member.type_index.category() == TypeCategory::Struct) {
						const TypeInfo* member_type_info = tryGetTypeInfo(member.type_index);
						const StructTypeInfo* member_struct_info = member_type_info ? member_type_info->getStructInfo() : nullptr;

						// Find operator<=> in the member struct and generate its mangled name
						StringHandle member_spaceship_mangled;
						uint8_t member_spaceship_flow_flags = static_cast<uint8_t>(IrCallFlowFlags::None);
						if (member_struct_info) {
							for (const auto& mf : member_struct_info->member_functions) {
								if (mf.operator_kind == OverloadableOperator::Spaceship) {
									if (mf.function_decl.is<FunctionDeclarationNode>()) {
										const auto& spaceship_func = mf.function_decl.as<FunctionDeclarationNode>();
										requestInlineFunctionEmission(spaceship_func);
										member_spaceship_flow_flags = functionCallFlowFlags(spaceship_func);
											// Use generateMangledNameForCall for consistent mangling across platforms
										StringHandle member_struct_name = member_type_info->name();
										member_spaceship_mangled = StringTable::getOrInternStringHandle(
											generateMangledNameForCall(spaceship_func, member_struct_name, {}));
									}
									break;
								}
							}
						}

						if (member_spaceship_mangled.isValid()) {
							// Load addresses of this->member and other.member for the call
							TempVar lhs_val = var_counter.next();
							MemberLoadOp lhs_load;
							lhs_load.result.value = lhs_val;
							lhs_load.result.setType(member.type_index.category());
							lhs_load.result.size_in_bits = SizeInBits{static_cast<int>(member_bits)};
							lhs_load.object = lhs_object_handle;
							lhs_load.member_name = member.getName();
							lhs_load.offset = static_cast<int>(member.offset);
							lhs_load.ref_qualifier = ((member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
							lhs_load.struct_type_info = nullptr;
							ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(lhs_load), func_decl.identifier_token()));

							TempVar rhs_val = var_counter.next();
							MemberLoadOp rhs_load;
							rhs_load.result.value = rhs_val;
							rhs_load.result.setType(member.type_index.category());
							rhs_load.result.size_in_bits = SizeInBits{static_cast<int>(member_bits)};
							rhs_load.object = rhs_object_handle;
							rhs_load.member_name = member.getName();
							rhs_load.offset = static_cast<int>(member.offset);
							rhs_load.ref_qualifier = ((member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
							rhs_load.struct_type_info = nullptr;
							ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(rhs_load), func_decl.identifier_token()));

							// Call member's operator<=>(this->member, other.member)
							TempVar call_result = var_counter.next();
							CallOp call_op = createCallOp(
								call_result,
								member_spaceship_mangled,
								nativeTypeIndex(TypeCategory::Int).withCategory(TypeCategory::Int),
								SizeInBits{32},
								true,
								false);
							call_op.control_flow_flags = member_spaceship_flow_flags;

							// MemberAccess materializes the member object in a temp.
							// 'this' for the nested <=> must be the address of that object.
							TempVar lhs_addr = emitAddressOf(
								member.type_index.category(),
								member_bits,
								IrValue(lhs_val),
								func_decl.identifier_token());
							call_op.args.push_back(makeMemberThisCallArgument(
								member.type_index.withCategory(TypeCategory::Struct),
								IrValue(lhs_addr)));

							TempVar rhs_addr = emitAddressOf(
								member.type_index.category(),
								member_bits,
								IrValue(rhs_val),
								func_decl.identifier_token());
							TypedValue rhs_arg = makeTypedValue(
								member.type_index.withCategory(TypeCategory::Struct),
								SizeInBits{POINTER_SIZE_BITS},
								IrValue(rhs_addr),
								ReferenceQualifier::LValueReference);
							rhs_arg.storage = ValueStorage::ContainsAddress;
							call_op.args.push_back(std::move(rhs_arg));

							ir_.addInstruction(IrInstruction(IrOpcode::FunctionCall, std::move(call_op), func_decl.identifier_token()));

							// Check if result != 0 (members not equal)
							TempVar ne_result = var_counter.next();
							BinaryOp ne_op{
								.lhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, IrValue{call_result}),
								.rhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, IrValue{0ULL}),
								.result = IrValue{ne_result}};
							ir_.addInstruction(IrInstruction(IrOpcode::NotEqual, std::move(ne_op), func_decl.identifier_token()));

							// Branch: if not equal, return the result directly
							CondBranchOp ne_branch;
							ne_branch.label_true = diff_label;
							ne_branch.label_false = next_label;
							ne_branch.condition = makeTypedValue(TypeCategory::Bool, SizeInBits{8}, IrValue{ne_result});
							ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, std::move(ne_branch), func_decl.identifier_token()));

							// Label: diff - return the inner <=> result
							ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = diff_label}, func_decl.identifier_token()));
							{
								emitReturn(IrValue{call_result}, nativeTypeIndex(TypeCategory::Int), 32,
									func_decl.identifier_token(), ValueStorage::ContainsData);
							}

								// Label: next - continue to next member
							ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = next_label}, func_decl.identifier_token()));
							continue;
						}
						// Fall through to primitive comparison if no operator<=> found
					}

					// Primitive member comparison
					TempVar lhs_val = var_counter.next();
					MemberLoadOp lhs_load;
					lhs_load.result.value = lhs_val;
					lhs_load.result.setType(member.type_index.category());
					lhs_load.result.size_in_bits = SizeInBits{static_cast<int>(member_bits)};
					lhs_load.object = lhs_object_handle;
					lhs_load.member_name = member.getName();
					lhs_load.offset = static_cast<int>(member.offset);
					lhs_load.ref_qualifier = ((member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
					lhs_load.struct_type_info = nullptr;
					ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(lhs_load), func_decl.identifier_token()));

					TempVar rhs_val = var_counter.next();
					MemberLoadOp rhs_load;
					rhs_load.result.value = rhs_val;
					rhs_load.result.setType(member.type_index.category());
					rhs_load.result.size_in_bits = SizeInBits{static_cast<int>(member_bits)};
					rhs_load.object = rhs_object_handle;
					rhs_load.member_name = member.getName();
					rhs_load.offset = static_cast<int>(member.offset);
					rhs_load.ref_qualifier = ((member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
					rhs_load.struct_type_info = nullptr;
					ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(rhs_load), func_decl.identifier_token()));

					// Compare: lhs != rhs
					TempVar ne_result = var_counter.next();
					BinaryOp ne_op{
						.lhs = TypedValue{.size_in_bits = SizeInBits{static_cast<int>(member_bits)}, .value = IrValue{lhs_val}, .is_signed = isSignedType(member.memberType()), .type_index = nativeTypeIndex(member.memberType()), .ir_type = toIrType(member.memberType())},
						.rhs = TypedValue{.size_in_bits = SizeInBits{static_cast<int>(member_bits)}, .value = IrValue{rhs_val}, .is_signed = isSignedType(member.memberType()), .type_index = nativeTypeIndex(member.memberType()), .ir_type = toIrType(member.memberType())},
						.result = IrValue{ne_result}};
					ir_.addInstruction(IrInstruction(IrOpcode::NotEqual, std::move(ne_op), func_decl.identifier_token()));

					// Branch: if not equal, go to diff handling
					CondBranchOp ne_branch;
					ne_branch.label_true = diff_label;
					ne_branch.label_false = next_label;
					ne_branch.condition = makeTypedValue(TypeCategory::Bool, SizeInBits{8}, IrValue{ne_result});
					ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, std::move(ne_branch), func_decl.identifier_token()));

					// Label: diff - members are not equal
					ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = diff_label}, func_decl.identifier_token()));

					// Compare: lhs < rhs
					TempVar lt_result = var_counter.next();
					BinaryOp lt_op{
						.lhs = TypedValue{.size_in_bits = SizeInBits{static_cast<int>(member_bits)}, .value = IrValue{lhs_val}, .is_signed = isSignedType(member.memberType()), .type_index = nativeTypeIndex(member.memberType()), .ir_type = toIrType(member.memberType())},
						.rhs = TypedValue{.size_in_bits = SizeInBits{static_cast<int>(member_bits)}, .value = IrValue{rhs_val}, .is_signed = isSignedType(member.memberType()), .type_index = nativeTypeIndex(member.memberType()), .ir_type = toIrType(member.memberType())},
						.result = IrValue{lt_result}};
					ir_.addInstruction(IrInstruction(IrOpcode::LessThan, std::move(lt_op), func_decl.identifier_token()));

					// Branch: if lhs < rhs, return -1, else return 1
					CondBranchOp lt_branch;
					lt_branch.label_true = lt_label;
					lt_branch.label_false = gt_label;
					lt_branch.condition = makeTypedValue(TypeCategory::Bool, SizeInBits{8}, IrValue{lt_result});
					ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, std::move(lt_branch), func_decl.identifier_token()));

					// Label: lt - return -1 (two's complement: 0xFFFFFFFF in 32-bit)
					ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = lt_label}, func_decl.identifier_token()));
					{
						emitReturn(IrValue{0xFFFFFFFFULL}, nativeTypeIndex(TypeCategory::Int), 32,
							func_decl.identifier_token(), ValueStorage::ContainsData);
					}

					// Label: gt - return 1
					ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = gt_label}, func_decl.identifier_token()));
					{
						emitReturn(IrValue{1ULL}, nativeTypeIndex(TypeCategory::Int), 32,
							func_decl.identifier_token(), ValueStorage::ContainsData);
					}

					// Label: next - continue to next member
					ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = next_label}, func_decl.identifier_token()));
				}
			}
		// All members equal - return 0
		emitReturn(IrValue{0ULL}, nativeTypeIndex(TypeCategory::Int), 32,
			func_decl.identifier_token(), ValueStorage::ContainsData);
		symbol_table.exit_scope();
		return;
	}

		// Synthesized comparison operators from operator<=> - generate memberwise comparison directly
		// Determine comparison opcode once from the operator name
	std::optional<IrOpcode> synthesized_cmp_opcode;
	if (node.is_implicit()) {
		if (function_operator_kind == OverloadableOperator::Equal) {
			synthesized_cmp_opcode = IrOpcode::Equal;
		} else if (function_operator_kind == OverloadableOperator::NotEqual) {
			synthesized_cmp_opcode = IrOpcode::NotEqual;
		} else if (function_operator_kind == OverloadableOperator::Less) {
			synthesized_cmp_opcode = IrOpcode::LessThan;
		} else if (function_operator_kind == OverloadableOperator::Greater) {
			synthesized_cmp_opcode = IrOpcode::GreaterThan;
		} else if (function_operator_kind == OverloadableOperator::LessEqual) {
			synthesized_cmp_opcode = IrOpcode::LessEqual;
		} else if (function_operator_kind == OverloadableOperator::GreaterEqual) {
			synthesized_cmp_opcode = IrOpcode::GreaterEqual;
		}
	}
	if (synthesized_cmp_opcode) {
		// Instead of processing the parser-generated body (which has auto return type issues),
		// generate direct memberwise comparison. For synthesized operators from operator<=> this
		// calls operator<=> and compares the result with 0. For explicit defaulted operator== with
		// no operator<=> available, synthesize direct memberwise equality.
		symbol_table.enter_scope(ScopeType::Function);
		const StructTypeInfo* compare_struct_info = nullptr;
		StringHandle lhs_object_handle;
		StringHandle rhs_object_handle;
		if (node.is_member_function()) {
			auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(node.parent_struct_name()));
			if (type_it != getTypesByNameMap().end()) {
				const TypeInfo* struct_type_info = type_it->second;
				compare_struct_info = struct_type_info->getStructInfo();
				if (compare_struct_info) {
					Token this_token = func_decl.identifier_token();
					auto this_type = ASTNode::emplace_node<TypeSpecifierNode>(
						struct_type_info->type_index_.withCategory(TypeCategory::Struct), 64, this_token, CVQualifier::None, ReferenceQualifier::None);
					this_type.as<TypeSpecifierNode>().add_pointer_level();
					auto this_decl = ASTNode::emplace_node<DeclarationNode>(this_type, this_token);
					symbol_table.insert("this"sv, this_decl);
					lhs_object_handle = StringTable::getOrInternStringHandle("this");
				}
			}
		} else if (node.parameter_nodes().size() >= 2) {
			const auto& lhs_param_decl = node.parameter_nodes()[0].as<DeclarationNode>();
			const auto& rhs_param_decl = node.parameter_nodes()[1].as<DeclarationNode>();
			const auto& lhs_type = lhs_param_decl.type_specifier_node();
			const auto& rhs_type = rhs_param_decl.type_specifier_node();
			if (lhs_type.category() == TypeCategory::Struct &&
				rhs_type.category() == TypeCategory::Struct &&
				lhs_type.type_index() == rhs_type.type_index()) {
				if (const TypeInfo* struct_type_info = tryGetTypeInfo(lhs_type.type_index())) {
					compare_struct_info = struct_type_info->getStructInfo();
				}
			}

			std::string_view lhs_param_name = lhs_param_decl.identifier_token().value();
			if (!lhs_param_name.empty()) {
				lhs_object_handle = StringTable::getOrInternStringHandle(lhs_param_name);
			} else {
				lhs_object_handle = StringTable::getOrInternStringHandle("lhs");
			}

			std::string_view rhs_param_name = rhs_param_decl.identifier_token().value();
			if (!rhs_param_name.empty()) {
				rhs_object_handle = StringTable::getOrInternStringHandle(rhs_param_name);
			} else {
				rhs_object_handle = StringTable::getOrInternStringHandle("rhs");
			}
		}
		for (const auto& param : node.parameter_nodes()) {
			std::string_view pname = param.as<DeclarationNode>().identifier_token().value();
			if (!pname.empty()) {
				symbol_table.insert(pname, param);
			}
		}

		// Find the operator<=> to call it - generate mangled name from the function signature
		// (AST mangled name may not be set for user-defined operator<=>)
		StringHandle spaceship_mangled;
		uint8_t spaceship_flow_flags = static_cast<uint8_t>(IrCallFlowFlags::None);
		auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(node.parent_struct_name()));
		if (type_it != getTypesByNameMap().end()) {
			const StructTypeInfo* struct_info = type_it->second->getStructInfo();
			if (struct_info) {
				for (const auto& mf : struct_info->member_functions) {
					if (mf.operator_kind == OverloadableOperator::Spaceship) {
						if (mf.function_decl.is<FunctionDeclarationNode>()) {
							const auto& spaceship_func = mf.function_decl.as<FunctionDeclarationNode>();
							requestInlineFunctionEmission(spaceship_func);
							spaceship_flow_flags = functionCallFlowFlags(spaceship_func);
							// Use generateMangledNameForCall for consistent mangling across platforms
							spaceship_mangled = StringTable::getOrInternStringHandle(
								generateMangledNameForCall(spaceship_func, StringTable::getOrInternStringHandle(node.parent_struct_name()), {}));
						}
						break;
					}
				}
			}
		}

		if (spaceship_mangled.isValid()) {
			// Generate: call operator<=>(this, other) -> int result
			TempVar call_result = var_counter.next();
			CallOp call_op = createCallOp(
				call_result,
				spaceship_mangled,
				nativeTypeIndex(TypeCategory::Int).withCategory(TypeCategory::Int),
				SizeInBits{32},
				true,
				false);
			call_op.control_flow_flags = spaceship_flow_flags;

			TypeIndex owner_type_index = type_it->second->type_index_.withCategory(TypeCategory::Struct);
			call_op.args.push_back(makeMemberThisCallArgument(
				owner_type_index,
				IrValue(StringTable::getOrInternStringHandle("this"))));

			// Pass 'other' as second arg (reference = pointer)
			StringHandle other_handle;
			if (!node.parameter_nodes().empty()) {
				std::string_view param_name = node.parameter_nodes()[0].as<DeclarationNode>().identifier_token().value();
				if (!param_name.empty()) {
					other_handle = StringTable::getOrInternStringHandle(param_name);
				}
			}
			if (!other_handle.isValid()) {
				other_handle = StringTable::getOrInternStringHandle("other");
			}
			call_op.args.push_back(makeTypedValue(
				owner_type_index,
				SizeInBits{POINTER_SIZE_BITS},
				IrValue(other_handle),
				ReferenceQualifier::LValueReference));

			ir_.addInstruction(IrInstruction(IrOpcode::FunctionCall, std::move(call_op), func_decl.identifier_token()));

			// Compare result with 0 using the pre-determined comparison opcode
			TempVar cmp_result = var_counter.next();
			BinaryOp cmp_op{
				.lhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, IrValue{call_result}),
				.rhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, IrValue{0ULL}),
				.result = IrValue{cmp_result}};
			ir_.addInstruction(IrInstruction(*synthesized_cmp_opcode, std::move(cmp_op), func_decl.identifier_token()));

			// Return the boolean result
			emitReturn(IrValue{cmp_result}, nativeTypeIndex(TypeCategory::Bool), 8,
				func_decl.identifier_token(), ValueStorage::ContainsData);
		} else if (function_operator_kind == OverloadableOperator::Equal && compare_struct_info && !compare_struct_info->members.empty()) {
			static size_t equal_counter = 0;
			size_t current_equal = equal_counter++;
			auto equal_false_label = StringTable::createStringHandle(
				StringBuilder().append("equal_false_").append(current_equal).commit());
			for (const auto& member : compare_struct_info->members) {
				int member_bits = static_cast<int>(member.size * 8);

				if (member.type_index.category() == TypeCategory::Struct) {
					const TypeInfo* member_type_info = tryGetTypeInfo(member.type_index);
					const StructTypeInfo* member_struct_info = member_type_info ? member_type_info->getStructInfo() : nullptr;
					StringHandle member_equal_mangled;
					uint8_t member_equal_flow_flags = static_cast<uint8_t>(IrCallFlowFlags::None);
					if (member_struct_info) {
						for (const auto& mf : member_struct_info->member_functions) {
							if (mf.operator_kind == OverloadableOperator::Equal && mf.function_decl.is<FunctionDeclarationNode>()) {
								const auto& equal_func = mf.function_decl.as<FunctionDeclarationNode>();
								requestInlineFunctionEmission(equal_func);
								member_equal_flow_flags = functionCallFlowFlags(equal_func);
								StringHandle member_struct_name = member_type_info->name();
								member_equal_mangled = StringTable::getOrInternStringHandle(
									generateMangledNameForCall(equal_func, member_struct_name, {}));
								break;
							}
						}
					}

					if (member_equal_mangled.isValid()) {
						TempVar lhs_val = var_counter.next();
						MemberLoadOp lhs_load;
						lhs_load.result.value = lhs_val;
						lhs_load.result.setType(member.type_index.category());
						lhs_load.result.size_in_bits = SizeInBits{static_cast<int>(member_bits)};
						lhs_load.object = lhs_object_handle;
						lhs_load.member_name = member.getName();
						lhs_load.offset = static_cast<int>(member.offset);
						lhs_load.ref_qualifier = ((member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
						lhs_load.struct_type_info = nullptr;
						ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(lhs_load), func_decl.identifier_token()));

						TempVar rhs_val = var_counter.next();
						MemberLoadOp rhs_load;
						rhs_load.result.value = rhs_val;
						rhs_load.result.setType(member.type_index.category());
						rhs_load.result.size_in_bits = SizeInBits{static_cast<int>(member_bits)};
						rhs_load.object = rhs_object_handle;
						rhs_load.member_name = member.getName();
						rhs_load.offset = static_cast<int>(member.offset);
						rhs_load.ref_qualifier = ((member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
						rhs_load.struct_type_info = nullptr;
						ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(rhs_load), func_decl.identifier_token()));

						TempVar call_result = var_counter.next();
						CallOp call_op = createCallOp(
							call_result,
							member_equal_mangled,
							nativeTypeIndex(TypeCategory::Bool).withCategory(TypeCategory::Bool),
							SizeInBits{8},
							true,
							false);
						call_op.control_flow_flags = member_equal_flow_flags;

						TempVar lhs_addr = emitAddressOf(
							member.type_index.category(),
							member_bits,
							IrValue(lhs_val),
							func_decl.identifier_token());
						call_op.args.push_back(makeMemberThisCallArgument(
							member.type_index.withCategory(TypeCategory::Struct),
							IrValue(lhs_addr)));

						TempVar rhs_addr = emitAddressOf(
							member.type_index.category(),
							member_bits,
							IrValue(rhs_val),
							func_decl.identifier_token());
						TypedValue rhs_arg = makeTypedValue(
							member.type_index.withCategory(TypeCategory::Struct),
							SizeInBits{POINTER_SIZE_BITS},
							IrValue(rhs_addr),
							ReferenceQualifier::LValueReference);
						rhs_arg.storage = ValueStorage::ContainsAddress;
						call_op.args.push_back(std::move(rhs_arg));

						ir_.addInstruction(IrInstruction(IrOpcode::FunctionCall, std::move(call_op), func_decl.identifier_token()));

						auto equal_next_label = StringTable::createStringHandle(
							StringBuilder().append("equal_next_").append(current_equal).append("_").append(member.offset).commit());
						CondBranchOp eq_branch;
						eq_branch.label_true = equal_next_label;
						eq_branch.label_false = equal_false_label;
						eq_branch.condition = makeTypedValue(TypeCategory::Bool, SizeInBits{8}, IrValue{call_result});
						ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, std::move(eq_branch), func_decl.identifier_token()));
						ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = equal_next_label}, func_decl.identifier_token()));
						continue;
					}
				}

				TempVar lhs_val = var_counter.next();
				MemberLoadOp lhs_load;
				lhs_load.result.value = lhs_val;
				lhs_load.result.setType(member.type_index.category());
				lhs_load.result.size_in_bits = SizeInBits{static_cast<int>(member_bits)};
				lhs_load.object = lhs_object_handle;
				lhs_load.member_name = member.getName();
				lhs_load.offset = static_cast<int>(member.offset);
				lhs_load.ref_qualifier = ((member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
				lhs_load.struct_type_info = nullptr;
				ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(lhs_load), func_decl.identifier_token()));

				TempVar rhs_val = var_counter.next();
				MemberLoadOp rhs_load;
				rhs_load.result.value = rhs_val;
				rhs_load.result.setType(member.type_index.category());
				rhs_load.result.size_in_bits = SizeInBits{static_cast<int>(member_bits)};
				rhs_load.object = rhs_object_handle;
				rhs_load.member_name = member.getName();
				rhs_load.offset = static_cast<int>(member.offset);
				rhs_load.ref_qualifier = ((member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
				rhs_load.struct_type_info = nullptr;
				ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(rhs_load), func_decl.identifier_token()));

				TempVar eq_result = var_counter.next();
				BinaryOp eq_op{
					.lhs = TypedValue{.size_in_bits = SizeInBits{static_cast<int>(member_bits)}, .value = IrValue{lhs_val}, .is_signed = isSignedType(member.memberType()), .type_index = nativeTypeIndex(member.memberType()), .ir_type = toIrType(member.memberType())},
					.rhs = TypedValue{.size_in_bits = SizeInBits{static_cast<int>(member_bits)}, .value = IrValue{rhs_val}, .is_signed = isSignedType(member.memberType()), .type_index = nativeTypeIndex(member.memberType()), .ir_type = toIrType(member.memberType())},
					.result = IrValue{eq_result}};
				ir_.addInstruction(IrInstruction(IrOpcode::Equal, std::move(eq_op), func_decl.identifier_token()));

				auto equal_next_label = StringTable::createStringHandle(
					StringBuilder().append("equal_next_").append(current_equal).append("_").append(member.offset).commit());
				CondBranchOp eq_branch;
				eq_branch.label_true = equal_next_label;
				eq_branch.label_false = equal_false_label;
				eq_branch.condition = makeTypedValue(TypeCategory::Bool, SizeInBits{8}, IrValue{eq_result});
				ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, std::move(eq_branch), func_decl.identifier_token()));
				ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = equal_next_label}, func_decl.identifier_token()));
			}

			emitReturn(IrValue{1ULL}, nativeTypeIndex(TypeCategory::Bool), 8,
				func_decl.identifier_token(), ValueStorage::ContainsData);
			ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = equal_false_label}, func_decl.identifier_token()));
			emitReturn(IrValue{0ULL}, nativeTypeIndex(TypeCategory::Bool), 8,
				func_decl.identifier_token(), ValueStorage::ContainsData);
		} else {
			// Fallback: operator<=> not found, return false for synthesized comparison operators
			emitReturn(IrValue{0ULL}, nativeTypeIndex(TypeCategory::Bool), 8,
				func_decl.identifier_token(), ValueStorage::ContainsData);
		}

		symbol_table.exit_scope();
		return;
	}

	symbol_table.enter_scope(ScopeType::Function);

	// For non-static member functions, add implicit 'this' pointer to symbol table
	// Static member functions have no 'this' pointer
	if (node.is_member_function() && !node.is_static()) {
		// Look up the struct type to get its type index and size
		auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(node.parent_struct_name()));
		if (type_it != getTypesByNameMap().end()) {
			const TypeInfo* struct_type_info = type_it->second;
			const StructTypeInfo* struct_info = struct_type_info->getStructInfo();

			if (struct_info) {
					// Create a type specifier for the struct pointer (this is a pointer, so 64 bits)
				Token this_token = func_decl.identifier_token();	 // Use function token for location
				auto this_type = ASTNode::emplace_node<TypeSpecifierNode>(
					struct_type_info->type_index_.withCategory(TypeCategory::Struct), 64, this_token, CVQualifier::None, ReferenceQualifier::None);
					// Mark 'this' as a pointer to struct (not a struct value)
				this_type.as<TypeSpecifierNode>().add_pointer_level();
				auto this_decl = ASTNode::emplace_node<DeclarationNode>(this_type, this_token);

					// Add 'this' to symbol table (it's the implicit first parameter)
				symbol_table.insert("this"sv, this_decl);
			}
		}
	}

	// Allocate stack space for local variables and parameters
	// Parameters are already in their registers, we just need to allocate space for them
	for (const auto& param : node.parameter_nodes()) {
		const DeclarationNode& param_decl = param.as<DeclarationNode>();
		ASTNode symbol_param = param;
		if (enclosing_struct_type_index.is_valid()) {
			TypeSpecifierNode resolved_param_type = resolve_param_type_for_codegen(param_decl);
			if (resolved_param_type.type_index() != param_decl.type_specifier_node().type_index()) {
				auto resolved_param_decl = ASTNode::emplace_node<DeclarationNode>(resolved_param_type, param_decl.identifier_token());
				resolved_param_decl.as<DeclarationNode>().copyMetadataFrom(param_decl);
				symbol_param = resolved_param_decl;
			}
		}

		symbol_table.insert(param_decl.identifier_token().value(), symbol_param);
	}

	// Check if this is an implicit operator= that needs code generation
	if (node.is_implicit() && node.is_member_function()) {
		if (function_operator_kind == OverloadableOperator::Assign) {
			// Generate memberwise assignment from source parameter to 'this'
			// (same code for both copy and move assignment - memberwise copy/move)

			// Get the parameter name from the function declaration
			// For defaulted operator= without explicit parameter name (e.g., `operator=(const T&) = default;`),
			// the parameter name might be empty. Use "other" as the default name.
			// This name must match what's in func_decl_op.parameters.
			StringHandle source_param_name_handle;
			if (!node.parameter_nodes().empty()) {
				const auto& param_node = node.parameter_nodes()[0];
				if (param_node.is<DeclarationNode>()) {
					std::string_view param_name = param_node.as<DeclarationNode>().identifier_token().value();
					if (!param_name.empty()) {
						source_param_name_handle = StringTable::getOrInternStringHandle(param_name);
					}
				}
			}
			// Default to "other" if no parameter name found
			if (!source_param_name_handle.isValid()) {
				source_param_name_handle = StringTable::getOrInternStringHandle("other");
			}

			// Look up the struct type
			auto type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(node.parent_struct_name()));
			if (type_it != getTypesByNameMap().end()) {
				const TypeInfo* struct_type_info = type_it->second;
				const StructTypeInfo* struct_info = struct_type_info->getStructInfo();

				if (struct_info) {
					if (struct_info->is_union) {
						emitUnionObjectRepresentationCopy(
							*struct_info,
							source_param_name_handle,
							StringTable::getOrInternStringHandle("this"),
							func_decl.identifier_token());
					} else {
						const bool is_move_assignment = !node.parameter_nodes().empty() &&
							node.parameter_nodes()[0].is<DeclarationNode>() &&
							node.parameter_nodes()[0].as<DeclarationNode>().type_specifier_node().is_rvalue_reference();
						const TypeIndex derived_type_index = struct_type_info->type_index_.withCategory(TypeCategory::Struct);
						auto adjust_base_address = [&](const std::variant<StringHandle, TempVar, LocalVarId>& object,
							const BaseClassSpecifier& base, SizeInBits base_size) {
							TempVar address = var_counter.next();
							if (base.is_virtual) {
								const std::optional<uint32_t> virtual_base_index = tryFindPublishedVirtualBaseIndex(
									requireFrontendContext().canonicalTypes(), derived_type_index, base.type_index);
								if (!virtual_base_index.has_value()) {
									throw InternalError("Implicit assignment base is missing its virtual-base ABI index");
								}
								VirtualBaseAdjustOp adjust_op;
								adjust_op.result = address;
								adjust_op.source = object;
								adjust_op.source_is_address = true;
								adjust_op.source_type_index = derived_type_index;
								adjust_op.target_type_index = base.type_index;
								adjust_op.virtual_base_index = *virtual_base_index;
								ir_.addInstruction(IrInstruction(IrOpcode::VirtualBaseAdjust, std::move(adjust_op), func_decl.identifier_token()));
							} else {
								const std::optional<int64_t> published_offset = tryFindPublishedDerivedBaseOffset(
									requireFrontendContext().canonicalTypes(), derived_type_index, base.type_index);
								const int64_t offset = published_offset.value_or(static_cast<int64_t>(base.offset));
								if (offset > std::numeric_limits<int>::max()) {
									throw InternalError("Implicit assignment base offset exceeds IR range");
								}
								ComputeAddressOp address_op;
								address_op.result = address;
								address_op.base = object;
								address_op.base_storage = ValueStorage::ContainsAddress;
								address_op.total_member_offset = static_cast<int>(offset);
								address_op.result_type_index = base.type_index;
								address_op.result_size_bits = base_size;
								ir_.addInstruction(IrInstruction(IrOpcode::ComputeAddress, std::move(address_op), func_decl.identifier_token()));
							}
							setTempVarMetadata(address, TempVarMetadata::makeAddressOnly(base.type_index, base_size, ValueCategory::LValue));
							return address;
						};
						auto emit_member_assignment_call = [&](TypeIndex type_index, const StructTypeInfo& info,
							const FunctionDeclarationNode& assignment, TempVar source_address, TempVar destination_address) {
							requestInlineFunctionEmission(assignment);
							const std::string_view assignment_name =
								NameMangling::generateMangledNameFromNode(assignment, info.namespace_handle).view();
							const TypeSpecifierNode& return_type = assignment.decl_node().type_specifier_node();
							TempVar result = var_counter.next();
							CallOp call_op = createCallOp(result, StringTable::getOrInternStringHandle(assignment_name),
								return_type, true, assignment.is_variadic());
							call_op.applyFunctionControlFlow(assignment);
							call_op.returns_reference = return_type.is_reference() || return_type.is_rvalue_reference();
							call_op.args.push_back(makeMemberThisCallArgument(type_index, IrValue(destination_address)));
							TypedValue source_argument;
							source_argument.type_index = type_index.withCategory(TypeCategory::Struct);
							source_argument.setType(TypeCategory::Struct);
							source_argument.ir_type = IrType::Struct;
							source_argument.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
							source_argument.value = source_address;
							source_argument.ref_qualifier = is_move_assignment ? ReferenceQualifier::RValueReference : ReferenceQualifier::LValueReference;
							source_argument.cv_qualifier = is_move_assignment ? CVQualifier::None : CVQualifier::Const;
							call_op.args.push_back(std::move(source_argument));
							ir_.addInstruction(IrInstruction(IrOpcode::FunctionCall, std::move(call_op), func_decl.identifier_token()));
						};
						auto emit_memberwise_members = [&](const StructTypeInfo& info) {
							for (const StructMember& member : info.members) {
								if (!member.is_reference() && member.memberType() == TypeCategory::Struct) {
									TypeInfo* member_type_info = tryGetTypeInfoMut(member.type_index);
									StructTypeInfo* member_struct_info = member_type_info == nullptr ? nullptr : member_type_info->getStructInfo();
									if (member_struct_info != nullptr) {
										const FunctionDeclarationNode* member_assignment =
											ensureSynthesizedAssignment(*member_type_info, *member_struct_info, is_move_assignment);
										if (member_assignment != nullptr) {
											size_t element_count = 1;
											if (member.is_array) {
												for (size_t dimension : member.array_dimensions) {
													element_count *= dimension;
												}
											}
											size_t element_stride = toSizeT(member_struct_info->sizeInBytes());
											if (element_stride == 0 && element_count != 0) {
												element_stride = member.size / element_count;
											}
											if (element_stride != 0) {
												const SizeInBits element_size{static_cast<int>(element_stride * 8)};
												auto address_of_member = [&](const auto& object, size_t offset) {
													TempVar address = var_counter.next();
													ComputeAddressOp address_op;
													address_op.result = address;
													address_op.base = object;
													address_op.base_storage = ValueStorage::ContainsAddress;
													address_op.total_member_offset = static_cast<int>(offset);
													address_op.result_type_index = member.type_index;
													address_op.result_size_bits = element_size;
													ir_.addInstruction(IrInstruction(IrOpcode::ComputeAddress, std::move(address_op), func_decl.identifier_token()));
													setTempVarMetadata(address, TempVarMetadata::makeAddressOnly(member.type_index, element_size, ValueCategory::LValue));
													return address;
												};
												for (size_t element_index = 0; element_index < element_count; ++element_index) {
													const size_t element_offset = member.offset + element_index * element_stride;
													if (element_offset > static_cast<size_t>(std::numeric_limits<int>::max())) {
														throw InternalError("Implicit assignment member offset exceeds IR range");
													}
													TempVar source_member = address_of_member(source_param_name_handle, element_offset);
													TempVar destination_member = address_of_member(StringTable::getOrInternStringHandle("this"), element_offset);
													emit_member_assignment_call(member.type_index, *member_struct_info, *member_assignment, source_member, destination_member);
												}
												continue;
											}
										}
									}
								}
								TempVar member_value = var_counter.next();
								const CVReferenceQualifier member_ref_qualifier =
									member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference
									: member.is_reference() ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None;
								MemberLoadOp member_load;
								member_load.result.value = member_value;
								member_load.result.setType(member.type_index.category());
								member_load.result.size_in_bits = SizeInBits{static_cast<int>(member.size * 8)};
								member_load.object = source_param_name_handle;
								member_load.member_name = member.getName();
								member_load.offset = static_cast<int>(member.offset);
								member_load.ref_qualifier = member_ref_qualifier;
								member_load.struct_type_info = nullptr;
								ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(member_load), func_decl.identifier_token()));
								MemberStoreOp member_store;
								member_store.value.setType(member.type_index.category());
								member_store.value.size_in_bits = SizeInBits{static_cast<int>(member.size * 8)};
								member_store.value.value = member_value;
								member_store.object = StringTable::getOrInternStringHandle("this");
								member_store.member_name = member.getName();
								member_store.offset = static_cast<int>(member.offset);
								member_store.ref_qualifier = member_ref_qualifier;
								member_store.struct_type_info = nullptr;
								ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(member_store), func_decl.identifier_token()));
							}
						};
						for (const BaseClassSpecifier& base : struct_info->base_classes) {
							TypeInfo* base_type_info = tryGetTypeInfoMut(base.type_index);
							if (base_type_info == nullptr) {
								continue;
							}
							StructTypeInfo* base_struct_info = base_type_info->getStructInfo();
							if (base_struct_info == nullptr) {
								continue;
							}
							const FunctionDeclarationNode* base_assignment = ensureSynthesizedAssignment(*base_type_info, *base_struct_info, is_move_assignment);
							if (base_assignment == nullptr) {
								continue;
							}
							const SizeInBits base_size{static_cast<int>(base_struct_info->sizeInBits().value)};
							TempVar source_base = adjust_base_address(source_param_name_handle, base, base_size);
							TempVar destination_base = adjust_base_address(StringTable::getOrInternStringHandle("this"), base, base_size);
							emit_member_assignment_call(base.type_index, *base_struct_info, *base_assignment, source_base, destination_base);
						}
						emit_memberwise_members(*struct_info);
					}

					// operator= returns 'Type&', so 'return *this' yields a reference
					// whose value is the 'this' pointer itself. Returning the object by
					// value (dereferencing into a full-size struct return) would wrongly
					// trigger an sret copy — and for >128-bit types that copy re-enters
					// the copy constructor and crashes. Return the pointer directly, the
					// same way the visitReturnStatementNode reference fast path does.
					emitReturn(StringTable::getOrInternStringHandle("this"),
						currentFunctionReturnTypeIndex(), current_function_return_size_,
						func_decl.identifier_token(), ValueStorage::ContainsAddress);
				}
			}
		}
	} else {
		// User-defined function body
		// Enter a scope for the function body to track destructors
		FLASH_LOG_FORMAT(Codegen, Debug, "visitFunctionDeclarationNode: processing user-defined body for '{}'", func_decl.identifier_token().value());
		enterScope();
		const BlockNode& block = node.get_definition().value().as<BlockNode>();
		prepareNRVOCandidates(node.get_definition().value(), resolved_ret_type);
		// Pre-scan: populate label_scope_depth_map_ with the scope depth of every
		// label in this function body so that goto can emit the correct scope-exit
		// destructors before the branch (forward and backward gotos both need this).
		label_scope_depth_map_.clear();
		block.get_statements().visit([&](const ASTNode& stmt) {
			prescanLabels(stmt, scope_stack_.size());
		});
		block.get_statements().visit([&](ASTNode statement) {
			visit(statement);
		});
	}

	// Exit the function body scope and call destructors before returning
	// Only do this for user-defined function bodies where we called enterScope()
	if (!node.is_implicit() || !node.is_member_function()) {
		exitFunctionScope();
	}

	const bool is_main = !node.is_member_function() && namespace_for_mangling == NamespaceRegistry::GLOBAL_NAMESPACE &&
		func_decl.identifier_token().value() == "main";
	finishFunctionControlFlow(function_body_begin, StringTable::getOrInternStringHandle(func_decl.identifier_token().value()),
		func_decl.identifier_token(), is_main);

	// Emit function-level cleanup landing pad (ELF Phase 2: after return, before function end)
	emitPendingFunctionCleanupLP(func_decl.identifier_token());

	symbol_table.exit_scope();
	// Don't clear current_function_name_ here - let the top-level visitor manage it
	// This allows nested contexts (like local struct member functions) to work properly
}

void AstToIr::finishFunctionControlFlow(size_t body_begin, StringHandle function_name, const Token& token, bool is_main) {
	const IrControlFlowGraph graph(ir_.getInstructions().subspan(body_begin));
	if (!graph.mayReachEnd()) {
		// Keep the return PC of a trailing throwing call inside this function's
		// unwind range. The terminator also traps violated no-return contracts.
		ir_.addInstruction(IrInstruction(IrOpcode::Unreachable, std::vector<IrOperand>{}, token));
		return;
	}
	if (is_main) {
		// C++20 [basic.start.main]: only the global entry function gets return 0.
		emitReturn(0ULL, nativeTypeIndex(TypeCategory::Int), 32, token, ValueStorage::ContainsData);
		return;
	}
	const bool returns_value = currentFunctionReturnTypeIndex().category() != TypeCategory::Void ||
		current_function_return_value_mode_ != ReturnValueMode::None;
	if (returns_value) {
		// [stmt.return] defines UB on execution, not an ill-formed declaration.
		const std::array<DiagnosticArgument, 1> arguments{DiagnosticArgument::text(StringTable::getStringView(function_name))};
		context_->diagnostics().report(DiagnosticId::ControlReachesEndOfValueFunction, DiagnosticSeverity::Warning, SourceLocation::fromToken(token),
			"Control reaches end of non-void function '{}'", arguments);
	}
	// A bare return confines an executed UB path to this function. It supplies no
	// value and does not make missing-return execution well-defined.
	emitVoidReturn(token);
}

bool AstToIr::beginStructDeclarationCodegen(const StructDeclarationNode& node) {
	// Struct declarations themselves don't generate IR - they just define types
	// The type information is already registered in the global type system

	// Skip pattern structs - they're templates and shouldn't generate code
	if (gTemplateRegistry.isPatternStructName(node.name())) {
		return false;
	}

	StructCodegenFrame frame;
	frame.saved_enclosing_function = current_function_name_;
	frame.saved_enclosing_function_mangled = current_function_mangled_name_;
	frame.saved_struct_name = current_struct_name_;
	frame.saved_sema_normalized = sema_normalized_current_function_;
	// Reset: struct member function visits will set this flag individually for each
	// member function they process.  Leaving a stale value from a previously-visited
	// function would incorrectly require sema-resolved constructors for static member
	// initializers processed after this struct finishes.
	sema_normalized_current_function_ = false;
	struct_codegen_frame_stack_.push_back(frame);

	std::string_view struct_name = StringTable::getStringView(node.name());

	// Generate member functions for both global and local structs
	// Save the enclosing function context so member function visits don't clobber it
	bool is_local_struct = frame.saved_enclosing_function.isValid();

	// Set struct context so member functions know which struct they belong to
	// NOTE: We don't clear this until the next struct - the string must persist
	// because IrOperands store string_view references to it
	// For nested classes, we need to use the fully qualified name from TypeInfo
	// If current_struct_name_ is valid, this is a nested class, so construct fully qualified name
	StringHandle lookup_name;
	if (is_local_struct && node.semantic_name() != node.name()) {
		lookup_name = node.semantic_name();
	} else if (frame.saved_struct_name.isValid()) {
		// This is a nested class - construct fully qualified name like "Outer::Inner"
		StringBuilder qualified_name_builder;
		qualified_name_builder.append(StringTable::getStringView(frame.saved_struct_name))
			.append("::")
			.append(struct_name);
		lookup_name = StringTable::getOrInternStringHandle(qualified_name_builder.commit());
	} else {
		// Top-level class - first try simple name, then look for namespace-qualified version
		lookup_name = StringTable::getOrInternStringHandle(struct_name);
	}

	auto type_it = getTypesByNameMap().find(lookup_name);
	if (type_it != getTypesByNameMap().end()) {
		current_struct_name_ = type_it->second->name();
	} else {
		// If simple name lookup failed, search for namespace-qualified version
		// e.g., for "simple", look for "std::simple" or other qualified names
		bool found_qualified = false;
		for (const auto& [name_handle, type_info] : getTypesByNameMap()) {
			std::string_view qualified_name = StringTable::getStringView(name_handle);
				// Check if this name ends with "::" + struct_name
			if (qualified_name.size() > struct_name.size() + 2) {
				size_t expected_pos = qualified_name.size() - struct_name.size();
				if (qualified_name.substr(expected_pos) == struct_name &&
					qualified_name.substr(expected_pos - 2, 2) == "::") {
					current_struct_name_ = name_handle;
					found_qualified = true;
					break;
				}
			}
		}
		if (!found_qualified) {
			current_struct_name_ = lookup_name;
		}
	}

	// After qualified lookup/disambiguation completes, check if the resolved type is incomplete or dependent.
	// Use the resolved current_struct_name_ instead of node.name() to avoid wrongly skipping
	// valid namespaced/nested structs before disambiguation.
	{
		auto resolved_type_it = getTypesByNameMap().find(current_struct_name_);
		if (resolved_type_it != getTypesByNameMap().end() &&
			(resolved_type_it->second->is_incomplete_instantiation_ ||
			 typeIndexContainsDependentPlaceholder(resolved_type_it->second->registeredTypeIndex(), kMaxPlaceholderRecursionDepth))) {
			FLASH_LOG(Codegen, Debug, "Skipping struct '", StringTable::getStringView(current_struct_name_),
					  "' (incomplete instantiation after qualified lookup)");
			// Restore frame before early return to keep struct_codegen_frame_stack_ balanced
			struct_codegen_frame_stack_.pop_back();
			current_function_name_ = frame.saved_enclosing_function;
			current_function_mangled_name_ = frame.saved_enclosing_function_mangled;
			current_struct_name_ = frame.saved_struct_name;
			return false;
		}
	}

	const StructTypeInfo* current_struct_info = nullptr;
	if (auto resolved_type_it = getTypesByNameMap().find(current_struct_name_);
		resolved_type_it != getTypesByNameMap().end() && resolved_type_it->second != nullptr) {
		current_struct_info = resolved_type_it->second->getStructInfo();
	}

	// For local structs, collect member functions for deferred generation
	// For global structs, visit them immediately
	if (is_local_struct) {
		for (const auto& member_func : node.member_functions()) {
			LocalStructMemberInfo info;
			info.struct_name = current_struct_name_;
			info.enclosing_function_name = frame.saved_enclosing_function;
			info.member_function_node = member_func.function_declaration;
			info.operator_kind = member_func.operator_kind;
			collected_local_struct_members_.push_back(std::move(info));
		}
	} else {
		FLASH_LOG(Codegen, Debug, "[STRUCT] ", struct_name, " - visiting members immediately, count=", node.member_functions().size());
		for (const auto& member_func : node.member_functions()) {
			const StringHandle member_name = member_func.getName();
			// Each member function can be a FunctionDeclarationNode, ConstructorDeclarationNode, or DestructorDeclarationNode
			FLASH_LOG(Codegen, Debug, "[STRUCT] ", struct_name, " - processing member function, is_constructor=", member_func.is_constructor);
			// Snapshot IR before each member function so we can roll back only the
			// partial IR of the failing function without losing already-emitted functions.
			const size_t ir_snapshot_before_member = ir_.instructionCount();
			try {
				// Call the specific visitor directly instead of visit() to avoid clearing current_function_name_
				const ASTNode& func_decl = member_func.function_declaration;
				if (func_decl.is<FunctionDeclarationNode>()) {
					const auto& fn = func_decl.as<FunctionDeclarationNode>();
					if (fn.is_implicit() &&
						(member_func.operator_kind == OverloadableOperator::CopyAssign || member_func.operator_kind == OverloadableOperator::MoveAssign)) {
						FLASH_LOG(Codegen, Debug, "[STRUCT] ", struct_name, " - deferring implicit assignment operator emission until ODR-use");
						continue;
					}
					// Skip functions with unresolved auto parameters (abbreviated templates)
					// These will be instantiated when called with concrete types
					bool fn_has_auto = false;
					for (const auto& p : fn.parameter_nodes()) {
						if (p.is<DeclarationNode>()) {
							const auto& pt = p.as<DeclarationNode>().type_specifier_node();
							if (isPlaceholderAutoType(pt.type())) {
								fn_has_auto = true;
								break;
							}
						}
					}
					if (!fn_has_auto) {
						if (functionSignatureStillNeedsTemplateMaterialization(fn)) {
							if (!functionSignatureCanLowerForCodegen(fn)) {
								FLASH_LOG(Codegen, Debug,
										  "Skipping member function with still-dependent signature in struct '",
										  struct_name, "': ", fn.decl_node().identifier_token().value());
								continue;
							}
						}
						if (!fn.is_materialized() && !fn.is_implicit() &&
							current_struct_name_.isValid() && member_name.isValid() &&
							LazyMemberInstantiationRegistry::getInstance().needsInstantiation(
								LazyMemberKey::exact(
									current_struct_name_,
									fn))) {
							FLASH_INVARIANT_PROBE(
								Phase5StructDrain,
								"codegen reached a still-lazy member function",
								"struct=", StringTable::getStringView(current_struct_name_),
								" member=", StringTable::getStringView(member_name),
								" const=", fn.is_const_member_function());
						}
						// Sema's end-of-normalization drain materializes every reachable or
						// ODR-used lazy member before codegen. If fn still has no body here,
						// it is either implicit or a pattern-only/SFINAE-only stub that
						// visitFunctionDeclarationNode will ignore.
						if (fn.is_inline() && fn.is_materialized() && !fn.is_implicit() && !fn.is_hidden_friend() &&
							needed_inline_function_nodes_.count(static_cast<const void*>(&fn)) == 0) {
							// [class.mfct]/1: an in-class definition is an inline function, so its
							// body is emitted only when this TU ODR-uses it. The vftable this class
							// publishes requests its own virtual slot bodies explicitly.
							FLASH_LOG(Codegen, Debug, "[STRUCT] ", struct_name, " - deferring inline member body until ODR-use");
							continue;
						}
						visitFunctionDeclarationNode(fn);
					} else {
						FLASH_LOG(Codegen, Debug, "[STRUCT] ", struct_name, " - skipping member function with auto params (will be instantiated on call)");
					}
				} else if (func_decl.is<ConstructorDeclarationNode>()) {
					const auto& ctor = func_decl.as<ConstructorDeclarationNode>();
					if (current_struct_info &&
						shouldDeferImplicitConstructorCodegen(ctor)) {
						FLASH_LOG(Codegen, Debug, "[STRUCT] ", struct_name, " - deferring implicit constructor emission until ODR-use");
						continue;
					}
					if (ctor.is_inline() && ctor.is_materialized() &&
						needed_inline_function_nodes_.count(static_cast<const void*>(&ctor)) == 0) {
						// [class.ctor]/1: an in-class constructor body is inline, so a class
						// this TU never constructs contributes no constructor and no vftable.
						FLASH_LOG(Codegen, Debug, "[STRUCT] ", struct_name, " - deferring inline constructor emission until ODR-use");
						continue;
					}
					// Skip constructors with unresolved auto parameters (member function templates)
					// These will be instantiated when called with concrete types
					bool ctor_has_auto = false;
					bool ctor_has_unresolved_param = false;
					for (const auto& p : ctor.parameter_nodes()) {
						if (p.is<DeclarationNode>()) {
							const auto& pt = p.as<DeclarationNode>().type_specifier_node();
							if (isPlaceholderAutoType(pt.type())) {
								ctor_has_auto = true;
								break;
							}
							// A concrete class or alias may legitimately retain UserDefined in its
							// source category.  Only defer a constructor when the type index still
							// contains dependent placeholder state; category alone is not evidence
							// that the signature needs template materialization.
							if (typeSpecStillNeedsTemplateMaterialization(pt)) {
								ctor_has_unresolved_param = true;
								break;
							}
						}
					}
					if (!ctor_has_auto && !ctor_has_unresolved_param && !ctor.has_template_parameters()) {
						if (!ctor.is_materialized() &&
							current_struct_name_.isValid() && member_name.isValid() &&
							LazyMemberInstantiationRegistry::getInstance().needsInstantiation(
								LazyMemberKey::exact(
									current_struct_name_,
									ctor))) {
							FLASH_INVARIANT_PROBE(
								Phase5StructDrain,
								"codegen reached a still-lazy constructor",
								"struct=", StringTable::getStringView(current_struct_name_),
								" ctor=", StringTable::getStringView(member_name));
						}
						// Sema's drain materializes every reachable lazy constructor before
						// codegen. If ctor still has no body here it is either implicit or an
						// uninstantiated SFINAE-only stub, and visitConstructorDeclarationNode
						// handles that split.
						visitConstructorDeclarationNode(ctor);
					} else {
						FLASH_LOG(Codegen, Debug, "[STRUCT] ", struct_name, " - skipping constructor with auto/unresolved params or unbound template params (will be instantiated on call)");
					}
				} else if (func_decl.is<DestructorDeclarationNode>()) {
					const auto& dtor = func_decl.as<DestructorDeclarationNode>();
					if (dtor.is_inline() && dtor.is_materialized() &&
						needed_inline_function_nodes_.count(static_cast<const void*>(&dtor)) == 0) {
						// [class.dtor]/1: an in-class destructor body is inline, so only a
						// destructor call (or a published vftable slot) requires it.
						FLASH_LOG(Codegen, Debug, "[STRUCT] ", struct_name, " - deferring inline destructor emission until ODR-use");
						continue;
					}
					visitDestructorDeclarationNode(dtor);
				} else if (func_decl.is<TemplateFunctionDeclarationNode>()) {
					// For member functions of class template instantiations that are wrapped in
					// TemplateFunctionDeclarationNode. If the inner function has a definition,
					// check if all parameter types are resolved. If any parameter still has
					// Type::Auto, this is a member function template (e.g., abbreviated template
					// from constrained auto) that should only be instantiated when called.
					const auto& tmpl = func_decl.as<TemplateFunctionDeclarationNode>();
					// If the TemplateFunctionDeclarationNode still carries non-empty template
					// parameters, this is a member function template (e.g., a converting
					// assignment operator like `template<U1,U2> operator=(const pair<U1,U2>&)`
					// inside a class template instantiation). The parameters U1/U2 are not
					// yet bound to concrete types, so generating code would encounter
					// TypeCategory::UserDefined types with size=0 and crash. Skip it;
					// concrete instantiations are registered separately when the function is called.
					if (!tmpl.template_parameters().empty()) {
						FLASH_LOG(Codegen, Debug, "[STRUCT] ", struct_name, " - skipping member function template with unbound template params (will be instantiated on call)");
					} else if (tmpl.function_declaration().is<FunctionDeclarationNode>()) {
						const auto& inner_func = tmpl.function_declaration().as<FunctionDeclarationNode>();
						if (inner_func.is_materialized()) {
								// Check if any parameter has unresolved Auto type
							bool has_auto_param = false;
							for (const auto& p : inner_func.parameter_nodes()) {
								if (p.is<DeclarationNode>()) {
									const auto& pt = p.as<DeclarationNode>().type_specifier_node();
									if (isPlaceholderAutoType(pt.type())) {
										has_auto_param = true;
										break;
									}
								}
							}
							if (!has_auto_param) {
								visitFunctionDeclarationNode(inner_func);
							} else {
								FLASH_LOG(Codegen, Debug, "[STRUCT] ", struct_name, " - skipping member function template with auto params (will be instantiated on call)");
							}
						}
					}
				}
			} catch (const CompileError&) {
				throw;
			} catch (const std::exception& ex) {
				FLASH_LOG(Codegen, Error, "Exception while visiting member function in struct ",
						  struct_name, ": ", ex.what());
				// Rollback only the partial IR of the failing member function.
				// Previously-emitted member functions are preserved so callers can still
				// link against them; only this one function's incomplete IR is removed.
				ir_.truncateTo(ir_snapshot_before_member);
			} catch (...) {
				FLASH_LOG(Codegen, Error, "Unknown exception while visiting member function in struct ",
						  struct_name);
				ir_.truncateTo(ir_snapshot_before_member);
			}
		}
	}  // End of if-else for local vs global struct

	// Nested classes are always at class scope, not function scope. Clear
	// function context before the shared reachable-struct walker descends.
	current_function_name_ = StringHandle();
	current_function_mangled_name_ = StringHandle();
	return true;
}

void AstToIr::endStructDeclarationCodegen(const StructDeclarationNode& node) {
	assert(!struct_codegen_frame_stack_.empty() && "unbalanced struct codegen frame stack");

	// Generate global storage for static members
	StringHandle static_member_lookup_name = current_struct_name_.isValid()
												 ? current_struct_name_
												 : node.name();
	auto static_member_type_it = getTypesByNameMap().find(static_member_lookup_name);
	if (static_member_type_it != getTypesByNameMap().end()) {
		const TypeInfo* type_info = static_member_type_it->second;

		// Skip if we've already processed this TypeInfo pointer
		// (same struct can be registered under multiple keys in getTypesByNameMap())
		if (processed_type_infos_.count(type_info) > 0) {
			// Already processed in generateStaticMemberDeclarations() or earlier visit
		} else {
			processed_type_infos_.insert(type_info);

			const StructTypeInfo* struct_info = type_info->getStructInfo();
			if (struct_info) {
				for (const auto& static_member : struct_info->static_members) {
					// Build the qualified name for deduplication using type_info->name()
					// This ensures consistency with generateStaticMemberDeclarations() which uses
					// the type name from getTypesByNameMap() iterator (important for template instantiations)
					StringBuilder qualified_name_sb;
					qualified_name_sb.append(StringTable::getStringView(type_info->name())).append("::").append(StringTable::getStringView(static_member.getName()));
					std::string_view qualified_name = qualified_name_sb.commit();
					StringHandle name_handle = StringTable::getOrInternStringHandle(qualified_name);

					// Skip if already emitted
					if (emitted_static_members_.count(name_handle) > 0) {
						continue;
					}
					emitted_static_members_.insert(name_handle);

					GlobalVariableDeclOp op;
					op.type_index = static_member.type_index;
					op.size_in_bits = SizeInBits{static_cast<int>(static_member.size * 8)};
					op.var_name = name_handle;  // Phase 3: Now using StringHandle instead of string_view

					// Check if static member has an initializer
					op.is_initialized = static_member.initializer.has_value();
					if (op.is_initialized) {
						// Evaluate the initializer expression
						ExprResult init_operands = visitExpressionNode(static_member.initializer->as<ExpressionNode>());
						// Convert to raw bytes
						{
							unsigned long long value = 0;
							if (const auto* ull_val = std::get_if<unsigned long long>(&init_operands.value)) {
								value = *ull_val;
							} else if (const auto* d_val = std::get_if<double>(&init_operands.value)) {
								double d = *d_val;
								std::memcpy(&value, &d, sizeof(double));
							}
							size_t byte_count = op.size_in_bits.value / 8;
							for (size_t i = 0; i < byte_count; ++i) {
								op.init_data.push_back(static_cast<char>((value >> (i * 8)) & 0xFF));
							}
						}
					}
					ir_.addInstruction(IrInstruction(IrOpcode::GlobalVariableDecl, std::move(op), Token()));
				}
			}
		}
	}

	const StructCodegenFrame frame = struct_codegen_frame_stack_.back();
	struct_codegen_frame_stack_.pop_back();
	current_function_name_ = frame.saved_enclosing_function;
	current_function_mangled_name_ = frame.saved_enclosing_function_mangled;
	current_struct_name_ = frame.saved_struct_name;
	sema_normalized_current_function_ = frame.saved_sema_normalized;
}

void AstToIr::visitStructDeclarationNode(const StructDeclarationNode& node) {
	if (!beginStructDeclarationCodegen(node)) {
		return;
	}
	for (const auto& nested_class_node : node.nested_classes()) {
		if (!nested_class_node.is<StructDeclarationNode>()) {
			continue;
		}
		FLASH_LOG(Codegen, Debug, "  Visiting nested class");
		visitStructDeclarationNode(nested_class_node.as<StructDeclarationNode>());
	}
	endStructDeclarationCodegen(node);
}

void AstToIr::visitEnumDeclarationNode(const EnumDeclarationNode& node) {
	// Enum declarations themselves don't generate IR - they just define types.
	// The type information is already registered in the global type system.
	// For file/namespace-scope enums, the enumerators are already in gSymbolTable
	// from parsing and persist throughout compilation.
	// For function-local enums (both scoped and unscoped), the parser-inserted
	// symbols were popped when the function scope closed during parsing.
	// Re-insert them into the codegen-local symbol table so identifier lookup
	// can find them.
	//
	// Use the TypeIndex baked into the AST node at parse time (set in
	// parse_enum_declaration immediately after add_enum_type) so we always
	// reference the correct TypeInfo regardless of name collisions between
	// local enums in different functions — getTypesByNameMap() uses emplace which
	// is a no-op on duplicate keys and would return the wrong TypeInfo.
	const TypeIndex type_idx = node.type_index();
	TypeInfo* type_info = tryGetTypeInfoMut(type_idx);
	if (!type_info) {
		FLASH_LOG(Codegen, Debug, "visitEnumDeclarationNode: invalid or missing type_index for '",
				  node.name(), "' (type_index=", type_idx.index(), ") — parser may not have set it");
		return;
	}
	const EnumTypeInfo* enum_info = type_info->getEnumInfo();
	if (!enum_info)
		return;

	if (node.is_scoped()) {
		// For scoped enums (enum class / enum struct): insert the *type name*
		// into the codegen-local symbol table so that generateQualifiedIdentifierIr
		// can find the correct TypeInfo for `Priority::High` without going through
		// getTypesByNameMap() (which would collide when two functions define the same
		// enum class name).
		// symbol_table.insert is a no-op (returns false) for duplicate non-function
		// symbols, so no pre-check is needed — file-scope enums are naturally skipped.
		Token type_token(Token::Type::Identifier, node.name(), 0, 0, 0);
		ASTNode type_node = ASTNode::emplace_node<TypeSpecifierNode>(
			type_info->type_index_.withCategory(TypeCategory::Enum), enum_info->sizeInBits().value, type_token, CVQualifier::None, ReferenceQualifier::None);
		ASTNode decl_node = ASTNode::emplace_node<DeclarationNode>(type_node, type_token);
		symbol_table.insert(node.name(), decl_node);
		return;
	}

		// For unscoped enums: insert each enumerator name into the codegen-local
		// symbol table so bare name lookup (e.g., `Red`) resolves correctly.
		// symbol_table.insert is a no-op for duplicates, so no pre-check needed.
	for (const Enumerator& e : enum_info->enumerators) {
		std::string_view enumerator_name = StringTable::getStringView(e.name);
		Token enumerator_token(Token::Type::Identifier, enumerator_name, 0, 0, 0);
		ASTNode type_node = ASTNode::emplace_node<TypeSpecifierNode>(
			type_info->type_index_.withCategory(TypeCategory::Enum), enum_info->sizeInBits().value, enumerator_token, CVQualifier::None, ReferenceQualifier::None);
		ASTNode decl_node = ASTNode::emplace_node<DeclarationNode>(type_node, enumerator_token);
		symbol_table.insert(enumerator_name, decl_node);
	}
}

// Returns true when all declared constructors are compiler-generated (implicit).
// This is narrower than full C++20 aggregate rules: it does not validate
// access-control, virtual-member, or base-class aggregate constraints.
// It is used only for constructor-path branching in this file.
static bool hasOnlyImplicitConstructors(const StructTypeInfo& si) {
	for (const auto& func : si.member_functions) {
		if (func.is_constructor && func.function_decl.is<ConstructorDeclarationNode>()) {
			if (!func.function_decl.as<ConstructorDeclarationNode>().is_implicit()) {
				return false;
			}
		}
	}
	return true;
}

static bool shouldCallBaseObjectVariant(const StructTypeInfo* target_struct_info) {
	return target_struct_info != nullptr &&
		   !target_struct_info->virtual_bases.empty();
}

void AstToIr::configureMsvcConstructorAbi(FunctionDeclOp& declaration, const StructTypeInfo* record) {
	declaration.returns_this = NameMangling::g_mangling_style == NameMangling::ManglingStyle::MSVC;
	if (NameMangling::usesMsvcMostDerivedConstructorFlag(record)) {
		FunctionParam flag;
		flag.name = StringTable::getOrInternStringHandle(kMsvcMostDerivedConstructorParameter);
		flag.type_index = nativeTypeIndex(TypeCategory::Int);
		flag.size_in_bits = SizeInBits{32};
		const auto position = declaration.is_variadic ? declaration.parameters.begin() : declaration.parameters.end();
		declaration.parameters.insert(position, flag);
	}
}

StringHandle AstToIr::emitMsvcMostDerivedConstructorGuard(const Token& token) {
	const auto id = var_counter.next().var_number;
	const auto run = StringTable::getOrInternStringHandle(StringBuilder().append("__ctor_virtual_bases_").append(id).commit());
	const auto skip = StringTable::getOrInternStringHandle(StringBuilder().append("__ctor_after_virtual_bases_").append(id).commit());
	const auto flag = StringTable::getOrInternStringHandle(kMsvcMostDerivedConstructorParameter);
	CondBranchOp branch{.label_true = run, .label_false = skip, .condition = makeTypedValue(TypeCategory::Int, SizeInBits{32}, flag)};
	ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, std::move(branch), token));
	ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = run}, token));
	return skip;
}

void AstToIr::emitRuntimeDispatchStores(const StructTypeInfo* struct_info, const TypeInfo* struct_type_info, StringHandle struct_name_for_ctor,
	const Token& source_token, VirtualBaseDispatch virtual_bases) {
	if (!struct_info || (!struct_info->has_vtable && struct_info->virtual_bases.empty())) {
		return;
	}

	const TypeIndex most_derived_type = struct_type_info ? struct_type_info->type_index_ : struct_info->own_type_index_.value_or(TypeIndex{});
	if (!most_derived_type.is_valid()) {
		throw InternalError("Runtime virtual-base initialization is missing the most-derived type index");
	}
	const bool include_virtual_base_vptrs = virtual_bases != VirtualBaseDispatch::Exclude;
	const std::vector<VptrSite> vptr_sites = collectPolymorphicVptrSites(*struct_info, struct_name_for_ctor, include_virtual_base_vptrs);
	auto findVptrSite = [&](size_t offset) -> StringHandle {
		for (const VptrSite& site : vptr_sites) {
			if (site.offset == offset) {
				return site.symbol;
			}
		}
		return StringHandle{};
	};

	auto makeVirtualBaseTableSymbol = [](TypeIndex most_derived, TypeIndex source_type, size_t source_offset) {
		return StringTable::getOrInternStringHandle(
			StringBuilder()
				.append("__flashcpp_vbase_table_")
				.append(static_cast<uint64_t>(most_derived.index()))
				.append('_')
				.append(static_cast<uint64_t>(source_type.index()))
				.append('_')
				.append(static_cast<uint64_t>(source_offset))
				.commit());
	};

	auto findMostDerivedVirtualBaseOffset = [](const StructTypeInfo* most_derived, TypeIndex virtual_base_type) -> std::optional<size_t> {
		if (!most_derived) {
			return std::nullopt;
		}
		for (const auto& virtual_base : most_derived->virtual_bases) {
			if (virtual_base.type_index == virtual_base_type) {
				return virtual_base.offset;
			}
		}
		return std::nullopt;
	};

	auto addDispatchStore = [&](int64_t offset,
		StringHandle vtable_symbol,
		StringHandle virtual_base_table_symbol,
		TemplateVector<int32_t, 1> virtual_base_table_offsets) {
		if (offset < 0 || offset > std::numeric_limits<int>::max()) {
			throw InternalError("Runtime dispatch pointer offset exceeds IR range");
		}
		MemberStoreOp dispatch_store;
		dispatch_store.object = StringTable::getOrInternStringHandle("this");
		dispatch_store.member_name = StringTable::getOrInternStringHandle("__runtime_dispatch");
		dispatch_store.offset = static_cast<int>(offset);
		dispatch_store.struct_type_info = struct_type_info;
		dispatch_store.ref_qualifier = CVReferenceQualifier::None;
		dispatch_store.vtable_symbol = vtable_symbol;
		dispatch_store.virtual_base_table_symbol = virtual_base_table_symbol;
		dispatch_store.virtual_base_table_offsets = std::move(virtual_base_table_offsets);
		dispatch_store.value.setType(TypeCategory::Void);
		dispatch_store.value.ir_type = IrType::Void;
		dispatch_store.value.size_in_bits = SizeInBits{64};
		dispatch_store.value.value = static_cast<unsigned long long>(0);
		ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(dispatch_store), source_token));
	};

	auto emitVirtualBaseTable = [&](const StructTypeInfo* source_struct_info, TypeIndex source_type_index, size_t source_offset) {
		if (!source_struct_info || source_struct_info->has_vtable || source_struct_info->virtual_bases.empty()) {
			return;
		}
		if (!source_type_index.is_valid()) {
			source_type_index = source_struct_info->own_type_index_.value_or(TypeIndex{});
		}
		if (!source_type_index.is_valid()) {
			throw InternalError("Virtual-base table initialization is missing the source type index");
		}

		TemplateVector<int32_t, 1> offsets;
		offsets.reserve(source_struct_info->virtual_bases.size());
		for (const auto& virtual_base : source_struct_info->virtual_bases) {
			const std::optional<size_t> absolute_offset = findMostDerivedVirtualBaseOffset(struct_info, virtual_base.type_index);
			if (!absolute_offset.has_value() || *absolute_offset < source_offset) {
				throw InternalError("Virtual-base table initialization cannot resolve a reachable virtual base offset");
			}
			const size_t relative_offset = *absolute_offset - source_offset;
			if (relative_offset > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
				throw InternalError("Virtual-base table offset exceeds 32-bit IR range");
			}
			offsets.push_back(static_cast<int32_t>(relative_offset));
		}

		addDispatchStore(static_cast<int64_t>(source_offset), StringHandle{},
			makeVirtualBaseTableSymbol(most_derived_type, source_type_index, source_offset), std::move(offsets));
	};

	if (struct_info->has_vtable) {
		const StringHandle primary_symbol = findVptrSite(0);
		if (!primary_symbol.isValid()) {
			throw InternalError("Runtime dispatch is missing its primary vtable symbol");
		}
		addDispatchStore(0, primary_symbol, StringHandle{}, {});
	} else {
		emitVirtualBaseTable(struct_info, most_derived_type, 0);
	}

	for (const auto& base : struct_info->base_classes) {
		if (base.is_virtual) {
			continue;
		}
		const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
		const StructTypeInfo* base_struct_info = base_type_info ? base_type_info->getStructInfo() : nullptr;
		if (!base_struct_info || base.offset == 0) {
			continue;
		}
		if (base_struct_info->has_vtable) {
			const StringHandle secondary_symbol = findVptrSite(base.offset);
			if (!secondary_symbol.isValid()) {
				throw InternalError("Runtime dispatch is missing a secondary vtable symbol");
			}
			addDispatchStore(static_cast<int64_t>(base.offset), secondary_symbol, StringHandle{}, {});
		} else {
			emitVirtualBaseTable(base_struct_info, base.type_index, base.offset);
		}
	}

	// Indirect secondary bases are initialized by their own base constructor
	// with that base's vtable. Re-point them at the complete object's copy.
	std::vector<size_t> stored_offsets{0};
	for (const BaseClassSpecifier& base : struct_info->base_classes) {
		if (!base.is_virtual) {
			stored_offsets.push_back(base.offset);
		}
	}
	for (const VptrSite& site : vptr_sites) {
		const bool virtual_base_site = std::ranges::any_of(struct_info->virtual_bases, [&](const BaseClassSpecifier& base) {
			return base.offset == site.offset;
		});
		if (virtual_base_site || std::ranges::find(stored_offsets, site.offset) != stored_offsets.end()) {
			continue;
		}
		addDispatchStore(static_cast<int64_t>(site.offset), site.symbol, StringHandle{}, {});
		stored_offsets.push_back(site.offset);
	}

	if (include_virtual_base_vptrs) {
		StringHandle skip;
		for (const auto& virtual_base : struct_info->virtual_bases) {
			if (virtual_base.offset == 0) {
				continue;
			}
			const TypeInfo* base_type_info = tryGetTypeInfo(virtual_base.type_index);
			const StructTypeInfo* base_struct_info = base_type_info ? base_type_info->getStructInfo() : nullptr;
			if (!base_struct_info || (!base_struct_info->has_vtable && base_struct_info->virtual_bases.empty())) {
				continue;
			}
			if (virtual_bases == VirtualBaseDispatch::MostDerivedOnly && !skip.isValid()) {
				skip = emitMsvcMostDerivedConstructorGuard(source_token);
			}
			if (base_struct_info->has_vtable) {
				const StringHandle secondary_symbol = findVptrSite(virtual_base.offset);
				if (!secondary_symbol.isValid()) {
					throw InternalError("Runtime dispatch is missing a virtual-base vtable symbol");
				}
				addDispatchStore(static_cast<int64_t>(virtual_base.offset), secondary_symbol, StringHandle{}, {});
			} else {
				emitVirtualBaseTable(base_struct_info, virtual_base.type_index, virtual_base.offset);
			}
		}
		if (skip.isValid()) {
			ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = skip}, source_token));
		}
	}
}

void AstToIr::visitConstructorDeclarationNode(const ConstructorDeclarationNode& node) {
	// Deduplication: if this exact constructor node was already emitted (e.g., visited
	// during beginStructDeclarationCodegen AND later re-queued via deferred emission),
	// skip the second visit to avoid duplicate symbol definitions.  Checked before the
	// materialization guard so that non-materialized nodes are also tracked and never
	// visited twice.
	if (!emitted_constructor_nodes_.insert(static_cast<const void*>(&node)).second) {
		return;
	}

	// If no definition and not explicit, check if implicit
	// Implicit constructors might not have a body if trivial, but we must emit the symbol
	// so the linker can find it if referenced.
	// Proceed to generate an empty function body.
	if (!node.is_materialized()) {
		if (!node.is_implicit()) {
			return;
		}
	} else if (!node.is_implicit() &&
		node.ownership_phase() != AstOwnershipPhase::SemaNormalized) {
		throw InternalError("IR constructor root entered code generation before semantic normalization");
	}

	// Phase 16: track whether sema normalized this constructor body.
	sema_normalized_current_function_ = false;
	if (node.is_materialized()) {
		sema_normalized_current_function_ = sema_.hasNormalizedBody(
			static_cast<const void*>(&(*node.get_definition())));
	}

	// Reset the temporary variable counter for each new constructor
	// Constructors are always member functions, so reserve TempVar(1) for 'this'
	var_counter = TempVar(2);

	// Clear global TempVar metadata to prevent stale data from bleeding into this function
	GlobalTempVarMetadataStorage::instance().clear();
	ScopedLocalVarIdReset local_var_id_reset{*this};

	// Set current function name for static local variable mangling
	current_function_name_ = node.name();
	static_local_names_.clear();

	// Create constructor declaration with typed payload
	FunctionDeclOp ctor_decl_op;
	// Prefer the owning TypeInfo name when available. Deferred nested-template
	// constructors can be visited outside their original struct context, where
	// current_struct_name_ may contain only the unqualified nested name.
	std::string_view struct_name_for_ctor = StringTable::getStringView(node.struct_name());
	if (node.owning_type_index().is_valid()) {
		if (const TypeInfo* owner_type_info = tryGetTypeInfo(node.owning_type_index())) {
			struct_name_for_ctor = StringTable::getStringView(owner_type_info->name());
		}
	} else if (current_struct_name_.isValid()) {
		struct_name_for_ctor = StringTable::getStringView(current_struct_name_);
	}
	const TypeInfo* enclosing_type_info = nullptr;
	if (auto enclosing_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(struct_name_for_ctor));
		enclosing_type_it != getTypesByNameMap().end()) {
		enclosing_type_info = enclosing_type_it->second;
	}
	const StructTypeInfo* enclosing_struct_info = enclosing_type_info ? enclosing_type_info->getStructInfo() : nullptr;
	const TypeIndex enclosing_struct_type_index =
		enclosing_type_info ? enclosing_type_info->type_index_ : TypeIndex{};
	// Constructing the class is a member-body emission for it, so its vftable is
	// published and every virtual slot needs an emitted definition.
	if (enclosing_struct_info != nullptr) {
		requestVtableSlotMemberBodies(*enclosing_struct_info);
	}
	auto resolve_ctor_param_type_for_codegen = [&](const DeclarationNode& param_decl) {
		TypeSpecifierNode resolved = param_decl.type_specifier_node();
		if (enclosing_struct_type_index.is_valid()) {
			resolveSelfReferentialType(resolved, enclosing_struct_type_index);
		}
		return resolved;
	};
	const bool has_virtual_bases = enclosing_struct_info != nullptr && !enclosing_struct_info->virtual_bases.empty();
	const bool uses_most_derived_flag = NameMangling::usesMsvcMostDerivedConstructorFlag(enclosing_struct_info);
	const bool emit_split_ctor_variants = has_virtual_bases && !uses_most_derived_flag;
	const auto virtual_base_dispatch = uses_most_derived_flag ? VirtualBaseDispatch::MostDerivedOnly :
		(emit_split_ctor_variants ? VirtualBaseDispatch::Exclude : VirtualBaseDispatch::Include);

	// Extract just the last component of the class name for the constructor function name
	// For "Outer::Inner", we want "Inner" as the function name
	std::string_view ctor_function_name = struct_name_for_ctor;
	std::string_view parent_class_name;	// For mangling - all components except the last
	size_t last_colon = struct_name_for_ctor.rfind("::");
	if (last_colon != std::string_view::npos) {
		ctor_function_name = struct_name_for_ctor.substr(last_colon + 2);  // "Inner"
		parent_class_name = struct_name_for_ctor.substr(0, last_colon);		// "Outer"
	} else {
		parent_class_name = struct_name_for_ctor;  // Not nested, use as-is
	}

	ctor_decl_op.function_name = StringTable::getOrInternStringHandle(ctor_function_name);  // Constructor name (last component)
	ctor_decl_op.struct_name = StringTable::getOrInternStringHandle(struct_name_for_ctor);  // Struct name for member function (fully qualified)
	ctor_decl_op.return_type_index = nativeTypeIndex(TypeCategory::Void);  // Constructors don't have a return type
	ctor_decl_op.return_size_in_bits = SizeInBits{0};  // Size is 0 for void
	ctor_decl_op.return_pointer_depth = PointerDepth{};	// Pointer depth is 0 for void
	ctor_decl_op.linkage = Linkage::CPlusPlus;  // C++ linkage for constructors
	ctor_decl_op.is_variadic = uses_most_derived_flag && node.is_variadic();
	ctor_decl_op.is_inline = node.is_inline() || node.is_implicit() ||
		node.is_constexpr() || node.has_outer_template_bindings();

	const auto ctor_variant = emit_split_ctor_variants ? NameMangling::ConstructorVariant::BaseObject : NameMangling::ConstructorVariant::Complete;
	const auto mangled_ctor = enclosing_type_info != nullptr
		? NameMangling::generateMangledNameForConstructor(*enclosing_type_info, &node, ctor_variant)
		: NameMangling::generateMangledNameForConstructor(ctor_decl_op.struct_name, node.parameter_nodes(), {}, ctor_variant);
	ctor_decl_op.mangled_name = StringTable::getOrInternStringHandle(mangled_ctor);
	current_function_mangled_name_ = ctor_decl_op.mangled_name;

		// Note: 'this' pointer is added implicitly by handleFunctionDecl for all member functions
		// We don't add it here to avoid duplication

		// Add parameter types to constructor declaration
	size_t ctor_unnamed_param_counter = 0;
	std::vector<StringHandle> ctor_param_names;
	ctor_param_names.reserve(node.parameter_nodes().size());
	for (const auto& param : node.parameter_nodes()) {
		const DeclarationNode& param_decl = requireDeclarationNode(param, "ctor decl operands");
		TypeSpecifierNode param_type = resolve_ctor_param_type_for_codegen(param_decl);

		FunctionParam func_param;
		func_param.type_index = param_type.type_index();
		func_param.size_in_bits = SizeInBits{getTypeSpecSizeBits(param_type)};
		func_param.pointer_depth = PointerDepth{static_cast<int>(param_type.runtime_pointer_depth())};

			// Handle empty parameter names (e.g., from defaulted constructors)
		std::string_view param_name = param_decl.identifier_token().value();
		if (param_name.empty()) {
				// For copy/move constructors (first parameter is a reference to same struct type),
				// use "other" as the conventional name. This must match the body generation code
				// that references "other" for memberwise copy operations.
				// Accept ctors with trailing default args (min-required-args <= 1).
			size_t min_required = computeMinRequiredArgs(node.parameter_nodes());
			bool is_copy_or_move_param = ctor_unnamed_param_counter == 0 &&
										 (param_type.is_lvalue_reference() || param_type.is_rvalue_reference()) &&
										 min_required <= 1;

			if (is_copy_or_move_param) {
				func_param.name = StringTable::getOrInternStringHandle("other");
			} else {
				func_param.name = StringTable::getOrInternStringHandle(
					StringBuilder().append("__param_").append(ctor_unnamed_param_counter).commit());
			}
			ctor_unnamed_param_counter++;
		} else {
			func_param.name = StringTable::getOrInternStringHandle(param_name);
		}

		func_param.ref_qualifier = ((param_type.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((param_type.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
		func_param.cv_qualifier = param_type.cv_qualifier();
		ctor_param_names.push_back(func_param.name);
		ctor_decl_op.parameters.push_back(func_param);
	}
	configureMsvcConstructorAbi(ctor_decl_op, enclosing_struct_info);

	auto enterConstructorScope = [&](StringHandle mangled_name) {
		current_function_mangled_name_ = mangled_name;
		symbol_table.enter_scope(ScopeType::Function);
		if (enclosing_struct_info && enclosing_type_info) {
			Token this_token = node.name_token();
			auto this_type = ASTNode::emplace_node<TypeSpecifierNode>(
				enclosing_type_info->type_index_.withCategory(TypeCategory::Struct), 64, this_token, CVQualifier::None, ReferenceQualifier::None);
			this_type.as<TypeSpecifierNode>().add_pointer_level();
			auto this_decl = ASTNode::emplace_node<DeclarationNode>(this_type, this_token);
			symbol_table.insert("this"sv, this_decl);
		}
		for (size_t i = 0; i < node.parameter_nodes().size(); ++i) {
			const DeclarationNode& param_decl =
				requireDeclarationNode(node.parameter_nodes()[i], "ctor param scope insert");
			ASTNode param_for_scope = node.parameter_nodes()[i];
			if (enclosing_struct_type_index.is_valid()) {
				TypeSpecifierNode resolved_param_type = resolve_ctor_param_type_for_codegen(param_decl);
				if (resolved_param_type.type_index() != param_decl.type_specifier_node().type_index()) {
					auto resolved_param_decl = ASTNode::emplace_node<DeclarationNode>(resolved_param_type, param_decl.identifier_token());
					resolved_param_decl.as<DeclarationNode>().copyMetadataFrom(param_decl);
					param_for_scope = resolved_param_decl;
				}
			}
			symbol_table.insert(StringTable::getStringView(ctor_param_names[i]), param_for_scope);
		}
	};

	auto findBaseInitializer = [&](const BaseClassSpecifier& base) -> const BaseInitializer* {
		for (const auto& init : node.base_initializers()) {
			StringHandle base_name_handle = StringTable::getOrInternStringHandle(base.name);
			if (init.getBaseClassName() == base_name_handle) {
				return &init;
			}
			if (const TypeInfo* base_ti = tryGetTypeInfo(base.type_index)) {
				if (base_ti->isTemplateInstantiation() && init.getBaseClassName() == base_ti->baseTemplateName()) {
					return &init;
				}
			}
		}
		return nullptr;
	};

	auto appendForwardedCtorArguments = [&](ConstructorCallOp& ctor_op) {
		for (size_t i = 0; i < node.parameter_nodes().size(); ++i) {
			const DeclarationNode& param_decl = requireDeclarationNode(node.parameter_nodes()[i], "ctor forward args");
			const TypeSpecifierNode& param_type = param_decl.type_specifier_node();
			TypedValue arg;
			arg.type_index = param_type.type_index();
			arg.setType(param_type.type());
			arg.size_in_bits = SizeInBits{getTypeSpecSizeBits(param_type)};
			arg.pointer_depth = PointerDepth{static_cast<int>(param_type.runtime_pointer_depth())};
			arg.ref_qualifier = param_type.reference_qualifier();
			arg.cv_qualifier = param_type.cv_qualifier();
			arg.value = ctor_param_names[i];
			ctor_op.arguments.push_back(std::move(arg));
		}
	};

	bool is_implicit_copy_constructor = false;
	bool is_implicit_move_constructor = false;
	if (node.is_implicit() && node.parameter_nodes().size() == 1) {
		const auto& param_decl = node.parameter_nodes()[0].as<DeclarationNode>();
		const auto& param_type = param_decl.type_specifier_node();
		if (param_type.category() == TypeCategory::Struct) {
			if (param_type.is_rvalue_reference()) {
				is_implicit_move_constructor = true;
			} else if (param_type.is_lvalue_reference()) {
				is_implicit_copy_constructor = true;
			}
		}
	}
	// The source cv exposed by an implicit copy constructor is exactly its
	// referent cv; subobject selection must use the same shape.
	const CVQualifier implicit_copy_source_cv = is_implicit_copy_constructor ? sameTypeConstructorReferentCv(node) : CVQualifier::None;

	const auto selectInitializerConstructor = [&](const StructTypeInfo& target, TypeIndex target_index,
		std::span<const ASTNode> arguments) {
		if (arguments.size() == 1 && arguments.front().is<ExpressionNode>()) {
			if (const ConstructorDeclarationNode* selected = sema_.getPublishedInitializerConstructor(arguments.front());
				selected && resolvedConstructorMatchesTargetType(*selected, target_index)) {
				return selected;
			}
		}
		return resolveCodegenConstructorFromArgs(target, arguments);
	};

	auto emitCompleteVirtualBaseInitializers = [&](LocalVarId owner_flag) {
		for (const auto& virtual_base : enclosing_struct_info->virtual_bases) {
			TypeInfo* base_type_info = tryGetTypeInfoMut(virtual_base.type_index);
			if (!base_type_info) {
				continue;
			}
			StructTypeInfo* base_struct_info = base_type_info->getStructInfo();
			ConstructorCallOp ctor_op;
			ctor_op.object = StringTable::getOrInternStringHandle("this");
			assert(virtual_base.offset <= static_cast<size_t>(std::numeric_limits<int>::max()) && "Base class offset exceeds int range");
			ctor_op.base_class_offset = static_cast<int>(virtual_base.offset);
			ctor_op.call_base_object_variant = shouldCallBaseObjectVariant(base_struct_info);
			if ((is_implicit_copy_constructor || is_implicit_move_constructor) && base_struct_info) {
				const ConstructorDeclarationNode* base_same_type_ctor = nullptr;
				if (const ConstructorDeclarationNode* selected =
						selectImplicitSameTypeConstructor(sema_, *base_struct_info, is_implicit_move_constructor, implicit_copy_source_cv, node.name_token())) {
					base_same_type_ctor = selected;
				} else {
					base_same_type_ctor = ensureSynthesizedBaseConstructor(
						*base_type_info, *base_struct_info, is_implicit_move_constructor);
				}
				if (base_same_type_ctor == nullptr) {
					continue;
				}
				queueConstructorDefinition(*base_type_info, base_same_type_ctor);
				ctor_op.resolved_constructor = base_same_type_ctor;
				ctor_op.source_base_class_offset = static_cast<int>(virtual_base.offset);
				TypedValue other_arg;
				other_arg.type_index = virtual_base.type_index;
				other_arg.setType(TypeCategory::Struct);
				other_arg.size_in_bits = base_struct_info->sizeInBits();
				other_arg.value = StringTable::getOrInternStringHandle("other");
				other_arg.ref_qualifier = is_implicit_copy_constructor ? ReferenceQualifier::LValueReference : ReferenceQualifier::RValueReference;
				other_arg.cv_qualifier = implicit_copy_source_cv;
				ctor_op.arguments.push_back(std::move(other_arg));
				finalizeConstructorCallOp(ctor_op, *base_struct_info, node.name_token());
				emitTrackedSubobjectConstruction(std::move(ctor_op), *base_type_info, owner_flag, ConstructorSubobject::Base, node.name_token());
			} else if (const BaseInitializer* base_init = findBaseInitializer(virtual_base)) {
				if (!base_struct_info) {
					throw InternalError("Internal error: struct info not found for virtual base class");
				}
				const ConstructorDeclarationNode* resolved_ctor =
					selectInitializerConstructor(*base_struct_info, virtual_base.type_index, base_init->arguments);
				appendConstructorCallArguments(ctor_op, resolved_ctor, base_init->arguments, node.name_token(), base_init);
				finalizeConstructorCallOp(ctor_op, *base_struct_info, node.name_token());
				emitTrackedSubobjectConstruction(std::move(ctor_op), *base_type_info, owner_flag, ConstructorSubobject::Base, node.name_token());
			} else if (base_struct_info && (base_struct_info->hasAnyConstructor() || base_struct_info->implicit_default_constructor.exists)) {
				fillInDefaultConstructorArguments(ctor_op, *base_struct_info);
				finalizeConstructorCallOp(ctor_op, *base_struct_info, node.name_token());
				emitTrackedSubobjectConstruction(std::move(ctor_op), *base_type_info, owner_flag, ConstructorSubobject::Base, node.name_token());
			}
		}
	};

	if (emit_split_ctor_variants && enclosing_struct_info) {
		FunctionDeclOp complete_ctor_decl_op = ctor_decl_op;
		complete_ctor_decl_op.mangled_name = StringTable::getOrInternStringHandle(
			NameMangling::generateMangledNameFromNode(node, {}, NameMangling::ConstructorVariant::Complete));
		if (generated_function_names_.count(complete_ctor_decl_op.mangled_name) == 0) {
			generated_function_names_.insert(complete_ctor_decl_op.mangled_name);
			StringHandle complete_ctor_mangled_name = complete_ctor_decl_op.mangled_name;
			ir_.addInstruction(IrInstruction(IrOpcode::FunctionDecl, std::move(complete_ctor_decl_op), node.name_token()));
			enterConstructorScope(complete_ctor_mangled_name);

			if (node.delegating_initializer().has_value()) {
				const auto& delegating_init = node.delegating_initializer().value();
				ConstructorCallOp ctor_op;
				ctor_op.object = StringTable::getOrInternStringHandle("this");
				const ConstructorDeclarationNode* resolved_ctor =
					selectInitializerConstructor(*enclosing_struct_info, enclosing_struct_type_index, delegating_init.arguments);
				appendConstructorCallArguments(ctor_op, resolved_ctor, delegating_init.arguments, node.name_token(), &delegating_init);
				finalizeConstructorCallOp(ctor_op, *enclosing_struct_info, node.name_token());
				ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), node.name_token()));
				emitVoidReturn(node.name_token());
				symbol_table.exit_scope();
			} else {
				const auto complete_owner_flag = trackConstructorObject(node.name_token());
				emitCompleteVirtualBaseInitializers(complete_owner_flag);

				ConstructorCallOp base_object_ctor_op;
				base_object_ctor_op.object = StringTable::getOrInternStringHandle("this");
				base_object_ctor_op.resolved_constructor = &node;
				base_object_ctor_op.call_base_object_variant = true;
				appendForwardedCtorArguments(base_object_ctor_op);
				finalizeConstructorCallOp(base_object_ctor_op, *enclosing_struct_info, node.name_token());
				ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(base_object_ctor_op), node.name_token()));
				emitRuntimeDispatchStores(enclosing_struct_info, enclosing_type_info, StringTable::getOrInternStringHandle(struct_name_for_ctor),
					node.name_token(), VirtualBaseDispatch::Include);
				finishTrackedConstructor(complete_owner_flag, node.name_token());
				symbol_table.exit_scope();
			}
		}
	}

	// Skip duplicate constructor definitions (e.g. when a static member call queues all struct members)
	if (generated_function_names_.count(ctor_decl_op.mangled_name) > 0) {
		FLASH_LOG(Codegen, Debug, "Skipping duplicate constructor definition: ", StringTable::getStringView(ctor_decl_op.mangled_name));
		return;
	}
	generated_function_names_.insert(ctor_decl_op.mangled_name);

	StringHandle base_ctor_mangled_name = ctor_decl_op.mangled_name;
	ir_.addInstruction(IrInstruction(IrOpcode::FunctionDecl, std::move(ctor_decl_op), node.name_token()));

	enterConstructorScope(base_ctor_mangled_name);

	// C++11 Delegating constructor: if present, ONLY call the target constructor
	// No base class or member initialization should happen
	if (node.delegating_initializer().has_value()) {
		const auto& delegating_init = node.delegating_initializer().value();
		if (!enclosing_struct_info) {
			throw InternalError(std::string(StringBuilder()
												.append("Internal error: struct info not found in type map for delegating constructor '")
												.append(struct_name_for_ctor)
												.append("'")
												.append(formatTokenLocationSuffix(node.name_token()))
												.commit()));
		}

		// Build constructor call: StructName::StructName(this, args...)
		ConstructorCallOp ctor_op;
		ctor_op.object = StringTable::getOrInternStringHandle("this");
		const ConstructorDeclarationNode* resolved_ctor =
			selectInitializerConstructor(*enclosing_struct_info, enclosing_struct_type_index, delegating_init.arguments);
		appendConstructorCallArguments(ctor_op, resolved_ctor, delegating_init.arguments, node.name_token(), &delegating_init);
		ctor_op.call_base_object_variant = emit_split_ctor_variants;
		ctor_op.forwards_msvc_most_derived = uses_most_derived_flag;
		finalizeConstructorCallOp(ctor_op, *enclosing_struct_info, node.name_token());

		ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), node.name_token()));

		// Delegating constructors don't execute the body or initialize members
		// Just return
		emitVoidReturn(node.name_token());
		symbol_table.exit_scope();
		return;
	}

	const auto owner_flag = trackConstructorObject(node.name_token());
	if (uses_most_derived_flag) {
		const auto skip = emitMsvcMostDerivedConstructorGuard(node.name_token());
		emitCompleteVirtualBaseInitializers(owner_flag);
		ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = skip}, node.name_token()));
	}

	// C++ construction order:
	// 1. Base class constructors (in declaration order)
	// 2. Member variables (in declaration order)
	// 3. Constructor body

	// Look up the struct type to get base class and member information
	// Use struct_name_for_ctor (fully qualified) instead of node.struct_name()
	auto struct_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(struct_name_for_ctor));
	if (struct_type_it != getTypesByNameMap().end()) {
		const TypeInfo* struct_type_info = struct_type_it->second;
		const StructTypeInfo* struct_info = struct_type_info->getStructInfo();

		if (struct_info) {
			// Step 1: Call base class constructors (in declaration order)
			for (const auto& base : struct_info->base_classes) {
				if (has_virtual_bases && base.is_virtual) {
					continue;
				}
				const BaseInitializer* base_init = findBaseInitializer(base);

				// Get base class type info
				const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
				if (!base_type_info) {
					continue;  // Invalid base type index
				}
				const StructTypeInfo* base_struct_info = base_type_info->getStructInfo();

				// Build constructor call: Base::Base(this, args...)
				ConstructorCallOp ctor_op;
				ctor_op.object = StringTable::getOrInternStringHandle("this");
				// For multiple inheritance, the 'this' pointer must be adjusted to point to the base subobject
				assert(base.offset <= static_cast<size_t>(std::numeric_limits<int>::max()) && "Base class offset exceeds int range");
				ctor_op.base_class_offset = static_cast<int>(base.offset);
				ctor_op.call_base_object_variant = shouldCallBaseObjectVariant(base_struct_info);

				if (base_init) {
					if (!base_struct_info) {
						throw InternalError(std::string(StringBuilder()
													.append("Internal error: struct info not found for base class '")
													.append(StringTable::getStringView(base_type_info->name()))
													.append("'")
													.append(formatTokenLocationSuffix(node.name_token()))
													.commit()));
					}
					const ConstructorDeclarationNode* resolved_ctor =
						selectInitializerConstructor(*base_struct_info, base.type_index, base_init->arguments);

					// C++20 aggregate: base has no user-declared constructors and no direct
					// data members, but has its own base class(es).  Forward the arguments
					// through to the first inner base whose constructor accepts them.
					bool handled_as_aggregate_base = false;
					if (!resolved_ctor &&
						base_struct_info->members.empty() &&
						!base_struct_info->base_classes.empty() &&
						!base_init->arguments.empty()) {
						if (hasOnlyImplicitConstructors(*base_struct_info)) {
							for (const auto& inner_base : base_struct_info->base_classes) {
								const TypeInfo* inner_type_info = tryGetTypeInfo(inner_base.type_index);
								if (!inner_type_info) {
									continue;
								}
								const StructTypeInfo* inner_struct_info = inner_type_info->getStructInfo();
								if (!inner_struct_info) {
									continue;
								}
								const ConstructorDeclarationNode* inner_ctor =
									selectInitializerConstructor(*inner_struct_info, inner_base.type_index, base_init->arguments);
								if (!inner_ctor) {
									continue;
								}
								// Aggregate initialization constructs the inner base directly. The
								// middle aggregate's implicit default constructor may be deleted
								// precisely because that base has no default constructor, so it is
								// not a separate construction step.
								const size_t combined_offset = base.offset + inner_base.offset;
								assert(combined_offset <= static_cast<size_t>(std::numeric_limits<int>::max()) && "Combined base class offset exceeds int range");
								ConstructorCallOp inner_ctor_op;
								inner_ctor_op.object = StringTable::getOrInternStringHandle("this");
								inner_ctor_op.base_class_offset = static_cast<int>(combined_offset);
								inner_ctor_op.call_base_object_variant = shouldCallBaseObjectVariant(inner_struct_info);
								inner_ctor_op.resolved_constructor = inner_ctor;
								appendConstructorCallArguments(inner_ctor_op, inner_ctor, base_init->arguments, node.name_token(), base_init);
								finalizeConstructorCallOp(inner_ctor_op, *inner_struct_info, node.name_token());
								emitTrackedSubobjectConstruction(std::move(inner_ctor_op), *inner_type_info, owner_flag, ConstructorSubobject::Base, node.name_token());
								handled_as_aggregate_base = true;
								break;
							}
						}
					}

					if (!handled_as_aggregate_base) {
						appendConstructorCallArguments(ctor_op, resolved_ctor, base_init->arguments, node.name_token(), base_init);
						finalizeConstructorCallOp(ctor_op, *base_struct_info, node.name_token());
						// If there's an explicit initializer, generate the constructor call
						emitTrackedSubobjectConstruction(std::move(ctor_op), *base_type_info, owner_flag, ConstructorSubobject::Base, node.name_token());
					}
				}
				// If no explicit initializer and this is NOT an implicit copy/move constructor,
				// call default constructor (no args)
				// For implicit copy/move constructors, the base constructor call is generated
				// in the implicit constructor generation code below
				// Note: implicit DEFAULT constructors (0 params) SHOULD call base default constructors
				else {
					bool is_implicit_default_ctor = node.is_implicit() && node.parameter_nodes().size() == 0;
					if (!node.is_implicit() || is_implicit_default_ctor) {
						// Only call base default constructor if the base class actually has constructors
						// This avoids link errors when inheriting from classes without constructors
						if (base_struct_info &&
							((base_struct_info->findDefaultConstructor() != nullptr &&
							  !base_struct_info->isDefaultConstructorDeleted()) ||
							 (base_struct_info->implicit_default_constructor.exists &&
							  !base_struct_info->implicit_default_constructor.is_deleted))) {
							const std::span<const ASTNode> no_arguments;
							ctor_op.resolved_constructor =
								resolveCodegenConstructorFromArgs(*base_struct_info, no_arguments);
							if (ctor_op.resolved_constructor == nullptr &&
								base_struct_info->implicit_default_constructor.requires_synthetic_ir &&
								!base_struct_info->implicit_default_constructor.is_deleted) {
								fillInDefaultConstructorArguments(ctor_op, *base_struct_info);
							}
							finalizeConstructorCallOp(ctor_op, *base_struct_info, node.name_token());
							emitTrackedSubobjectConstruction(std::move(ctor_op), *base_type_info, owner_flag, ConstructorSubobject::Base, node.name_token());
						}
					}
				}
			}

			// Step 1.5: Initialize vptr if this class has virtual functions
			// This must happen after base constructor calls (which set up base vptr)
			// but before member initialization
			if (!(node.is_implicit() && (is_implicit_copy_constructor || is_implicit_move_constructor))) {
				emitRuntimeDispatchStores(struct_info, struct_type_info, StringTable::getOrInternStringHandle(struct_name_for_ctor),
					node.name_token(), virtual_base_dispatch);
			}
		}
	}

	// Step 2: Generate IR for member initializers (executed before constructor body)
	// Look up the struct type to get member information
	// Use struct_name_for_ctor (fully qualified) instead of node.struct_name()
	struct_type_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(struct_name_for_ctor));
	if (struct_type_it != getTypesByNameMap().end()) {
		const TypeInfo* struct_type_info = struct_type_it->second;
		const StructTypeInfo* struct_info = struct_type_info->getStructInfo();

		if (struct_info) {
			// If this is an implicit constructor, generate appropriate initialization
			if (node.is_implicit()) {
				// Check if this is a copy or move constructor (has one parameter that is a reference)
				if (is_implicit_copy_constructor || is_implicit_move_constructor) {
					// Implicit copy/move constructor: call base class copy/move constructors first, then memberwise copy/move from 'other' to 'this'

					// Step 1: Call base class copy/move constructors (in declaration order)
					for (const auto& base : struct_info->base_classes) {
						if (has_virtual_bases && base.is_virtual) {
							continue;
						}
						// Get base class type info
						TypeInfo* base_type_info = tryGetTypeInfoMut(base.type_index);
						if (!base_type_info) {
							continue;  // Invalid base type index
						}

						StructTypeInfo* base_struct_info = base_type_info->getStructInfo();
						if (!base_struct_info) {
							continue;
						}

						// Build constructor call: Base::Base(this, other)
						// For copy constructors, pass 'other' as the copy source (cast to base class reference)
						// For move constructors, pass 'other' as the move source
						ConstructorCallOp ctor_op;
						ctor_op.object = StringTable::getOrInternStringHandle("this");
						const ConstructorDeclarationNode* base_same_type_ctor = nullptr;
						if (const ConstructorDeclarationNode* selected =
								selectImplicitSameTypeConstructor(sema_, *base_struct_info, is_implicit_move_constructor, implicit_copy_source_cv, node.name_token())) {
							base_same_type_ctor = selected;
						} else {
							base_same_type_ctor = ensureSynthesizedBaseConstructor(
								*base_type_info, *base_struct_info, is_implicit_move_constructor);
						}
						if (base_same_type_ctor == nullptr) {
							continue;
						}
						queueConstructorDefinition(*base_type_info, base_same_type_ctor);
						ctor_op.resolved_constructor = base_same_type_ctor;
						// For multiple inheritance, the 'this' pointer must be adjusted to point to the base subobject
						assert(base.offset <= static_cast<size_t>(std::numeric_limits<int>::max()) && "Base class offset exceeds int range");
						ctor_op.base_class_offset = static_cast<int>(base.offset);
						ctor_op.source_base_class_offset = static_cast<int>(base.offset);
						ctor_op.call_base_object_variant = shouldCallBaseObjectVariant(base_struct_info);
						// Add 'other' parameter for copy/move constructor
						// IMPORTANT: Use BASE CLASS type_index, not derived class, for proper name mangling
						TypedValue other_arg;
						other_arg.setType(TypeCategory::Struct);	 // Parameter type (struct reference)
						other_arg.ir_type = IrType::Struct;
						other_arg.size_in_bits = SizeInBits{static_cast<int>(base_type_info->getStructInfo() ? base_type_info->getStructInfo()->sizeInBits().value : struct_info->sizeInBits().value)};
						other_arg.value = StringTable::getOrInternStringHandle("other");	 // Parameter value ('other' object)
						other_arg.type_index = base.type_index;	// Use BASE class type index for proper mangling
						if (is_implicit_copy_constructor) {
							other_arg.ref_qualifier = ReferenceQualifier::LValueReference;  // Copy ctor takes lvalue reference
							other_arg.cv_qualifier = implicit_copy_source_cv;
						} else if (is_implicit_move_constructor) {
							other_arg.ref_qualifier = ReferenceQualifier::RValueReference;  // Move ctor takes rvalue reference
						}
						ctor_op.arguments.push_back(std::move(other_arg));
						finalizeConstructorCallOp(ctor_op, *base_struct_info, node.name_token());
						emitTrackedSubobjectConstruction(std::move(ctor_op), *base_type_info, owner_flag, ConstructorSubobject::Base, node.name_token());
					}

					if (struct_info->is_union) {
						emitUnionObjectRepresentationCopy(
							*struct_info,
							StringTable::getOrInternStringHandle("other"sv),
							StringTable::getOrInternStringHandle("this"sv),
							node.name_token());
					} else {
						// Step 2: Memberwise copy/move from 'other' to 'this'
						for (const auto& member : struct_info->members) {
							if (member.type_index.category() == TypeCategory::Struct) {
								const TypeInfo* member_type_info = tryGetTypeInfo(member.type_index);
								const StructTypeInfo* member_struct_info = member_type_info ? member_type_info->getStructInfo() : nullptr;
								if (member_struct_info && selectImplicitSameTypeConstructor(sema_, *member_struct_info, is_implicit_move_constructor,
									implicit_copy_source_cv, node.name_token()) != nullptr) {
									TempVar member_source_addr = var_counter.next();
									AddressOfMemberOp addr_member_op;
									addr_member_op.result = member_source_addr;
									addr_member_op.base_object = StringTable::getOrInternStringHandle("other"sv);
									addr_member_op.member_offset = static_cast<int>(member.offset);
									addr_member_op.member_type_index = member.type_index;
									addr_member_op.member_size_in_bits = static_cast<int>(member.size * 8);
									ir_.addInstruction(IrInstruction(IrOpcode::AddressOfMember, std::move(addr_member_op), node.name_token()));

									ConstructorCallOp ctor_op;
									ctor_op.object = StringTable::getOrInternStringHandle("this");
									if (const ConstructorDeclarationNode* member_same_type_ctor =
											selectImplicitSameTypeConstructor(sema_, *member_struct_info, is_implicit_move_constructor, implicit_copy_source_cv, node.name_token())) {
										queueConstructorDefinition(*member_type_info, member_same_type_ctor);
										ctor_op.resolved_constructor = member_same_type_ctor;
									}
									assert(member.offset <= static_cast<size_t>(std::numeric_limits<int>::max()) && "Member offset exceeds int range");
									ctor_op.base_class_offset = static_cast<int>(member.offset);

									TypedValue other_arg;
									other_arg.setType(TypeCategory::Struct);
									other_arg.ir_type = IrType::Struct;
									other_arg.size_in_bits = SizeInBits{static_cast<int>(member.size * 8)};
									other_arg.value = member_source_addr;
									other_arg.type_index = member.type_index;
									if (is_implicit_copy_constructor) {
										other_arg.ref_qualifier = ReferenceQualifier::LValueReference;
										other_arg.cv_qualifier = implicit_copy_source_cv;
									} else {
										other_arg.ref_qualifier = ReferenceQualifier::RValueReference;
									}
									ctor_op.arguments.push_back(std::move(other_arg));
									finalizeConstructorCallOp(ctor_op, *member_struct_info, node.name_token());
									emitTrackedSubobjectConstruction(std::move(ctor_op), *member_type_info, owner_flag, ConstructorSubobject::Member, node.name_token());
									continue;
								}
							}

							// First, load the member from 'other'
							TempVar member_value = var_counter.next();
							const CVReferenceQualifier member_ref_qualifier =
								member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference
								: member.is_reference() ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None;
							MemberLoadOp member_load;
							member_load.result.value = member_value;
							member_load.result.setType(member.type_index.category());
							member_load.result.size_in_bits = SizeInBits{static_cast<int>(member.size * 8)};
							member_load.object = StringTable::getOrInternStringHandle("other"sv);  // Load from 'other' parameter
							member_load.member_name = member.getName();
							member_load.offset = static_cast<int>(member.offset);
							member_load.ref_qualifier = member_ref_qualifier;
							member_load.struct_type_info = nullptr;

							ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(member_load), node.name_token()));

							// Then, store the member to 'this'
							// Format: [member_type, member_size, object_name, member_name, offset, value]
							MemberStoreOp member_store;
							member_store.value.setType(member.type_index.category());
							member_store.value.size_in_bits = SizeInBits{static_cast<int>(member.size * 8)};
							member_store.value.value = member_value;
							member_store.object = StringTable::getOrInternStringHandle("this"sv);
							member_store.member_name = member.getName();
							member_store.offset = static_cast<int>(member.offset);
							member_store.ref_qualifier = member_ref_qualifier;
							member_store.struct_type_info = nullptr;

							ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(member_store), node.name_token()));
						}
					}
					emitRuntimeDispatchStores(struct_info, struct_type_info, StringTable::getOrInternStringHandle(struct_name_for_ctor),
						node.name_token(), virtual_base_dispatch);
				} else {
					// Implicit default constructor: use default member initializers or zero-initialize

					// C++20 [class.default.ctor]/2: the implicitly-declared default constructor is
					// defined as deleted if any non-static data member of class type M has a
					// user-declared constructor but no default constructor.
					// In that case skip generating the body entirely — the function is effectively deleted.
					const bool is_implicitly_deleted =
						struct_info->implicit_default_constructor.is_finalized &&
						struct_info->implicit_default_constructor.is_deleted;

					if (!is_implicitly_deleted) {

						// Step 1: Handle bitfield members - combine into single per-unit stores
						{
							std::unordered_map<size_t, unsigned long long> combined_bitfield_values;
							std::unordered_set<size_t> bitfield_offsets;
							for (const auto& member : struct_info->members) {
								if (!struct_info->isPotentiallyConstructedByDefaultConstructor(member)) {
									continue;
								}
								if (member.bitfield_width.has_value()) {
									bitfield_offsets.insert(member.offset);
									unsigned long long val = 0;
									if (member.default_initializer.has_value()) {
										ConstExpr::EvaluationContext ctx = makeEvalContext(gSymbolTable);
										auto eval_result = ConstExpr::Evaluator::evaluate(*member.default_initializer, ctx);
										if (eval_result.success()) {
											if (const auto* ull_val = std::get_if<unsigned long long>(&eval_result.value)) {
												val = *ull_val;
											} else if (const auto* ll_val = std::get_if<long long>(&eval_result.value)) {
												val = static_cast<unsigned long long>(*ll_val);
											} else if (const auto* b_val = std::get_if<bool>(&eval_result.value)) {
												val = *b_val ? 1ULL : 0ULL;
											}
										}
									}
									size_t width = *member.bitfield_width;
									unsigned long long mask = (width < 64) ? ((1ULL << width) - 1) : ~0ULL;
									combined_bitfield_values[member.offset] |= ((val & mask) << member.bitfield_bit_offset);
								}
							}
							for (auto offset : bitfield_offsets) {
								for (const auto& member : struct_info->members) {
									if (member.offset == offset && member.bitfield_width.has_value() &&
										struct_info->isPotentiallyConstructedByDefaultConstructor(member)) {
										MemberStoreOp combined_store;
										combined_store.value.setType(member.type_index.category());
										combined_store.value.size_in_bits = SizeInBits{static_cast<int>(member.size * 8)};
										combined_store.value.value = combined_bitfield_values[offset];
										combined_store.object = StringTable::getOrInternStringHandle("this");
										combined_store.member_name = member.getName();
										combined_store.offset = static_cast<int>(offset);
										combined_store.ref_qualifier = CVReferenceQualifier::None;
										combined_store.struct_type_info = nullptr;
										ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(combined_store), node.name_token()));
										break;
									}
								}
							}
						}

						// Step 2: Handle non-bitfield members
						for (size_t member_index = 0; member_index < struct_info->members.size(); ++member_index) {
							const StructMember& member = struct_info->members[member_index];
							if (member.bitfield_width.has_value())
								continue; // handled above
							if (!struct_info->isPotentiallyConstructedByDefaultConstructor(member)) {
								continue;
							}

							// Generate MemberStore IR to initialize the member
							// Format: [member_type, member_size, object_name, member_name, offset, value]
							// Determine the initial value
							IrValue member_value;
							// Check if member has a default initializer (C++11 feature)
							if (member.default_initializer.has_value()) {
								const ASTNode& init_node = member.default_initializer.value();
								if (member.is_reference() && initializerBindsTemporary(init_node)) {
									throwReferenceMemberBindsTemporary();
								}
								if (init_node.has_value() && init_node.is<ExpressionNode>()) {
									// Use the default member initializer. This implicit constructor body is
									// the one ODR-used for a default member initializer; convert to the
									// member type before the store. The synthetic default-constructor
									// plan is a separate emission path.
									ExprResult init_operands = visitExpressionNode(init_node.as<ExpressionNode>(),
										member.is_reference() ? ExpressionContext::ReferenceBinding : ExpressionContext::Load);
									init_operands = convertAggregateMemberInitializer(member, init_operands, node.name_token());
									// Extract just the value (third element of init_operands)
									if (const auto* temp_var = std::get_if<TempVar>(&init_operands.value)) {
										member_value = *temp_var;
									} else if (const auto* ull_val = std::get_if<unsigned long long>(&init_operands.value)) {
										member_value = *ull_val;
									} else if (const auto* d_val = std::get_if<double>(&init_operands.value)) {
										member_value = *d_val;
									} else if (const auto* string = std::get_if<StringHandle>(&init_operands.value)) {
										member_value = *string;
									} else {
										throw InternalError(std::string("Could not extract the value from init_operands for ") + std::string(struct_info->getName().view()) + std::string(".") + std::string(member.getName().view()));
									}
								} else if (init_node.has_value() && init_node.is<InitializerListNode>()) {
									// Handle brace initializers like `B b1 = { .a = 1 };`
									const InitializerListNode& init_list = init_node.as<InitializerListNode>();
									const auto& initializers = init_list.initializers();

									if (member.is_array && !member.array_dimensions.empty()) {
										const size_t declared_count = member.array_dimensions[0];
										const size_t element_size = declared_count > 0 ? member.size / declared_count : member.size;
										const bool elem_is_fp = isFloatingPointType(member.memberType());

										for (size_t i = 0; i < declared_count; ++i) {
											IrValue elem_val = elem_is_fp ? IrValue{0.0} : IrValue{0ULL};
											if (i < initializers.size() && initializers[i].is<ExpressionNode>()) {
												ExprResult elem_op = visitExpressionNode(initializers[i].as<ExpressionNode>());
												if (const auto* tmp = std::get_if<TempVar>(&elem_op.value)) {
													elem_val = *tmp;
												} else if (const auto* ull = std::get_if<unsigned long long>(&elem_op.value)) {
													elem_val = *ull;
												} else if (const auto* dbl = std::get_if<double>(&elem_op.value)) {
													elem_val = *dbl;
												} else if (const auto* sh = std::get_if<StringHandle>(&elem_op.value)) {
													elem_val = *sh;
												}
											}
											MemberStoreOp elem_store;
											elem_store.value.setType(member.memberType());
											assert(element_size * 8 <= static_cast<size_t>(std::numeric_limits<int>::max()));
											elem_store.value.size_in_bits = SizeInBits{static_cast<int>(element_size * 8)};
											elem_store.value.value = elem_val;
											elem_store.object = StringTable::getOrInternStringHandle("this");
											elem_store.member_name = member.getName();
											assert(member.offset + i * element_size <= static_cast<size_t>(std::numeric_limits<int>::max()));
											elem_store.offset = static_cast<int>(member.offset + i * element_size);
											elem_store.ref_qualifier = CVReferenceQualifier::None;
											elem_store.struct_type_info = nullptr;
											ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(elem_store), node.name_token()));
										}
										continue;
									}

									// A class-type member with a brace initializer is its own aggregate: base
									// subobjects and members are initialized in declaration order with their layout
									// offsets, exactly as local and namespace-scope aggregate initialization does.
									// Delegate instead of mapping clauses onto member indexes here, which would
									// skip base subobjects and shift every following clause.
									const TypeInfo* member_type_info = tryGetTypeInfo(member.type_index);
									const StructTypeInfo* member_struct_info = member_type_info != nullptr ? member_type_info->getStructInfo() : nullptr;
									if (member_struct_info == nullptr) {
										// A dependent brace initializer can survive on a non-class member.
										const std::span<const ASTNode> elements = init_list.initializers();
										if (elements.empty()) {
											member_value = isFloatingPointType(member.memberType()) ? IrValue{0.0} : IrValue{0ULL};
										} else if (elements.size() == 1 && elements[0].is<ExpressionNode>()) {
											ExprResult init_operands = visitExpressionNode(elements[0].as<ExpressionNode>());
											if (const auto* temp_var = std::get_if<TempVar>(&init_operands.value)) {
												member_value = *temp_var;
											} else if (const auto* ull_val = std::get_if<unsigned long long>(&init_operands.value)) {
												member_value = *ull_val;
											} else if (const auto* d_val = std::get_if<double>(&init_operands.value)) {
												member_value = *d_val;
											} else if (const auto* string = std::get_if<StringHandle>(&init_operands.value)) {
												member_value = *string;
											} else {
												throw InternalError("Could not extract a dependent default-member initializer value");
											}
										} else {
											throw InternalError("Non-class default-member initializer has an unsupported clause list");
										}
									} else if (!member_struct_info->isAggregate()) {
										// A non-aggregate class member consumes the list through a constructor.
										const ConstructorDeclarationNode* resolved_ctor = init_list.resolved_constructor();
										if (resolved_ctor == nullptr) {
											resolved_ctor = resolveCodegenConstructorFromArgs(*member_struct_info, init_list.initializers());
										}
										if (resolved_ctor == nullptr) {
											throw InternalError("No matching constructor for class-type default-member initializer");
										}
										ConstructorCallOp ctor_op;
										ctor_op.object = StringTable::getOrInternStringHandle("this");
										ctor_op.is_heap_allocated = false;
										ctor_op.base_class_offset = static_cast<int>(member.offset);
										appendConstructorCallArguments(ctor_op, resolved_ctor, init_list.initializers(), node.name_token(), &init_list);
										finalizeConstructorCallOp(ctor_op, *member_struct_info, node.name_token());
										emitTrackedSubobjectConstruction(std::move(ctor_op), *member_type_info, owner_flag, ConstructorSubobject::Member, node.name_token());
										continue;
									} else {
										generateNestedMemberStores(*member_struct_info, init_list, StringTable::getOrInternStringHandle("this"),
											static_cast<int>(member.offset), false, node.name_token());
										continue;
									}
								} else {
									// Default initializer exists but isn't an expression, zero-initialize
									if (member.type_index.category() == TypeCategory::Int || member.type_index.category() == TypeCategory::Long ||
										member.type_index.category() == TypeCategory::Short || member.type_index.category() == TypeCategory::Char) {
										member_value = 0ULL;	 // Zero for integer types
									} else if (member.type_index.category() == TypeCategory::Float || member.type_index.category() == TypeCategory::Double) {
										member_value = 0.0;	// Zero for floating-point types
									} else if (member.type_index.category() == TypeCategory::Bool) {
										member_value = 0ULL;	 // False for bool (0)
									} else {
										member_value = 0ULL;	 // Default to zero
									}
								}
							} else {
								// Check if this is a struct type with a constructor
								bool is_struct_with_constructor = false;
								if (member.type_index.category() == TypeCategory::Struct) {
									const TypeInfo* member_type_info = tryGetTypeInfo(member.type_index);
									if (member_type_info && member_type_info->getStructInfo() &&
										((member_type_info->getStructInfo()->findDefaultConstructor() != nullptr &&
										  !member_type_info->getStructInfo()->isDefaultConstructorDeleted()) ||
										 (member_type_info->getStructInfo()->implicit_default_constructor.exists &&
										  !member_type_info->getStructInfo()->implicit_default_constructor.is_deleted))) {
										is_struct_with_constructor = true;
									}
								}

								if (is_struct_with_constructor) {
									// Call the nested struct's default constructor instead of zero-initializing
									const TypeInfo& member_type_info = getTypeInfo(member.type_index);
									const ImplicitDefaultMemberInitialization* semantic_initialization = nullptr;
									for (const auto& initialization : struct_info->implicit_default_constructor.member_initializers) {
										if (initialization.member_index == member_index &&
											initialization.kind == ImplicitDefaultMemberInitializationKind::DefaultConstructor) {
											semantic_initialization = &initialization;
											break;
										}
									}
									const size_t element_count = semantic_initialization
										? semantic_initialization->element_count
										: 1;
									const size_t element_stride = semantic_initialization
										? semantic_initialization->element_stride
										: member.size;
									for (size_t element_index = 0; element_index < element_count; ++element_index) {
										const size_t element_offset = member.offset + element_index * element_stride;
										assert(element_offset <= static_cast<size_t>(std::numeric_limits<int>::max()) &&
											"Member offset exceeds int range");
										ConstructorCallOp ctor_op;
										ctor_op.object = StringTable::getOrInternStringHandle("this");
										ctor_op.base_class_offset = static_cast<int>(element_offset);
										fillInDefaultConstructorArguments(ctor_op, *member_type_info.getStructInfo());
										finalizeConstructorCallOp(ctor_op, *member_type_info.getStructInfo(), node.name_token());
										emitTrackedSubobjectConstruction(std::move(ctor_op), member_type_info, owner_flag, ConstructorSubobject::Member,
											node.name_token());
									}
									continue;  // Skip the MemberStore since constructor handles initialization
								} else {
									// Zero-initialize based on type
									if (member.type_index.category() == TypeCategory::Int || member.type_index.category() == TypeCategory::Long ||
										member.type_index.category() == TypeCategory::Short || member.type_index.category() == TypeCategory::Char) {
										member_value = 0ULL;	 // Zero for integer types
									} else if (member.type_index.category() == TypeCategory::Float || member.type_index.category() == TypeCategory::Double) {
										member_value = 0.0;	// Zero for floating-point types
									} else if (member.type_index.category() == TypeCategory::Bool) {
										member_value = 0ULL;	 // False for bool (0)
									} else {
										member_value = 0ULL;	 // Default to zero
									}
								}
							}

							MemberStoreOp member_store;
							member_store.value.setType(member.type_index.category());
							member_store.value.size_in_bits = SizeInBits{static_cast<int>(member.size * 8)};
							// A default-constructed data-member pointer member is null,
							// which the target ABI represents with the sentinel rather
							// than an all-zero member offset.
							bool member_is_member_object_pointer = member.type_index.category() == TypeCategory::MemberObjectPointer;
							if (!member_is_member_object_pointer && member.canonical_type_id) {
								const CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
								const TypeId unqualified = canonical_types.withoutTopLevelQualifiers(member.canonical_type_id);
								member_is_member_object_pointer = canonical_types.node(unqualified).kind == CanonicalTypeKind::MemberObjectPointer;
							}
							if (member_is_member_object_pointer) {
								member_store.value.ir_type = IrType::MemberObjectPointer;
								if (std::holds_alternative<unsigned long long>(member_value) && std::get<unsigned long long>(member_value) == 0ULL) {
									member_value = kNullMemberObjectPointerRepresentation;
								}
							}
							member_store.value.value = member_value;
							member_store.object = StringTable::getOrInternStringHandle("this");
							member_store.member_name = member.getName();
							member_store.offset = static_cast<int>(member.offset);
							member_store.ref_qualifier = ((member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
							member_store.struct_type_info = nullptr;

							ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(member_store), node.name_token()));
						}
					} // if (!is_implicitly_deleted)
				} // end implicit default ctor else
			} else {
				// User-defined constructor: initialize all members
				// Precedence: explicit initializer > default initializer > zero-initialize

				// Build a map of explicit member initializers for quick lookup
				std::unordered_map<std::string, const MemberInitializer*> explicit_inits;
				for (const auto& initializer : node.member_initializers()) {
					explicit_inits[std::string(initializer.member_name)] = &initializer;
				}

				// Initialize all members
				for (const auto& member : struct_info->members) {
					// Generate MemberStore IR to initialize the member

					// Determine the initial value
					IrValue member_value;
					// Check for explicit initializer first (highest precedence)
					auto explicit_it = explicit_inits.find(std::string(StringTable::getStringView(member.getName())));
					if (explicit_it != explicit_inits.end()) {
						// A member initializer for a class type constructs the member
						// subobject; it is not a raw store of the initializer expression.
						// This distinction matters for reference-valued expressions such
						// as static_cast<T&&>(value), whose IR operand is an address until
						// it is bound to a constructor parameter.
						if (!member.is_reference() && !member.is_rvalue_reference()) {
							const TypeInfo* member_type_info = tryGetTypeInfo(member.type_index);
							const StructTypeInfo* member_struct_info =
								member_type_info ? member_type_info->getStructInfo() : nullptr;
							if (member_struct_info && member_struct_info->hasUserDefinedConstructor()) {
								const MemberInitializer& member_initializer = *explicit_it->second;
								const ASTNode& init_expr = member_initializer.initializer_expr;
								std::vector<ASTNode> constructor_args;
								const ConstructorDeclarationNode* resolved_ctor = init_expr.is<ExpressionNode>() ? sema_.getPublishedInitializerConstructor(init_expr) : nullptr;
								const void* binding_key = &member_initializer;

								if (init_expr.is<InitializerListNode>()) {
									const InitializerListNode& init_list = init_expr.as<InitializerListNode>();
									binding_key = &init_list;
									if (const ConstructorDeclarationNode* sema_ctor = init_list.resolved_constructor();
										sema_ctor && resolvedConstructorMatchesTargetType(*sema_ctor, member.type_index)) {
										resolved_ctor = sema_ctor;
									}
									for (const ASTNode& argument : init_list.initializers()) {
										constructor_args.push_back(argument);
									}
								} else if (init_expr.is<ExpressionNode>()) {
									constructor_args.push_back(init_expr);
								} else {
									throw InternalError("Class member initializer is not an expression or initializer list");
								}

								if (!resolved_ctor) {
									resolved_ctor = resolveCodegenConstructorFromArgs(*member_struct_info, constructor_args);
								}
								if (!resolved_ctor) {
									throw InternalError(
										"No matching constructor for member '" +
										std::string(StringTable::getStringView(member.getName())) + "'");
								}

								ConstructorCallOp ctor_op;
								ctor_op.object = StringTable::getOrInternStringHandle("this");
								assert(member.offset <= static_cast<size_t>(std::numeric_limits<int>::max()) &&
									"Member offset exceeds int range");
								ctor_op.base_class_offset = static_cast<int>(member.offset);
								appendConstructorCallArguments(ctor_op, resolved_ctor, constructor_args, node.name_token(), binding_key);
								finalizeConstructorCallOp(ctor_op, *member_struct_info, node.name_token());
								emitTrackedSubobjectConstruction(std::move(ctor_op), *member_type_info, owner_flag, ConstructorSubobject::Member, node.name_token());
								continue;
							}
						}

						// Special handling for reference members initialized with reference variables/parameters
						// When initializing a reference member (int& ref) with a reference parameter (int& r),
						// we need to use the pointer value that the parameter holds, not dereference it
						bool handled_as_reference_init = false;
						if (member.is_reference() || member.is_rvalue_reference()) {
							// Check if the initializer is a simple identifier
							const ASTNode& init_expr = explicit_it->second->initializer_expr;
							if (init_expr.is<ExpressionNode>()) {
								const auto& expr_node = init_expr.as<ExpressionNode>();
								if (std::holds_alternative<IdentifierNode>(expr_node)) {
									const auto& id_node = std::get<IdentifierNode>(expr_node);
									auto init_name = StringTable::getOrInternStringHandle(id_node.name());

									// Look up the identifier in the symbol table
									std::optional<ASTNode> init_symbol = symbol_table.lookup(init_name);
									if (init_symbol.has_value() && init_symbol->is<DeclarationNode>()) {
										const auto& init_decl = init_symbol->as<DeclarationNode>();
										const auto& init_type = init_decl.type_specifier_node();

											// If the initializer is a reference, use its value directly (it's already a pointer)
											// Don't dereference it - just use the string_view to refer to the variable
										if (init_type.is_reference() || init_type.is_rvalue_reference()) {
											member_value = init_name;
											handled_as_reference_init = true;
										}
									}
								}
							}
						}

						if (!handled_as_reference_init) {
							// Use explicit initializer from constructor initializer list.
							const ASTNode& init_expr_node = explicit_it->second->initializer_expr;
							if (member.is_reference() && initializerBindsTemporary(init_expr_node)) {
								throwReferenceMemberBindsTemporary();
							}
							if (init_expr_node.is<InitializerListNode>()) {
								// Array member brace-init (e.g., data{a, b, c}):
								// emit one MemberStore per element at the correct byte offset.
								if (member.is_array && !member.array_dimensions.empty()) {
									const InitializerListNode& init_list = init_expr_node.as<InitializerListNode>();
									const size_t declared_count = member.array_dimensions[0];
									const size_t element_size = declared_count > 0 ? member.size / declared_count : member.size;
									const auto& init_elements = init_list.initializers();
									const bool elem_is_fp = isFloatingPointType(member.memberType());

									for (size_t i = 0; i < declared_count; ++i) {
										IrValue elem_val = elem_is_fp ? IrValue{0.0} : IrValue{0ULL};
										if (i < init_elements.size() && init_elements[i].is<ExpressionNode>()) {
											ExprResult elem_op = visitExpressionNode(init_elements[i].as<ExpressionNode>());
											if (const auto* tmp = std::get_if<TempVar>(&elem_op.value)) {
												elem_val = *tmp;
											} else if (const auto* ull = std::get_if<unsigned long long>(&elem_op.value)) {
												elem_val = *ull;
											} else if (const auto* dbl = std::get_if<double>(&elem_op.value)) {
												elem_val = *dbl;
											} else if (const auto* sh = std::get_if<StringHandle>(&elem_op.value)) {
												elem_val = *sh;
											}
										}
										MemberStoreOp elem_store;
										elem_store.value.setType(member.type_index.category());
										assert(element_size * 8 <= static_cast<size_t>(std::numeric_limits<int>::max()));
										elem_store.value.size_in_bits = SizeInBits{static_cast<int>(element_size * 8)};
										elem_store.value.value = elem_val;
										elem_store.object = StringTable::getOrInternStringHandle("this");
										elem_store.member_name = member.getName();
										assert(member.offset + i * element_size <= static_cast<size_t>(std::numeric_limits<int>::max()));
										elem_store.offset = static_cast<int>(member.offset + i * element_size);
										elem_store.ref_qualifier = CVReferenceQualifier::None;
										elem_store.struct_type_info = nullptr;
										ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(elem_store), node.name_token()));
									}
									continue;  // per-element stores emitted; skip single MemberStore below
								}
								const InitializerListNode& init_list = init_expr_node.as<InitializerListNode>();
								// Empty brace-init on non-array member (e.g., int x{}): value-initialize to zero.
								if (init_list.size() == 0) {
									member_value = isFloatingPointType(member.memberType()) ? IrValue{0.0} : IrValue{0ULL};
								} else if (!is_struct_type(member.type_index.category()) && init_list.size() == 1 &&
										   init_list.initializers()[0].is<ExpressionNode>()) {
									ExprResult init_operands = visitExpressionNode(init_list.initializers()[0].as<ExpressionNode>());
									init_operands = convertAggregateMemberInitializer(member, init_operands, node.name_token());
									if (const auto* temp_var = std::get_if<TempVar>(&init_operands.value)) {
										member_value = *temp_var;
									} else if (const auto* ull_val = std::get_if<unsigned long long>(&init_operands.value)) {
										member_value = *ull_val;
									} else if (const auto* d_val = std::get_if<double>(&init_operands.value)) {
										member_value = *d_val;
									} else if (const auto* string = std::get_if<StringHandle>(&init_operands.value)) {
										member_value = *string;
									} else {
										member_value = 0ULL;
									}
								} else if ((is_struct_type(member.type_index.category()))) {
									// Struct aggregate brace-init (e.g., inner{1, 2}): delegate to the shared
									// walker so base subobjects keep their offsets and clause order.
									const TypeInfo* member_type_info = tryGetTypeInfo(member.type_index);
									const StructTypeInfo* nested_info = member_type_info != nullptr ? member_type_info->getStructInfo() : nullptr;
									if (nested_info != nullptr && nested_info->isAggregate()) {
										generateNestedMemberStores(*nested_info, init_list, StringTable::getOrInternStringHandle("this"),
											static_cast<int>(member.offset), false, node.name_token());
										continue;
									}
									if (nested_info != nullptr) {
										const auto& agg_elements = init_list.initializers();
										const auto& nested_members = nested_info->members;
										for (size_t i = 0; i < nested_members.size(); ++i) {
											const StructMember& nm = nested_members[i];
											IrValue nm_val = isFloatingPointType(nm.memberType()) ? IrValue{0.0} : IrValue{0ULL};
											if (i < agg_elements.size() && agg_elements[i].is<ExpressionNode>()) {
												ExprResult nm_op = visitExpressionNode(agg_elements[i].as<ExpressionNode>());
												if (const auto* tmp = std::get_if<TempVar>(&nm_op.value)) {
													nm_val = *tmp;
												} else if (const auto* ull = std::get_if<unsigned long long>(&nm_op.value)) {
													nm_val = *ull;
												} else if (const auto* dbl = std::get_if<double>(&nm_op.value)) {
													nm_val = *dbl;
												} else if (const auto* sh = std::get_if<StringHandle>(&nm_op.value)) {
													nm_val = *sh;
												}
											}
											MemberStoreOp nm_store;
											nm_store.value.setType(nm.type_index.category());
											nm_store.value.size_in_bits = SizeInBits{static_cast<int>(nm.size * 8)};
											nm_store.value.value = nm_val;
											nm_store.object = StringTable::getOrInternStringHandle("this");
											nm_store.member_name = nm.getName();
											nm_store.offset = static_cast<int>(member.offset + nm.offset);
											nm_store.ref_qualifier = CVReferenceQualifier::None;
											nm_store.struct_type_info = &getTypeInfo(member.type_index);
											ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(nm_store), node.name_token()));
										}
										continue;  // per-member stores emitted; skip single MemberStore below
									}
									member_value = 0ULL;	 // can't resolve struct info, zero-init
								} else {
									// Scalar members with multiple brace-init values are already
									// rejected by the parser (TooManyInitializers).
									throw InternalError("Scalar member '" +
														std::string(StringTable::getStringView(member.getName())) +
														"' reached codegen with multiple brace-init values");
								}
							} else if (!init_expr_node.is<ExpressionNode>()) {
								member_value = 0ULL;	 // unexpected node type: fall back to zero
							} else {
								ExprResult init_operands = visitExpressionNode(init_expr_node.as<ExpressionNode>(),
									member.is_reference() ? ExpressionContext::ReferenceBinding : ExpressionContext::Load);
								// An initializer that yields a reference (e.g. static_cast<T&&>,
								// std::move/std::forward, or a call returning T&) arrives holding the
								// *address* of the source object. Storing that pointer into a
								// non-reference scalar member would copy the address instead of the
								// pointee value, so load through it first. Reference members keep the
								// pointer (they bind to the address), so they are left untouched.
								init_operands = materializeAddressResultForValueContext(init_operands, member.type_index, member.type_index.category(),
									SizeInBits{static_cast<int>(member.size * 8)}, PointerDepth{},
									member.is_rvalue_reference() ? ReferenceQualifier::RValueReference
										: (member.is_reference() ? ReferenceQualifier::LValueReference : ReferenceQualifier::None), node.name_token());
								init_operands = convertAggregateMemberInitializer(member, init_operands, node.name_token());
								// Extract just the value (third element of init_operands)
								if (const auto* temp_var = std::get_if<TempVar>(&init_operands.value)) {
									member_value = *temp_var;
								} else if (const auto* ull_val = std::get_if<unsigned long long>(&init_operands.value)) {
									member_value = *ull_val;
								} else if (const auto* d_val = std::get_if<double>(&init_operands.value)) {
									member_value = *d_val;
								} else if (const auto* string = std::get_if<StringHandle>(&init_operands.value)) {
									member_value = *string;
								} else {
									member_value = 0ULL;	 // fallback
								}
								// Single-element brace-init for array member (e.g., arr{7} for int arr[4]):
								// emit per-element stores (elem[0] = value, elem[1..N-1] = zero).
								if (member.is_array && !member.array_dimensions.empty()) {
									const size_t arr_count = member.array_dimensions[0];
									const size_t arr_elem_size = arr_count > 0 ? member.size / arr_count : member.size;
									const bool arr_is_fp = isFloatingPointType(member.memberType());
									for (size_t i = 0; i < arr_count; ++i) {
										IrValue arr_elem_val = (i == 0) ? member_value
																		: (arr_is_fp ? IrValue{0.0} : IrValue{0ULL});
										MemberStoreOp arr_elem_store;
										arr_elem_store.value.setType(member.type_index.category());
										assert(arr_elem_size * 8 <= static_cast<size_t>(std::numeric_limits<int>::max()));
										arr_elem_store.value.size_in_bits = SizeInBits{static_cast<int>(arr_elem_size * 8)};
										arr_elem_store.value.value = arr_elem_val;
										arr_elem_store.object = StringTable::getOrInternStringHandle("this");
										arr_elem_store.member_name = member.getName();
										assert(member.offset + i * arr_elem_size <= static_cast<size_t>(std::numeric_limits<int>::max()));
										arr_elem_store.offset = static_cast<int>(member.offset + i * arr_elem_size);
										arr_elem_store.ref_qualifier = CVReferenceQualifier::None;
										arr_elem_store.struct_type_info = nullptr;
										ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(arr_elem_store), node.name_token()));
									}
									continue;  // per-element stores emitted; skip single MemberStore below
								}
							}
						}
					} else if (member.default_initializer.has_value()) {
						const ASTNode& init_node = member.default_initializer.value();
						if (init_node.has_value() && init_node.is<ExpressionNode>()) {
							// Use default member initializer (C++11 feature)
							if (member.is_reference() && initializerBindsTemporary(init_node)) {
								throwReferenceMemberBindsTemporary();
							}
							ExprResult init_operands = visitExpressionNode(init_node.as<ExpressionNode>(),
								member.is_reference() ? ExpressionContext::ReferenceBinding : ExpressionContext::Load);
							init_operands = convertAggregateMemberInitializer(member, init_operands, node.name_token());
							// Extract just the value (third element of init_operands)
							if (const auto* temp_var = std::get_if<TempVar>(&init_operands.value)) {
								member_value = *temp_var;
							} else if (const auto* ull_val = std::get_if<unsigned long long>(&init_operands.value)) {
								member_value = *ull_val;
							} else if (const auto* d_val = std::get_if<double>(&init_operands.value)) {
								member_value = *d_val;
							} else if (const auto* string = std::get_if<StringHandle>(&init_operands.value)) {
								member_value = *string;
							} else {
								member_value = 0ULL;	 // fallback
							}
						} else {
								// Default initializer exists but isn't an expression, zero-initialize
							if (member.type_index.category() == TypeCategory::Int || member.type_index.category() == TypeCategory::Long ||
								member.type_index.category() == TypeCategory::Short || member.type_index.category() == TypeCategory::Char) {
								member_value = 0ULL;
							} else if (member.type_index.category() == TypeCategory::Float || member.type_index.category() == TypeCategory::Double) {
								member_value = 0.0;
							} else if (member.type_index.category() == TypeCategory::Bool) {
								member_value = 0ULL;	 // False for bool (0)
							} else {
								member_value = 0ULL;
							}
						}
					} else {
							// Check if this is a struct type with a constructor
						bool is_struct_with_constructor = false;
						if (member.type_index.category() == TypeCategory::Struct) {
							const TypeInfo* member_type_info = tryGetTypeInfo(member.type_index);
							if (member_type_info && member_type_info->getStructInfo() && member_type_info->getStructInfo()->hasAnyConstructor()) {
								is_struct_with_constructor = true;
							}
						}

						if (is_struct_with_constructor) {
							// Call the nested struct's default constructor instead of zero-initializing
							const TypeInfo& member_type_info = getTypeInfo(member.type_index);
							ConstructorCallOp ctor_op;
							ctor_op.object = StringTable::getOrInternStringHandle("this");
							// No arguments for default constructor
							// Use base_class_offset to specify the member's offset within the parent struct
							assert(member.offset <= static_cast<size_t>(std::numeric_limits<int>::max()) && "Member offset exceeds int range");
							ctor_op.base_class_offset = static_cast<int>(member.offset);
							if (member_type_info.getStructInfo()) {
								fillInDefaultConstructorArguments(ctor_op, *member_type_info.getStructInfo());
								finalizeConstructorCallOp(ctor_op, *member_type_info.getStructInfo(), node.name_token());
							}
							emitTrackedSubobjectConstruction(std::move(ctor_op), member_type_info, owner_flag, ConstructorSubobject::Member, node.name_token());
							continue;  // Skip the MemberStore since constructor handles initialization
						} else {
								// Zero-initialize based on type
							if (member.type_index.category() == TypeCategory::Int || member.type_index.category() == TypeCategory::Long ||
								member.type_index.category() == TypeCategory::Short || member.type_index.category() == TypeCategory::Char) {
								member_value = 0ULL;	 // Zero for integer types
							} else if (member.type_index.category() == TypeCategory::Float || member.type_index.category() == TypeCategory::Double) {
								member_value = 0.0;	// Zero for floating-point types
							} else if (member.type_index.category() == TypeCategory::Bool) {
								member_value = 0ULL;	 // False for bool (0)
							} else {
								member_value = 0ULL;	 // Default to zero
							}
						}
					}

					MemberStoreOp member_store;
					member_store.value.setType(member.type_index.category());
					member_store.value.size_in_bits = SizeInBits{static_cast<int>(member.size * 8)};
					member_store.value.value = member_value;
					member_store.object = StringTable::getOrInternStringHandle("this");
					member_store.member_name = member.getName();
					member_store.offset = static_cast<int>(member.offset);
					member_store.ref_qualifier = ((member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
					member_store.struct_type_info = nullptr;
					member_store.bitfield_width = member.bitfield_width;
					member_store.bitfield_bit_offset = member.bitfield_bit_offset;

					ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(member_store), node.name_token()));
				}
			}
		}
	}

	// Visit the constructor body
	const BlockNode& block = node.get_definition().value().as<BlockNode>();
	// Pre-scan: populate label_scope_depth_map_ so that any goto inside the
	// constructor body emits the correct scope-exit destructors.
	label_scope_depth_map_.clear();
	block.get_statements().visit([&](const ASTNode& stmt) {
		prescanLabels(stmt, scope_stack_.size());
	});
	block.get_statements().visit([&](const ASTNode& statement) {
		visit(statement);
	});

	finishTrackedConstructor(owner_flag, node.name_token());
	symbol_table.exit_scope();
	// Don't clear current_function_name_ here - let the top-level visitor manage it
}

void AstToIr::emitCoffDeletingDestructors(StringHandle owner, const StructTypeInfo& record, DeletingDestructorLinkage linkage, const Token& token) {
	const StringHandle this_handle = StringTable::getOrInternStringHandle("this");
	const StringHandle flags_name = StringTable::getOrInternStringHandle("__delete_flags");

	auto emitDeletingDestructor = [&](NameMangling::DestructorVariant variant) {
		const auto mangled = StringTable::getOrInternStringHandle(NameMangling::generateMsvcDestructorBodyName(owner, variant));
		if (!generated_function_names_.insert(mangled).second) {
			return;
		}
		var_counter = TempVar(2);
		GlobalTempVarMetadataStorage::instance().clear();
		const auto label_id = var_counter.next().var_number;
		FunctionDeclOp del_decl_op;
		del_decl_op.lifecycle = IrFunctionLifecycle::CodegenSyntheticDeletingDestructor;
		del_decl_op.function_name = StringTable::getOrInternStringHandle(StringBuilder().append("~"sv).append(owner));
		del_decl_op.struct_name = owner;
		del_decl_op.return_type_index = nativeTypeIndex(TypeCategory::Void);
		del_decl_op.return_size_in_bits = SizeInBits{0};
		del_decl_op.return_pointer_depth = PointerDepth{1};
		del_decl_op.linkage = Linkage::CPlusPlus;
		del_decl_op.is_inline = linkage == DeletingDestructorLinkage::Inline;
		del_decl_op.is_variadic = false;
		del_decl_op.mangled_name = mangled;
		FunctionParam flags;
		flags.name = flags_name;
		flags.type_index = nativeTypeIndex(TypeCategory::Int);
		flags.size_in_bits = SizeInBits{32};
		del_decl_op.parameters.push_back(flags);
		ir_.addInstruction(IrInstruction(IrOpcode::FunctionDecl, std::move(del_decl_op), token));

		auto emitScalarBody = [&]() {
			DestructorCallOp complete_call;
			complete_call.struct_name = owner;
			complete_call.object = this_handle;
			ir_.addInstruction(IrInstruction(IrOpcode::DestructorCall, std::move(complete_call), token));

			const StringHandle free_label = StringTable::getOrInternStringHandle(StringBuilder().append("__deleting_dtor_free_").append(label_id));
			const StringHandle done_label = StringTable::getOrInternStringHandle(StringBuilder().append("__deleting_dtor_done_").append(label_id));
			const TempVar flag_bits = var_counter.next();
			BinaryOp and_op;
			and_op.lhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, IrValue{flags_name});
			and_op.rhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, 1ULL);
			and_op.result = flag_bits;
			ir_.addInstruction(IrInstruction(IrOpcode::BitwiseAnd, std::move(and_op), token));
			const TempVar should_delete = var_counter.next();
			BinaryOp test_op;
			test_op.lhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, IrValue{flag_bits});
			test_op.rhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, 0ULL);
			test_op.result = should_delete;
			ir_.addInstruction(IrInstruction(IrOpcode::NotEqual, std::move(test_op), token));
			CondBranchOp branch;
			branch.condition = makeTypedValue(TypeCategory::Bool, SizeInBits{1}, IrValue{should_delete});
			branch.label_true = free_label;
			branch.label_false = done_label;
			ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, std::move(branch), token));
			ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = free_label}, token));
			HeapFreeOp free_op;
			free_op.pointer = this_handle;
			free_op.allocation_size = static_cast<unsigned long long>(record.sizeInBytes().value);
			ir_.addInstruction(IrInstruction(IrOpcode::HeapFree, std::move(free_op), token));
			ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = done_label}, token));
		};

		const StringHandle end_label = StringTable::getOrInternStringHandle(StringBuilder().append("__deleting_dtor_end_").append(label_id));
		if (variant == NameMangling::DestructorVariant::VectorDeleting) {
			const StringHandle array_label = StringTable::getOrInternStringHandle(StringBuilder().append("__deleting_dtor_array_").append(label_id));
			const StringHandle scalar_label = StringTable::getOrInternStringHandle(StringBuilder().append("__deleting_dtor_scalar_").append(label_id));
			const TempVar array_bits = var_counter.next();
			BinaryOp array_and;
			array_and.lhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, IrValue{flags_name});
			array_and.rhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, 2ULL);
			array_and.result = array_bits;
			ir_.addInstruction(IrInstruction(IrOpcode::BitwiseAnd, std::move(array_and), token));
			const TempVar is_array = var_counter.next();
			BinaryOp array_test;
			array_test.lhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, IrValue{array_bits});
			array_test.rhs = makeTypedValue(TypeCategory::Int, SizeInBits{32}, 0ULL);
			array_test.result = is_array;
			ir_.addInstruction(IrInstruction(IrOpcode::NotEqual, std::move(array_test), token));
			CondBranchOp dispatch;
			dispatch.condition = makeTypedValue(TypeCategory::Bool, SizeInBits{1}, IrValue{is_array});
			dispatch.label_true = array_label;
			dispatch.label_false = scalar_label;
			ir_.addInstruction(IrInstruction(IrOpcode::ConditionalBranch, std::move(dispatch), token));
			ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = array_label}, token));
			emitArrayDestructionAndDeallocation(this_handle, owner, toSizeT(record.sizeInBytes()), token);
			ir_.addInstruction(IrInstruction(IrOpcode::Branch, BranchOp{.target_label = end_label}, token));
			ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = scalar_label}, token));
			emitScalarBody();
		} else {
			emitScalarBody();
		}
		ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = end_label}, token));
		ReturnOp ret_op;
		ret_op.return_value = this_handle;
		ret_op.return_size = 64;
		ir_.addInstruction(IrInstruction(IrOpcode::Return, std::move(ret_op), token));
	};
	emitDeletingDestructor(NameMangling::DestructorVariant::ScalarDeleting);
	emitDeletingDestructor(NameMangling::DestructorVariant::VectorDeleting);
}

bool AstToIr::requestImplicitDestructor(const StructTypeInfo& record) {
	if (record.hasDestructor() || record.isDestructorDeleted() || !record.hasCompleteObjectLayout() || record.is_union) {
		return false;
	}
	if (!record.own_type_index_) {
		throw InternalError("Complete record has no type identity for implicit destructor emission");
	}
	const TypeIndex identity = *record.own_type_index_;
	if (requested_implicit_destructors_.contains(identity)) {
		return true;
	}
	if (hasStructTrivialDestructor(&record)) {
		return false;
	}
	requested_implicit_destructors_.insert(identity);
	pending_implicit_destructors_.push_back(identity);
	return true;
}

bool AstToIr::needsDestructorCleanup(const StructTypeInfo& record) {
	return record.hasDestructor() || requestImplicitDestructor(record);
}

void AstToIr::generateImplicitDestructors() {
	// COFF emits vtables for owners with a member definition in this TU.
	for (const IrInstruction& instruction : ir_.getInstructions()) {
		if (instruction.getOpcode() != IrOpcode::FunctionDecl) {
			continue;
		}
		const StringHandle owner = instruction.getTypedPayload<FunctionDeclOp>().struct_name;
		if (!owner.isValid()) {
			continue;
		}
		const TypeInfo* type = findTypeByName(owner);
		const StructTypeInfo* record = type != nullptr ? type->getStructInfo() : nullptr;
		if (record != nullptr && NameMangling::hasCoffImplicitVirtualDestructor(*record)) {
			requestImplicitDestructor(*record);
		}
	}
	const auto& canonical_types = requireFrontendContext().canonicalTypes();
	const StringHandle receiver = StringTable::getOrInternStringHandle("this");
	const Token token;
	using Variant = NameMangling::DestructorVariant;
	auto emitCall = [&](const TypeInfo& type, size_t offset, Variant variant) {
		if (offset > static_cast<size_t>(std::numeric_limits<int>::max())) {
			throw InternalError("Destructor subobject offset exceeds the IR range");
		}
		DestructorCallOp call;
		call.struct_name = type.name();
		call.object = receiver;
		call.base_class_offset = static_cast<int>(offset);
		call.call_base_object_variant = variant == Variant::BaseObject;
		ir_.addInstruction(IrInstruction(IrOpcode::DestructorCall, std::move(call), token));
	};
	auto destructibleType = [&](TypeIndex index) -> const TypeInfo* {
		const TypeInfo* type = resolveAliasTypeInfo(index).terminal_type_info;
		const StructTypeInfo* record = type != nullptr ? type->getStructInfo() : nullptr;
		if (record != nullptr && (record->hasDestructor() || requestImplicitDestructor(*record))) {
			return type;
		}
		return nullptr;
	};
	while (!pending_implicit_destructors_.empty()) {
		const TypeIndex identity = pending_implicit_destructors_.back();
		pending_implicit_destructors_.pop_back();
		const TypeInfo& type = getTypeInfo(identity);
		const StructTypeInfo& record = *type.getStructInfo();
		const bool is_noexcept = isStructNothrowDestructible(&record);
		auto beginBody = [&](Variant variant) {
			const StringHandle name = StringTable::getOrInternStringHandle(NameMangling::generateImplicitDestructorName(type.name(), variant));
			if (!generated_function_names_.insert(name).second) {
				return false;
			}
			var_counter = TempVar(2);
			GlobalTempVarMetadataStorage::instance().clear();
			FunctionDeclOp declaration;
			declaration.lifecycle = IrFunctionLifecycle::CodegenSyntheticDestructor;
			declaration.function_name = StringTable::getOrInternStringHandle(StringBuilder().append('~').append(type.name()));
			declaration.struct_name = type.name();
			declaration.return_type_index = nativeTypeIndex(TypeCategory::Void);
			declaration.linkage = Linkage::CPlusPlus;
			declaration.is_inline = true;
			declaration.is_noexcept = is_noexcept;
			declaration.mangled_name = name;
			ir_.addInstruction(IrInstruction(IrOpcode::FunctionDecl, std::move(declaration), token));
			return true;
		};
		const bool split = !record.virtual_bases.empty();
		if (split && beginBody(Variant::CompleteObject)) {
			emitCall(type, 0, Variant::BaseObject);
			for (auto base = record.virtual_bases.rbegin(); base != record.virtual_bases.rend(); ++base) {
				if (const TypeInfo* base_type = destructibleType(base->type_index)) {
					emitCall(*base_type, base->offset, Variant::BaseObject);
				}
			}
			emitVoidReturn(token);
		}
		if (!beginBody(split ? Variant::BaseObject : Variant::CompleteObject)) {
			continue;
		}
		for (auto member = record.members.rbegin(); member != record.members.rend(); ++member) {
			if (member->is_reference() || member->pointer_depth != 0 || record.isVariantMember(*member)) {
				continue;
			}
			TypeId element = member->canonical_type_id;
			while (const auto array_element = element ? canonicalArrayElement(canonical_types, element) : std::nullopt) {
				element = *array_element;
			}
			if (element && canonicalIsPointer(canonical_types, element)) {
				continue;
			}
			const TypeInfo* member_type = destructibleType(member->type_index);
			if (member_type == nullptr) {
				continue;
			}
			if (!member->is_array) {
				emitCall(*member_type, member->offset, Variant::CompleteObject);
				continue;
			}
			const size_t element_size = toSizeT(member_type->getStructInfo()->sizeInBytes());
			if (element_size == 0 || member->size % element_size != 0) {
				throw InternalError("Destructor array member has an invalid element layout");
			}
			const TempVar address = var_counter.next();
			BinaryOp offset;
			offset.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, receiver);
			offset.rhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, static_cast<unsigned long long>(member->offset));
			offset.result = address;
			ir_.addInstruction(IrInstruction(IrOpcode::Add, std::move(offset), token));
			const auto count = static_cast<unsigned long long>(member->size / element_size);
			emitReverseArrayDestructors(address, count, member_type->name(), element_size, token);
		}
		for (auto base = record.base_classes.rbegin(); base != record.base_classes.rend(); ++base) {
			if (base->is_virtual) {
				continue;
			}
			if (const TypeInfo* base_type = destructibleType(base->type_index)) {
				emitCall(*base_type, base->offset, Variant::BaseObject);
			}
		}
		emitVoidReturn(token);
		if (NameMangling::g_mangling_style == NameMangling::ManglingStyle::MSVC && NameMangling::hasCoffImplicitVirtualDestructor(record)) {
			emitCoffDeletingDestructors(type.name(), record, DeletingDestructorLinkage::Inline, token);
		}
	}
}

void AstToIr::visitDestructorDeclarationNode(const DestructorDeclarationNode& node) {
	if (!node.is_materialized())
		return;
	if (node.ownership_phase() != AstOwnershipPhase::SemaNormalized) {
		throw InternalError("IR destructor root entered code generation before semantic normalization");
	}

	// track whether sema normalized this destructor body.
	sema_normalized_current_function_ =
		sema_.hasNormalizedBody(static_cast<const void*>(&(*node.get_definition())));

	// Reset the temporary variable counter for each new destructor
	// Destructors are always member functions, so reserve TempVar(1) for 'this'
	var_counter = TempVar(2);

	// Clear global TempVar metadata to prevent stale data from bleeding into this function
	GlobalTempVarMetadataStorage::instance().clear();
	ScopedLocalVarIdReset local_var_id_reset{*this};

	// Set current function name for static local variable mangling
	current_function_name_ = node.name();
	static_local_names_.clear();

	// Create destructor declaration with typed payload
	FunctionDeclOp dtor_decl_op;
	dtor_decl_op.function_name = StringTable::getOrInternStringHandle(StringBuilder().append("~"sv).append(node.struct_name()));	 // Destructor name
	dtor_decl_op.struct_name = node.struct_name();
	dtor_decl_op.return_type_index = nativeTypeIndex(TypeCategory::Void);  // Destructors don't have a return type
	dtor_decl_op.return_size_in_bits = SizeInBits{0};  // Size is 0 for void
	dtor_decl_op.return_pointer_depth = PointerDepth{};	// Pointer depth is 0 for void
	dtor_decl_op.linkage = Linkage::CPlusPlus;  // C++ linkage for destructors
	dtor_decl_op.is_variadic = false;  // Destructors are never variadic

	// C++11 [class.dtor]/3 / C++20 [except.spec]/7: when the destructor has an
	// explicit noexcept specifier, use it directly (is_noexcept() was evaluated
	// eagerly at parse time).  When there is no explicit specifier, the effective
	// noexcept status is inherited from base and member destructors — use
	// isStructNothrowDestructible() for the recursive check.
	if (node.has_noexcept_specifier()) {
		dtor_decl_op.is_noexcept = node.is_noexcept();
	} else {
		auto type_it = getTypesByNameMap().find(node.struct_name());
		if (type_it != getTypesByNameMap().end()) {
			dtor_decl_op.is_noexcept = isStructNothrowDestructible(type_it->second->getStructInfo());
		} else {
			FLASH_LOG_FORMAT(Codegen, Warning, "visitDestructorDeclarationNode: struct '{}' not found in getTypesByNameMap(); defaulting destructor to noexcept", StringTable::getStringView(node.struct_name()));
			dtor_decl_op.is_noexcept = true;	 // Unknown struct — assume noexcept
		}
	}

	dtor_decl_op.is_inline = node.is_inline() || node.is_constexpr() ||
		node.has_outer_template_bindings();
	const bool deleting_dtor_is_inline = dtor_decl_op.is_inline;

	auto type_it = getTypesByNameMap().find(node.struct_name());
	const TypeInfo* struct_type_info = type_it != getTypesByNameMap().end() ? type_it->second : nullptr;
	const StructTypeInfo* struct_info = struct_type_info != nullptr ? struct_type_info->getStructInfo() : nullptr;
	// Compiling the destructor body publishes the class vftable, so any deferred
	// inline bodies in its slots must be emitted too.
	if (struct_info != nullptr) {
		requestVtableSlotMemberBodies(*struct_info);
	}
	const bool emit_split_destructor_variants = struct_info != nullptr && !struct_info->virtual_bases.empty();
	const auto body_variant = emit_split_destructor_variants ? NameMangling::DestructorVariant::BaseObject : NameMangling::DestructorVariant::CompleteObject;
	const StringHandle base_dtor_name = StringTable::getOrInternStringHandle(NameMangling::generateDestructorVariantName(node, body_variant));
	const StringHandle complete_dtor_name = emit_split_destructor_variants
		? StringTable::getOrInternStringHandle(NameMangling::generateDestructorVariantName(node, NameMangling::DestructorVariant::CompleteObject))
		: base_dtor_name;

	auto enterDestructorScope = [&](StringHandle mangled_name) {
		current_function_mangled_name_ = mangled_name;
		symbol_table.enter_scope(ScopeType::Function);
		if (struct_type_info != nullptr && struct_info != nullptr) {
			// 'this' is a pointer to the struct being destroyed.
			Token this_token = node.name_token();
			auto this_type = ASTNode::emplace_node<TypeSpecifierNode>(
				struct_type_info->type_index_.withCategory(TypeCategory::Struct), 64, this_token, CVQualifier::None, ReferenceQualifier::None);
			this_type.as<TypeSpecifierNode>().add_pointer_level();
			auto this_decl = ASTNode::emplace_node<DeclarationNode>(this_type, this_token);
			symbol_table.insert("this"sv, this_decl);
		}
	};

	auto emitBaseDestructorCall = [&](StringHandle struct_name, int offset, bool target_has_virtual_bases) {
		DestructorCallOp dtor_op;
		dtor_op.struct_name = struct_name;
		dtor_op.object = StringTable::getOrInternStringHandle("this");
		dtor_op.base_class_offset = offset;
		dtor_op.call_base_object_variant = emit_split_destructor_variants && target_has_virtual_bases;
		ir_.addInstruction(IrInstruction(IrOpcode::DestructorCall, std::move(dtor_op), node.name_token()));
	};

	// The complete-object variant runs the base-subobject body first, then each
	// reachable virtual base exactly once in reverse construction order.
	if (emit_split_destructor_variants && generated_function_names_.insert(complete_dtor_name).second) {
		FunctionDeclOp complete_decl_op = dtor_decl_op;
		complete_decl_op.mangled_name = complete_dtor_name;
		ir_.addInstruction(IrInstruction(IrOpcode::FunctionDecl, std::move(complete_decl_op), node.name_token()));
		enterDestructorScope(complete_dtor_name);
		emitBaseDestructorCall(node.struct_name(), 0, true);
		for (auto virtual_base = struct_info->virtual_bases.rbegin(); virtual_base != struct_info->virtual_bases.rend(); ++virtual_base) {
			const TypeInfo* base_type_info = tryGetTypeInfo(virtual_base->type_index);
			if (base_type_info == nullptr) {
				throw InternalError("Virtual-base destructor is missing its published type");
			}
			const StructTypeInfo* base_struct_info = base_type_info->getStructInfo();
			assert(virtual_base->offset <= static_cast<size_t>(std::numeric_limits<int>::max()) && "Virtual base offset exceeds int range");
			emitBaseDestructorCall(base_type_info->name(), static_cast<int>(virtual_base->offset),
				base_struct_info != nullptr && !base_struct_info->virtual_bases.empty());
		}
		emitVoidReturn(node.name_token());
		symbol_table.exit_scope();
	}

	if (generated_function_names_.count(base_dtor_name) > 0) {
		return;
	}
	generated_function_names_.insert(base_dtor_name);
	dtor_decl_op.mangled_name = base_dtor_name;
	current_function_mangled_name_ = base_dtor_name;

	// Note: 'this' pointer is added implicitly by handleFunctionDecl for all member functions
	// We don't add it here to avoid duplication

	ir_.addInstruction(IrInstruction(IrOpcode::FunctionDecl, std::move(dtor_decl_op), node.name_token()));
	enterDestructorScope(base_dtor_name);

	// C++ destruction order:
	// 1. Destructor body
	// 2. Member variables destroyed (automatic for non-class types)
	// 3. Base class destructors (in REVERSE declaration order)

	// Step 1: Visit the destructor body
	const BlockNode& block = node.get_definition().value().as<BlockNode>();
	// Pre-scan: populate label_scope_depth_map_ so that any goto inside the
	// destructor body emits the correct scope-exit destructors.
	label_scope_depth_map_.clear();
	block.get_statements().visit([&](const ASTNode& stmt) {
		prescanLabels(stmt, scope_stack_.size());
	});
	block.get_statements().visit([&](const ASTNode& statement) {
		visit(statement);
	});

	// Step 2: Member destruction is automatic for primitive types (no action needed)

	// Step 3: Call base class destructors in REVERSE order. A base-subobject
	// destructor never destroys virtual bases; the complete-object variant owns them.
	if (struct_info && !struct_info->base_classes.empty()) {
		for (auto it = struct_info->base_classes.rbegin(); it != struct_info->base_classes.rend(); ++it) {
			const auto& base = *it;
			if (emit_split_destructor_variants && base.is_virtual) {
				continue;
			}
			const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
			if (!base_type_info) {
				continue;  // Invalid base type index
			}
			const StructTypeInfo* base_struct_info = base_type_info->getStructInfo();
			assert(base.offset <= static_cast<size_t>(std::numeric_limits<int>::max()) && "Base class offset exceeds int range");
			emitBaseDestructorCall(base_type_info->name(), static_cast<int>(base.offset), base_struct_info != nullptr && !base_struct_info->virtual_bases.empty());
		}
	}

	// Add implicit return for destructor (destructors don't have explicit return statements)
	emitVoidReturn(node.name_token());

	symbol_table.exit_scope();

	if (NameMangling::g_mangling_style == NameMangling::ManglingStyle::MSVC && struct_info != nullptr &&
		struct_info->has_vtable && hasStructVirtualDestructor(struct_info)) {
		const auto linkage = deleting_dtor_is_inline ? DeletingDestructorLinkage::Inline : DeletingDestructorLinkage::OutOfLine;
		emitCoffDeletingDestructors(node.struct_name(), *struct_info, linkage, node.name_token());
	}
	// Don't clear current_function_name_ here - let the top-level visitor manage it
}

// Generate IR for std::initializer_list construction
// This is the "compiler magic" that creates a backing array on the stack
// and constructs an initializer_list pointing to it
ExprResult AstToIr::generateInitializerListConstructionIr(const InitializerListConstructionNode& init_list) {
	FLASH_LOG(Codegen, Debug, "Generating IR for InitializerListConstructionNode with ",
			  init_list.size(), " elements");

	// Get the target initializer_list type
	const ASTNode& target_type_node = init_list.target_type();
	if (!target_type_node.is<TypeSpecifierNode>()) {
		FLASH_LOG(Codegen, Error, "InitializerListConstructionNode: target_type is not TypeSpecifierNode");
		return ExprResult{};
	}
	const TypeSpecifierNode& target_type = target_type_node.as<TypeSpecifierNode>();

	// Get element type (default to int for now)
	int element_size_bits = 32;	// Default: int
	TypeCategory element_type = TypeCategory::Int;

	// Infer element type from first element if available
	std::vector<ExprResult> element_operands;
	for (size_t i = 0; i < init_list.elements().size(); ++i) {
		const ASTNode& elem = init_list.elements()[i];
		if (elem.is<ExpressionNode>()) {
			ExprResult operands = visitExpressionNode(elem.as<ExpressionNode>());
			element_operands.push_back(operands);
			if (i == 0) {
				element_type = operands.category();
				element_size_bits = operands.size_in_bits.value;
			}
		}
	}

	// Step 1: Create a backing array on the stack using VariableDecl
	size_t array_size = init_list.size();
	size_t total_size_bits = array_size * element_size_bits;

	// Create a unique name for the backing array using the temp var number
	TempVar array_var = var_counter.next();
	StringBuilder array_name_builder;
	array_name_builder.append("__init_list_array_"sv).append(array_var.var_number);
	StringHandle array_name = StringTable::getOrInternStringHandle(array_name_builder.commit());

	VariableDeclOp array_decl;
	array_decl.var_name = array_name;
	array_decl.type_index = nativeTypeIndex(element_type);
	array_decl.size_in_bits = SizeInBits{static_cast<int>(total_size_bits)};
	array_decl.is_array = true;
	array_decl.array_element_type_index = nativeTypeIndex(element_type);
	array_decl.array_element_size = element_size_bits;
	array_decl.array_count = array_size;
	ir_.addInstruction(IrInstruction(IrOpcode::VariableDecl, std::move(array_decl), init_list.called_from()));

	// Step 2: Store each element into the backing array using ArrayStore
	for (size_t i = 0; i < element_operands.size(); ++i) {
		ArrayStoreOp store_op;
		store_op.element_type_index = nativeTypeIndex(element_type);
		store_op.element_size_in_bits = element_size_bits;
		store_op.array = array_name;
		store_op.index = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, static_cast<unsigned long long>(i));
		store_op.value = toTypedValue(element_operands[i]);
		store_op.member_offset = 0;	// Not a member array - direct local array
		store_op.base_holds_address = false;  // This is an actual array, not a pointer
		ir_.addInstruction(IrInstruction(IrOpcode::ArrayStore, std::move(store_op), init_list.called_from()));
	}

	// Step 3: Create the initializer_list struct
	TypeIndex init_list_type_index = target_type.type_index();
	const TypeInfo* init_list_type_info = tryGetTypeInfo(init_list_type_index);
	if (!init_list_type_info) {
		FLASH_LOG(Codegen, Error, "InitializerListConstructionNode: invalid type index");
		return ExprResult{};
	}

	const StructTypeInfo* init_list_struct_info = init_list_type_info->getStructInfo();
	if (!init_list_struct_info) {
		FLASH_LOG(Codegen, Error, "InitializerListConstructionNode: target type is not a struct");
		return ExprResult{};
	}

	int init_list_size_bits = static_cast<int>(init_list_struct_info->sizeInBits().value);

	// Create a unique name for the initializer_list struct using the temp var number
	TempVar init_list_var = var_counter.next();
	StringBuilder init_list_name_builder;
	init_list_name_builder.append("__init_list_"sv).append(init_list_var.var_number);
	StringHandle init_list_name = StringTable::getOrInternStringHandle(init_list_name_builder.commit());

	VariableDeclOp init_list_decl;
	init_list_decl.var_name = init_list_name;
	init_list_decl.type_index = nativeTypeIndex(TypeCategory::Struct);
	init_list_decl.size_in_bits = SizeInBits{static_cast<int>(init_list_size_bits)};
	ir_.addInstruction(IrInstruction(IrOpcode::VariableDecl, std::move(init_list_decl), init_list.called_from()));

	// Store pointer to array (first member)
	if (init_list_struct_info->members.size() >= 1) {
		const auto& ptr_member = init_list_struct_info->members[0];
		MemberStoreOp store_ptr;
		store_ptr.object = init_list_name;  // Use StringHandle
		store_ptr.member_name = ptr_member.getName();
		store_ptr.offset = static_cast<int>(ptr_member.offset);
		// Create TypedValue for pointer to array - need to set pointer_depth explicitly
		TypedValue ptr_value;
		ptr_value.setType(element_type);
		ptr_value.size_in_bits = SizeInBits{64};	 // pointer size
		ptr_value.value = array_name;
		ptr_value.pointer_depth = PointerDepth{1};  // This is a pointer to the array
		store_ptr.value = ptr_value;
		store_ptr.struct_type_info = nullptr;
		store_ptr.ref_qualifier = CVReferenceQualifier::None;
		ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(store_ptr), init_list.called_from()));
	}

	// Store size (second member)
	if (init_list_struct_info->members.size() >= 2) {
		const auto& size_member = init_list_struct_info->members[1];
		MemberStoreOp store_size;
		store_size.object = init_list_name;	// Use StringHandle
		store_size.member_name = size_member.getName();
		store_size.offset = static_cast<int>(size_member.offset);
		if (size_member.pointer_depth > 0) {
			TempVar end_ptr = var_counter.next();
			ArrayElementAddressOp end_addr_op;
			end_addr_op.result = end_ptr;
			end_addr_op.element_type_index = nativeTypeIndex(element_type);
			end_addr_op.element_size_in_bits = element_size_bits;
			end_addr_op.array = array_name;
			end_addr_op.index = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, static_cast<unsigned long long>(array_size));
			end_addr_op.base_holds_address = false;
			ir_.addInstruction(IrInstruction(IrOpcode::ArrayElementAddress, std::move(end_addr_op), init_list.called_from()));

			TypedValue end_value;
			end_value.setType(element_type);
			end_value.size_in_bits = SizeInBits{64};
			end_value.value = end_ptr;
			end_value.pointer_depth = PointerDepth{1};
			store_size.value = end_value;
		} else {
			store_size.value = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, static_cast<unsigned long long>(array_size));
		}
		store_size.struct_type_info = nullptr;
		store_size.ref_qualifier = CVReferenceQualifier::None;
		ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(store_size), init_list.called_from()));
	}

	// Return operands for the constructed initializer_list
	// Return the StringHandle for the variable name so the caller can use it
	return makeExprResult(init_list_type_index.withCategory(TypeCategory::Struct), SizeInBits{static_cast<int>(init_list_size_bits)}, IrOperand{init_list_name}, PointerDepth{}, ValueStorage::ContainsData);
}

ExprResult AstToIr::generateArrayAggregatePrvalueIr(const ConstructorCallNode& constructorCallNode) {
	const TypeSpecifierNode& type_spec = constructorCallNode.type_node();
	const InitializerListNode* initializer = constructorCallNode.aggregateInitializer();
	std::vector<size_t> extent_storage;
	const std::span<const size_t> dimensions = copyRequiredArrayExtents(requireFrontendContext().canonicalTypes(), type_spec, extent_storage);
	if (initializer == nullptr || initializer->has_any_designated() || dimensions.empty()) {
		throw InternalError("Array prvalue initialization requires a positional initializer list");
	}
	const TypeCategory element_category = type_spec.category();
	if (!is_standard_arithmetic_type(element_category)) {
		throw InternalError("Array prvalue initialization requires an arithmetic element type");
	}
	size_t element_count = 1;
	noteCanonicalShapeImport(
		requireFrontendContext().canonicalTypes(), type_spec, CanonicalShapeSite::IrGenerator_Visitors_Decl_ArrayExtent);
	for (size_t dimension : dimensions) {
		if (dimension == 0 || element_count > (static_cast<size_t>(-1) / dimension)) {
			throw InternalError("Array prvalue dimensions do not form a finite element count");
		}
		element_count *= dimension;
	}
	const int element_size_bits = get_type_size_bits(element_category);
	if (element_size_bits <= 0 || element_count > (static_cast<size_t>(0x7fffffff) / static_cast<size_t>(element_size_bits))) {
		throw InternalError("Array prvalue element size is not representable");
	}

	struct InitializerFrame {
		const InitializerListNode* list;
		size_t next;
	};
	std::vector<InitializerFrame> frames;
	std::vector<const ExpressionNode*> scalar_initializers;
	frames.push_back(InitializerFrame{initializer, 0});
	while (!frames.empty()) {
		InitializerFrame& frame = frames.back();
		const std::span<const ASTNode> elements = frame.list->initializers();
		if (frame.next >= elements.size()) {
			frames.pop_back();
			continue;
		}
		const ASTNode& element = elements[frame.next++];
		if (element.is<InitializerListNode>()) {
			const InitializerListNode* nested = &element.as<InitializerListNode>();
			frames.push_back(InitializerFrame{nested, 0});
			continue;
		}
		if (!element.is<ExpressionNode>()) {
			throw InternalError("Array prvalue initializer element is not an expression");
		}
		scalar_initializers.push_back(&element.as<ExpressionNode>());
	}
	if (scalar_initializers.size() > element_count) {
		throw InternalError("Array prvalue has more initializers than elements");
	}

	TempVar array_var = var_counter.next();
	StringBuilder array_name_builder;
	array_name_builder.append("__array_prvalue_"sv).append(array_var.var_number);
	const StringHandle array_name = StringTable::getOrInternStringHandle(array_name_builder.commit());
	const TypeIndex element_type_index = nativeTypeIndex(element_category);
	VariableDeclOp array_decl;
	array_decl.var_name = array_name;
	array_decl.declared_name = array_name;
	array_decl.type_index = element_type_index;
	array_decl.size_in_bits = SizeInBits{element_size_bits * static_cast<int>(element_count)};
	array_decl.is_array = true;
	array_decl.array_element_type_index = element_type_index;
	array_decl.array_element_size = element_size_bits;
	array_decl.array_count = element_count;
	ir_.addInstruction(IrInstruction(IrOpcode::VariableDecl, std::move(array_decl), constructorCallNode.called_from()));

	const ExprResult zero_source = makeExprResult(nativeTypeIndex(TypeCategory::Int), SizeInBits{32}, IrOperand{0ULL},
		PointerDepth{}, ValueStorage::ContainsData);
	for (size_t index = 0; index < element_count; ++index) {
		ExprResult stored = zero_source;
		if (index < scalar_initializers.size()) {
			stored = visitExpressionNode(*scalar_initializers[index]);
		}
		stored = generateTypeConversion(stored, stored.category(), element_category, constructorCallNode.called_from());
		ArrayStoreOp store_op;
		store_op.element_type_index = element_type_index;
		store_op.element_size_in_bits = element_size_bits;
		store_op.array = array_name;
		store_op.index = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{64}, static_cast<unsigned long long>(index));
		store_op.value = toTypedValue(stored);
		store_op.value.setType(element_category);
		store_op.value.size_in_bits = SizeInBits{element_size_bits};
		store_op.member_offset = 0;
		store_op.base_holds_address = false;
		ir_.addInstruction(IrInstruction(IrOpcode::ArrayStore, std::move(store_op), constructorCallNode.called_from()));
	}

	// Subscript treats a TempVar base as an address. Hand it the address of the
	// temporary and the element stride, not the array object's name.
	const int array_size_bits = element_size_bits * static_cast<int>(element_count);
	const TempVar array_address = emitAddressOf(element_category, array_size_bits, IrValue(array_name), constructorCallNode.called_from());
	return makeExprResult(element_type_index, SizeInBits{element_size_bits}, IrOperand{array_address}, PointerDepth{1}, ValueStorage::ContainsAddress);
}

ExprResult AstToIr::generateConstructorCallIr(const ConstructorCallNode& constructorCallNode,
	const std::optional<ResultDestination>& destination) {
	// Get the type being constructed
	const TypeSpecifierNode& type_spec = constructorCallNode.type_node();
	TypeSpecifierNode normalized_type_spec = type_spec;
	if (type_spec.type_index().is_valid()) {
		if (const TypeInfo* type_info = tryGetTypeInfo(type_spec.type_index())) {
			const TypeCategory resolved_category = type_info->typeEnum();
			if (resolved_category != TypeCategory::Invalid) {
				normalized_type_spec.set_category(resolved_category);
				if (normalized_type_spec.size_in_bits() == 0 && type_info->sizeInBits().is_set()) {
					normalized_type_spec.set_size_in_bits(type_info->sizeInBits());
				}
			}
		} else if (const ResolvedAliasTypeInfo alias_info = resolveAliasTypeInfo(type_spec.type_index());
				   alias_info.terminal_type_info != nullptr) {
			const TypeCategory resolved_category = alias_info.typeEnum();
			if (resolved_category != TypeCategory::Invalid) {
				normalized_type_spec.set_category(resolved_category);
				normalized_type_spec.set_type_index(
					alias_info.type_index.withCategory(resolved_category));
				if (normalized_type_spec.size_in_bits() == 0 && alias_info.terminal_type_info->sizeInBits().is_set()) {
					normalized_type_spec.set_size_in_bits(alias_info.terminal_type_info->sizeInBits());
				}
			}
		}
	}
	const TypeCategory constructor_type_category = normalized_type_spec.category();
	const bool constructs_member_object_pointer = type_spec.is_member_object_pointer_type() || normalized_type_spec.is_member_object_pointer_type() ||
		constructor_type_category == TypeCategory::MemberObjectPointer;
	size_t num_args = 0;
	constructorCallNode.arguments().visit([&](ASTNode) { num_args++; });

	if (type_spec.runtime_pointer_depth() > 0) {
		const PointerDepth pointer_depth{
			static_cast<int>(type_spec.runtime_pointer_depth())};
		const SizeInBits pointer_size_bits{64};
		if (num_args == 0) {
			// Value-initialization of a data-member pointer is the null sentinel,
			// not a zero member offset (which would name an offset-zero member).
			const unsigned long long representation = constructs_member_object_pointer ? kNullMemberObjectPointerRepresentation : 0ULL;
			ExprResult result = makeExprResult(type_spec.type_index(), pointer_size_bits, IrOperand{representation}, pointer_depth, ValueStorage::ContainsData);
			if (constructs_member_object_pointer) {
				result.ir_type = IrType::MemberObjectPointer;
			}
			return result;
		}
		if (num_args == 1) {
			ASTNode first_arg;
			constructorCallNode.arguments().visit([&](ASTNode arg) {
				if (!first_arg.has_value()) {
					first_arg = arg;
				}
			});
			if (!first_arg.is<ExpressionNode>()) {
				throw InternalError("Pointer constructor call argument must be an expression");
			}
			ExprResult arg_result = visitExpressionNode(first_arg.as<ExpressionNode>());
			arg_result.pointer_depth = pointer_depth;
			arg_result.size_in_bits = pointer_size_bits;
			if (type_spec.type_index().is_valid()) {
				arg_result.type_index = type_spec.type_index();
			}
			return arg_result;
		}
		throw InternalError("Pointer constructor call must have 0 or 1 arguments");
	}

	if (type_spec.is_array() && constructorCallNode.isAggregateInitialization()) {
		return generateArrayAggregatePrvalueIr(constructorCallNode);
	}

	if (!is_struct_type(constructor_type_category) &&
		constructor_type_category != TypeCategory::UserDefined) {
		const int type_size_bits = get_type_size_bits(constructor_type_category);
		if (num_args == 0) {
			if (is_floating_point_type(constructor_type_category)) {
				return makeExprResult(normalized_type_spec.type_index(), SizeInBits{type_size_bits}, IrOperand{0.0}, PointerDepth{}, ValueStorage::ContainsData);
			}
			if (constructs_member_object_pointer) {
				ExprResult result = makeExprResult(normalized_type_spec.type_index(), SizeInBits{type_size_bits},
					IrOperand{kNullMemberObjectPointerRepresentation}, PointerDepth{}, ValueStorage::ContainsData);
				result.ir_type = IrType::MemberObjectPointer;
				return result;
			}
			return makeExprResult(normalized_type_spec.type_index(), SizeInBits{type_size_bits}, IrOperand{0ULL}, PointerDepth{}, ValueStorage::ContainsData);
		}
		if (num_args == 1) {
			ASTNode first_arg;
			constructorCallNode.arguments().visit([&](ASTNode arg) {
				if (!first_arg.has_value()) {
					first_arg = arg;
				}
			});
			if (!first_arg.is<ExpressionNode>()) {
				throw InternalError("Primitive constructor call argument must be an expression");
			}
			ExprResult arg_result = visitExpressionNode(first_arg.as<ExpressionNode>());
			if (BuiltinListInitNarrowing::isBraceConstructedBuiltin(constructorCallNode)) {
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
				if (ConstExpr::EvalResult eval_result = ConstExpr::Evaluator::evaluate(first_arg, ctx);
					eval_result.success()) {
					constant_value = std::move(eval_result);
				}

				TypeCategory source_category = BuiltinListInitNarrowing::effectiveScalarCategory(arg_result.category(), arg_result.type_index);
				TypeCategory target_category = BuiltinListInitNarrowing::effectiveScalarCategory(constructor_type_category, normalized_type_spec.type_index());
				if (BuiltinListInitNarrowing::isNarrowingConversion(source_category, target_category, constant_value)) {
					throwNarrowingBuiltinBraceInitCompileError(*context_, source_category, target_category);
				}
			}
			return generateTypeConversion(arg_result, arg_result.category(), constructor_type_category, constructorCallNode.called_from());
		}
		throw InternalError("Primitive constructor call must have 0 or 1 arguments");
	}

	// For constructor calls, we need to generate a constructor call instruction
	// In C++, constructors are named after the class
	StringHandle constructor_name;
	if (type_spec.type_index().is_valid()) {
		constructor_name = getTypeInfo(type_spec.type_index()).name();
	} else {
		// Unresolved current-instantiation constructor calls can still carry only the
		// source spelling in the token; recover the name from there.
		constructor_name = type_spec.token().handle();
	}

	TypeIndex current_instantiation_type_index = TypeIndex{};
	if (current_struct_name_.isValid()) {
		auto current_struct_it = getTypesByNameMap().find(current_struct_name_);
		if (current_struct_it != getTypesByNameMap().end() &&
			current_struct_it->second != nullptr &&
			current_struct_it->second->isTemplateInstantiation()) {
			std::string_view current_base_template_name =
				StringTable::getStringView(current_struct_it->second->baseTemplateName());
			if (!current_base_template_name.empty() &&
				current_base_template_name == StringTable::getStringView(constructor_name)) {
				constructor_name = current_struct_name_;
				current_instantiation_type_index =
					current_struct_it->second->registeredTypeIndex();
			}
		}
	}

	// Create a temporary variable for the result (the constructed object)
	TempVar ret_var = var_counter.next();

	// Get the actual size of the struct from gTypeInfo
	int actual_size_bits = static_cast<int>(normalized_type_spec.size_in_bits());
	const StructTypeInfo* struct_info = nullptr;
	if (constructor_type_category == TypeCategory::Struct) {
		const TypeInfo* type_info = tryGetTypeInfo(normalized_type_spec.type_index());
		if (type_info && type_info->getStructInfo()) {
			actual_size_bits = static_cast<int>(type_info->getStructInfo()->sizeInBits().value);
			struct_info = type_info->getStructInfo();
		}
	} else {
		// Fallback: look up by name
		auto type_it = getTypesByNameMap().find(constructor_name);
		if (type_it != getTypesByNameMap().end() && type_it->second->getStructInfo()) {
			actual_size_bits = static_cast<int>(type_it->second->getStructInfo()->sizeInBits().value);
			struct_info = type_it->second->getStructInfo();
		}
	}
	if (current_instantiation_type_index.is_valid()) {
		if (const TypeInfo* current_instantiation_type_info =
				tryGetTypeInfo(current_instantiation_type_index);
			current_instantiation_type_info && current_instantiation_type_info->getStructInfo()) {
			struct_info = current_instantiation_type_info->getStructInfo();
			actual_size_bits = static_cast<int>(struct_info->sizeInBits().value);
		}
	}

	TypeIndex result_type_index = current_instantiation_type_index.is_valid()
		? current_instantiation_type_index
		: normalized_type_spec.type_index();
	if (!result_type_index.is_valid() && struct_info && struct_info->own_type_index_.has_value()) {
		// Constructor targets should normally carry a concrete type index already; this
		// fallback covers unresolved current-instantiation spellings that were recovered above.
		result_type_index = *struct_info->own_type_index_;
	}
	if (!result_type_index.is_valid()) {
		auto type_it = getTypesByNameMap().find(constructor_name);
		if (type_it != getTypesByNameMap().end()) {
			result_type_index = type_it->second->registeredTypeIndex();
		}
	}
	TypeSpecifierNode destination_type_spec = normalized_type_spec;
	destination_type_spec.set_type_index(result_type_index);
	destination_type_spec.set_category(TypeCategory::Struct);
	const bool destination_matches =
		destination.has_value() && resultDestinationMatchesType(*destination, destination_type_spec);
	if (const InitializerListNode* aggregate_init = constructorCallNode.aggregateInitializer()) {
		if (!struct_info || !result_type_index.is_valid()) {
			throw InternalError("Aggregate class-prvalue initialization has no resolved struct type");
		}
		if (destination_matches && destination->isLocalObject()) {
			generateNestedMemberStores(*struct_info, *aggregate_init, destination->local_id, 0, false, constructorCallNode.called_from());
			return makeExprResult(result_type_index.withCategory(TypeCategory::Struct), SizeInBits{actual_size_bits},
				IrOperand{destination->local_id}, PointerDepth{}, ValueStorage::ContainsData);
		}
		StackAllocOp allocation;
		allocation.result = ret_var;
		allocation.type_index = result_type_index.withCategory(TypeCategory::Struct);
		allocation.size_in_bits = SizeInBits{actual_size_bits};
		ir_.addInstruction(IrInstruction(IrOpcode::StackAlloc, std::move(allocation), constructorCallNode.called_from()));
		generateNestedMemberStores(*struct_info, *aggregate_init, ret_var, 0, false, constructorCallNode.called_from());
		setTempVarMetadata(ret_var, TempVarMetadata::makeRVOEligiblePRValue());
		return makeExprResult(result_type_index.withCategory(TypeCategory::Struct), SizeInBits{actual_size_bits}, IrOperand{ret_var},
			PointerDepth{}, ValueStorage::ContainsData);
	}

	TypeCategory result_type_category = struct_info ? TypeCategory::Struct : constructor_type_category;

	// Build ConstructorCallOp
	ConstructorCallOp ctor_op;
	ctor_op.object = ret_var;  // The temporary variable that will hold the result
	const bool construct_in_local_destination = destination_matches && destination->isLocalObject();
	const bool construct_in_hidden_return_slot = destination_matches && destination->isHiddenReturnSlot();
	if (construct_in_local_destination) {
		ctor_op.object = destination->local_id;
	} else if (construct_in_hidden_return_slot) {
		ctor_op.use_return_slot = true;
	}

	// Find the matching constructor to get parameter types for reference handling
	const ConstructorDeclarationNode* matching_ctor = constructorCallNode.resolved_constructor();
	std::vector<TypeSpecifierNode> ctor_arg_types;
	const bool require_sema_resolved_ctor =
		sema_normalized_current_function_ &&
		struct_info &&
		struct_info->hasUserDeclaredConstructor();
	auto ctorMatchesTargetType = [&](const ConstructorDeclarationNode& ctor) {
		if (result_type_index.is_valid()) {
			return resolvedConstructorMatchesTargetType(ctor, result_type_index);
		}
		return struct_info && ctor.struct_name() == struct_info->name;
	};

	if (struct_info) {
		if (matching_ctor && ctorMatchesTargetType(*matching_ctor)) {
			FLASH_LOG_FORMAT(Codegen, Debug, "Using sema-resolved constructor for {}", StringTable::getStringView(constructor_name));
		} else if (matching_ctor) {
			if (require_sema_resolved_ctor) {
				reportMismatchedSemaResolvedConstructorInExpr(struct_info->name, "constructor call");
			}
			matching_ctor = nullptr;
		} else if (require_sema_resolved_ctor) {
			throw InternalError(std::string(StringBuilder()
				.append("Sema-normalized constructor call is missing a resolved constructor for '")
				.append(StringTable::getStringView(struct_info->name))
				.append("'")
				.commit()));
		}
		if (!matching_ctor) {
			ctor_arg_types.clear();
			ctor_arg_types.reserve(num_args);
			constructorCallNode.arguments().visit([&](ASTNode arg) {
				auto arg_type_opt = buildCodegenOverloadResolutionArgType(arg);
				if (!arg_type_opt.has_value()) {
					ctor_arg_types.clear();
					return;
				}
				ctor_arg_types.push_back(std::move(*arg_type_opt));
			});

			if (ctor_arg_types.size() == num_args) {
				auto resolution = resolve_constructor_overload(*struct_info, ctor_arg_types, false);
				if (resolution.is_ambiguous) {
					throw makeStructuredCompileError(
						context_->diagnostics(),
						DiagnosticId::AmbiguousConstructorCall,
						DiagnosticSeverity::Error,
						SourceLocation(),
						"Ambiguous constructor call",
						{});
				}
				matching_ctor = resolution.selected_overload;
			}
		}

	}
	ctor_op.resolved_constructor = matching_ctor;
	// Get constructor parameter types for reference handling
	// But first check for aggregate initialization: if no matching constructor was found
	// (excluding implicit copy/move), and the struct has public members, generate direct
	// member stores instead of a constructor call. This handles: return my_type{0}

	// hasOnlyImplicitConstructors() is intentionally narrower than full C++20
	// aggregate rules; this branch only needs constructor classification.
	if (!matching_ctor && struct_info && num_args > 0 && !struct_info->members.empty()) {
		if (hasOnlyImplicitConstructors(*struct_info) && num_args <= struct_info->members.size()) {
			// Emit default constructor call first (zero-initializes the object)
			fillInDefaultConstructorArguments(ctor_op, *struct_info);
			finalizeConstructorCallOp(ctor_op, *struct_info, constructorCallNode.called_from());
			ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), constructorCallNode.called_from()));

			// Then emit member stores for each argument
			size_t member_idx = 0;
			constructorCallNode.arguments().visit([&](ASTNode argument) {
				if (member_idx >= struct_info->members.size()) {
					member_idx++;
					return;
				}
				const StructMember& member = struct_info->members[member_idx];

				// Handle nested struct members initialised with a braced list
				// (e.g. Outer o = {10, {12, 20}} — the second arg arrives here as
				// InitializerListNode, not ExpressionNode, and must be handled
				// recursively rather than cast directly).
				if (argument.is<InitializerListNode>() &&
					member.type_index.category() == TypeCategory::Struct) {
					const TypeInfo* nested_ti = tryGetTypeInfo(member.type_index);
					if (nested_ti && nested_ti->getStructInfo()) {
						int nested_bits = nested_ti->getStructInfo()->sizeInBits().value;
						TypeSpecifierNode nested_spec(member.type_index.withCategory(member.memberType()), nested_bits, Token{}, CVQualifier::None, ReferenceQualifier::None);
						auto nested = generateDefaultStructArg(argument.as<InitializerListNode>(), nested_spec);
						if (nested.has_value()) {
							MemberStoreOp store_op;
							store_op.object = ret_var;
							store_op.member_name = member.getName();
							store_op.offset = static_cast<int>(member.offset);
							store_op.value = *nested;
							store_op.struct_type_info = nullptr;
							store_op.ref_qualifier = CVReferenceQualifier::None;
							store_op.is_pointer_to_member = false;
							ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(store_op), constructorCallNode.called_from()));
						} else {
							FLASH_LOG(Codegen, Error, "Aggregate init: failed to generate nested struct arg for member '", member.name, "'");
						}
					}
					member_idx++;
					return;
				}

				ExprResult arg_operands = visitExpressionNode(argument.as<ExpressionNode>());
				const TypeCategory member_type = member.memberType();
				const int member_size_bits = static_cast<int>(member.size * 8);
				if (!is_struct_type(member_type) &&
					arg_operands.pointer_depth.value == 0 &&
					arg_operands.typeEnum() != member_type) {
					TypeConversionResult conv = can_convert_type(arg_operands.typeEnum(), member_type);
					if (conv.is_valid && conv.rank != ConversionRank::UserDefined) {
						arg_operands = generateTypeConversion(
							arg_operands,
							arg_operands.typeEnum(),
							member_type,
							constructorCallNode.called_from());
					}
				}
				// Keep float immediates in 32-bit member representation before MemberStore.
				// generateTypeConversion currently may leave floating immediates as `double`
				// literals with only metadata changed to float, which backend MemberStore
				// then treats as raw 64-bit literal bits. Encode the actual float object
				// representation here so the emitted 32-bit store is correct.
				if (member_type == TypeCategory::Float &&
					std::holds_alternative<double>(arg_operands.value)) {
					const float converted = static_cast<float>(std::get<double>(arg_operands.value));
					const uint32_t converted_bits = std::bit_cast<uint32_t>(converted);
					arg_operands = makeExprResult(
						nativeTypeIndex(TypeCategory::Float),
						SizeInBits{member_size_bits},
						IrOperand{static_cast<unsigned long long>(converted_bits)},
						PointerDepth{},
						ValueStorage::ContainsData);
				}
				MemberStoreOp store_op;
				store_op.object = ret_var;
				store_op.member_name = member.getName();
				store_op.offset = static_cast<int>(member.offset);
				store_op.value = toTypedValue(arg_operands);
				store_op.value.setType(member_type);
				store_op.value.size_in_bits = SizeInBits{member_size_bits};
				store_op.struct_type_info = nullptr;
				store_op.ref_qualifier = CVReferenceQualifier::None;
				store_op.is_pointer_to_member = false;
				ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(store_op), constructorCallNode.called_from()));
				member_idx++;
			});

			setTempVarMetadata(ret_var, TempVarMetadata::makeRVOEligiblePRValue());

			return makeExprResult(result_type_index.withCategory(result_type_category), SizeInBits{actual_size_bits}, IrOperand{ret_var}, PointerDepth{}, ValueStorage::ContainsData);
		}
	}

	// C++20 extended aggregate: no user-declared constructors, no direct members, but
	// has base class(es).  Forward all constructor arguments to the first base class
	// whose constructor accepts them.
	if (!matching_ctor && struct_info && num_args > 0 &&
		struct_info->members.empty() && !struct_info->base_classes.empty()) {
		if (hasOnlyImplicitConstructors(*struct_info) && ctor_arg_types.size() == num_args) {
			for (const auto& base_spec : struct_info->base_classes) {
				const TypeInfo* base_type_info = tryGetTypeInfo(base_spec.type_index);
				if (!base_type_info) {
					continue;
				}
				const StructTypeInfo* base_struct_info = base_type_info->getStructInfo();
				if (!base_struct_info) {
					continue;
				}
				auto base_resolution = resolve_constructor_overload(*base_struct_info, ctor_arg_types, false);
				if (!base_resolution.selected_overload) {
					continue;
				}
				// Extended aggregate initialization constructs the selected base
				// directly; it does not invoke the aggregate's (possibly deleted)
				// implicit default constructor first.
				ConstructorCallOp base_ctor_op;
				base_ctor_op.object = ret_var;
				assert(base_spec.offset <= static_cast<size_t>(std::numeric_limits<int>::max()) && "Base class offset exceeds int range");
				base_ctor_op.base_class_offset = static_cast<int>(base_spec.offset);
				base_ctor_op.call_base_object_variant = shouldCallBaseObjectVariant(base_struct_info);
				base_ctor_op.resolved_constructor = base_resolution.selected_overload;
				appendConstructorCallArguments(base_ctor_op, base_resolution.selected_overload,
					constructorCallNode.arguments(), constructorCallNode.called_from());
				finalizeConstructorCallOp(base_ctor_op, *base_struct_info, constructorCallNode.called_from());
				ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(base_ctor_op), constructorCallNode.called_from()));

				setTempVarMetadata(ret_var, TempVarMetadata::makeRVOEligiblePRValue());
				return makeExprResult(result_type_index.withCategory(result_type_category), SizeInBits{actual_size_bits}, IrOperand{ret_var}, PointerDepth{}, ValueStorage::ContainsData);
			}
		}
	}

	std::span<const ASTNode> ctor_params = matching_ctor ? matching_ctor->parameter_nodes() : std::span<const ASTNode>{};

	// Generate IR for constructor arguments and add them to ctor_op.arguments
	size_t arg_index = 0;
	constructorCallNode.arguments().visit([&](ASTNode argument) {
		// Get the parameter type for this argument (if it exists)
		const TypeSpecifierNode* param_type = nullptr;
		if (arg_index < ctor_params.size() && ctor_params[arg_index].is<DeclarationNode>()) {
			param_type = &ctor_params[arg_index].as<DeclarationNode>().type_specifier_node();
		}

		const CallArgReferenceBindingInfo* sema_ref_binding = sema_.getCallRefBinding(&constructorCallNode, arg_index);
		ctor_op.arguments.push_back(buildSemaAwareConstructorArgument(argument, param_type, sema_ref_binding, constructorCallNode.called_from()));
		arg_index++;
	});

	if (matching_ctor) {
		fillInConstructorDefaultArguments(ctor_op, *matching_ctor, ctor_op.arguments.size());
	}

	// Add the constructor call instruction (use ConstructorCall opcode)
	if (!struct_info) {
		throw InternalError(std::string(StringBuilder()
											.append("Internal error: struct info not found for constructor call type '")
											.append(StringTable::getStringView(constructor_name))
											.append("'")
											.append(formatTokenLocationSuffix(constructorCallNode.called_from()))
											.commit()));
	}
	const bool constructed_in_return_slot = ctor_op.use_return_slot;
	finalizeConstructorCallOp(ctor_op, *struct_info, constructorCallNode.called_from());
	ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), constructorCallNode.called_from()));

	// Mark the result as a prvalue eligible for RVO (C++17 mandatory copy elision)
	// Constructor calls always produce prvalues, which are eligible for copy elision
	// when returned from a function
	setTempVarMetadata(ret_var, constructed_in_return_slot ? TempVarMetadata::makeReturnSlotPRValue() : TempVarMetadata::makeRVOEligiblePRValue());

	FLASH_LOG_FORMAT(Codegen, Debug,
					 "Marked constructor call result {} as RVO-eligible prvalue", ret_var.var_number);

	// A local destination owns the constructed object; the temporary is unused.
	if (construct_in_local_destination) {
		return makeExprResult(result_type_index.withCategory(result_type_category), SizeInBits{actual_size_bits},
			IrOperand{destination->local_id}, PointerDepth{}, ValueStorage::ContainsData);
	}

	// Return the result variable with the constructed type, including type_index for struct types
	return makeExprResult(result_type_index.withCategory(result_type_category), SizeInBits{actual_size_bits}, IrOperand{ret_var}, PointerDepth{}, ValueStorage::ContainsData);
}
