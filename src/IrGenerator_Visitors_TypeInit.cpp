#include "Parser.h"
#include "AggregateInitialization.h"
#include "CanonicalShapeQueries.h"
#include "IrGenerator.h"
#include "MigrationStats.h"
#include "CallNodeHelpers.h"
#include "ReachableStructWalker.h"
#include "RebindStaticMemberAst.h"
#include "StructInfoSet.h"
#include "SemanticAnalysis.h"

[[noreturn]] static void throwTooManyInitializers(CompileContext& context, std::string_view message) {
	throw makeStructuredCompileError(
		context.diagnostics(),
		DiagnosticId::TooManyInitializers,
		DiagnosticSeverity::Error,
		SourceLocation(),
		message,
		{});
}

// A published canonical type is the authority for array extents. The flat
// descriptor is read only when canonical import never published a type; that
// compatibility reader is removed with the flat projection fields.
static std::span<const size_t> memberArrayExtents(const StructMember& member, CanonicalArrayExtents& storage) {
	const CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	if (member.canonical_type_id && canonicalArrayExtentCount(table, member.canonical_type_id) != 0) {
		storage = requireCanonicalArrayExtents(table, member.canonical_type_id);
		return storage.view();
	}
	return member.array_dimensions;
}

static std::span<const size_t> staticMemberArrayExtents(const StructStaticMember& member, CanonicalArrayExtents& storage) {
	const CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	if (member.canonical_type_id && canonicalArrayExtentCount(table, member.canonical_type_id) != 0) {
		storage = requireCanonicalArrayExtents(table, member.canonical_type_id);
		return storage.view();
	}
	return member.array_dimensions;
}

[[noreturn]] void AstToIr::throwReferenceMemberBindsTemporary() {
	throw makeStructuredCompileError(context_->diagnostics(), DiagnosticId::ReferenceMemberBindsTemporary,
		DiagnosticSeverity::Error, SourceLocation(), "Reference member binds to a temporary object", {});
}

bool AstToIr::initializerBindsTemporary(const ASTNode& init_node) {
	if (!init_node.has_value()) {
		return false;
	}
	if (init_node.is<ExpressionNode>()) {
		return sema_.expressionValueCategory(init_node) == ValueCategory::PRValue;
	}
	if (!init_node.is<InitializerListNode>()) {
		return false;
	}
	const InitializerListNode& init_list = init_node.as<InitializerListNode>();
	return init_list.initializers().empty() ||
		(init_list.initializers().size() == 1 && init_list.initializers()[0].is<ExpressionNode>() &&
			sema_.expressionValueCategory(init_list.initializers()[0]) == ValueCategory::PRValue);
}

static bool isFullyNestedArrayInitializer(const StructMember& member, const InitializerListNode& init_list) {
	struct ShapeFrame {
		const InitializerListNode* list;
		size_t depth;
	};
	CanonicalArrayExtents storage;
	const std::span<const size_t> dimensions = memberArrayExtents(member, storage);
	FlashCpp::InlineVector<ShapeFrame, FlashCpp::InlineVectorSpillFamily::AggregateInitialization, 4> frames;
	frames.push_back(ShapeFrame{&init_list, 0});
	while (!frames.empty()) {
		const ShapeFrame frame = frames.back();
		frames.pop_back();
		if (frame.depth + 1 >= dimensions.size()) {
			continue;
		}
		for (const ASTNode& node : frame.list->initializers()) {
			if (!node.is<InitializerListNode>()) {
				return false;
			}
			frames.push_back(ShapeFrame{&node.as<InitializerListNode>(), frame.depth + 1});
		}
	}
	return true;
}

// ============================================================================
// Shared helpers: array-to-pointer decay
// ============================================================================

/*static*/
int AstToIr::resolveArrayElementSizeBits(const TypeSpecifierNode& elem_type_spec) {
	int bits = get_type_size_bits(elem_type_spec.type());
	if (bits <= 0) {
		bits = static_cast<int>(elem_type_spec.size_in_bits());
	}
	if (bits <= 0) {
		throw InternalError("Failed to resolve array element size for decay");
	}
	return bits;
}

TempVar AstToIr::emitArrayToPointerDecay(const TypeSpecifierNode& elem_type_spec, IrValue source, Token token) {
	return emitAddressOf(elem_type_spec.type(), resolveArrayElementSizeBits(elem_type_spec), source, token);
}

// ============================================================================
// Shared helpers: call expression return-type resolution
// ============================================================================

static std::string_view describeTypeSpecifierQueryState(TypeSpecifierQueryResult::State state) {
	switch (state) {
		case TypeSpecifierQueryResult::State::Available:
			return "Available";
		case TypeSpecifierQueryResult::State::AnalyzedAbsent:
			return "AnalyzedAbsent";
		case TypeSpecifierQueryResult::State::NotYetAnalyzed:
			return "NotYetAnalyzed";
	}
	return "Unknown";
}

std::optional<TypeSpecifierNode> AstToIr::getCallExpressionReturnType(const ASTNode& callNode) const {
	auto sema_services = sema_.parserSemanticServices();
	TypeSpecifierQueryResult sema_type_query = sema_services.getExpressionTypeQuery(callNode);
	if (sema_type_query.state == TypeSpecifierQueryResult::State::Available &&
		sema_type_query.type.has_value() &&
		sema_type_query.type->type() != TypeCategory::Invalid &&
		!isPlaceholderAutoType(sema_type_query.type->type())) {
		return sema_type_query.type;
	}

	if (sema_type_query.state == TypeSpecifierQueryResult::State::NotYetAnalyzed &&
		sema_normalized_current_function_) {
		throw InternalError("Normalized call expression return-type query remained NotYetAnalyzed");
	}
	if (sema_type_query.state == TypeSpecifierQueryResult::State::AnalyzedAbsent) {
		return std::nullopt;
	}

	std::string callee_name = "<unknown>";
	if (callNode.is<CallExprNode>()) {
		const CallExprNode& call_expr = callNode.as<CallExprNode>();
		callee_name = std::string(call_expr.callee().declaration().identifier_token().value());
	}
	throw InternalError(std::string(StringBuilder()
		.append("Missing sema-owned call expression return type for CallExprNode '")
		.append(callee_name)
		.append("' (sema query state=")
		.append(describeTypeSpecifierQueryState(sema_type_query.state))
		.append(")")
		.commit()));
}

/*static*/
bool AstToIr::shouldPreferExpressionReturnType(
	const TypeSpecifierNode& expr_type,
	const TypeSpecifierNode& decl_type) {
	if (isPlaceholderAutoType(expr_type.type())) {
		return false;
	}
	if (isPlaceholderAutoType(decl_type.type())) {
		return true;
	}
	if (decl_type.type() != expr_type.type() ||
		decl_type.category() != expr_type.category()) {
		return false;
	}
	if (decl_type.runtime_pointer_depth() > expr_type.runtime_pointer_depth()) {
		return false;
	}
	if ((decl_type.is_reference() || decl_type.is_rvalue_reference()) &&
		!expr_type.is_reference() && !expr_type.is_rvalue_reference()) {
		return false;
	}
	return true;
}

AstToIr::AstToIr(
	SymbolTable& global_symbol_table,
	CompileContext& context,
	Parser& parser,
	SemanticAnalysis& semantic_analysis)
	: global_symbol_table_(&global_symbol_table), context_(&context), parser_(parser), sema_(semantic_analysis) {
	// Generate static member declarations for template classes before processing AST
	generateStaticMemberDeclarations();
	// Static-member preparation can trigger the existing late-template
	// materialization gateway. Refresh sema's idempotent records for any newly
	// admitted class entities before lowering them.
	sema_.finalizeImplicitDefaultConstructors();
	// Validate the sema-owned implicit default-constructor records before the
	// main AST walk. Bodies are emitted on the first construction of their class
	// (finalizeConstructorCallOp requests them), so an unused class contributes
	// neither a constructor nor a vftable/RTTI definition.
	validateImplicitDefaultConstructorEntities();
}

void AstToIr::visit(const ASTNode& node) {
	// Skip empty nodes (e.g., from forward declarations)
	if (!node.has_value()) {
		return;
	}
	const bool has_unnormalized_root = node.is<StructDeclarationNode>()
		? node.as<StructDeclarationNode>().is_materialized() &&
			node.as<StructDeclarationNode>().ownership_phase() != AstOwnershipPhase::SemaNormalized
		: node.is<NamespaceDeclarationNode>() && !sema_.hasNormalizedRoot(node);
	if (has_unnormalized_root) {
		throw InternalError("IR root entered code generation before semantic normalization");
	}

	if (node.is<StructDeclarationNode>() || node.is<NamespaceDeclarationNode>()) {
		// Top-level/file-scope structs and namespace-contained structs should never
		// inherit a stale enclosing-struct context from a previously visited node.
		// The shared reachable-struct walker handles true nested-class context via
		// beginStructDeclarationCodegen/endStructDeclarationCodegen; clear only the
		// ambient root-level context here.
		current_struct_name_ = StringHandle();
	}

	FlashCpp::walkReachableStructDecls(
		node,
		[this](const StructDeclarationNode& struct_node) {
			return beginStructDeclarationCodegen(struct_node);
		},
		[this](const StructDeclarationNode& struct_node) {
			endStructDeclarationCodegen(struct_node);
		},
		[this](const NamespaceDeclarationNode& ns) {
			current_namespace_stack_.push_back(std::string(ns.name()));
			return true;
		},
		[this](const NamespaceDeclarationNode&) {
			current_namespace_stack_.pop_back();
		},
		[this](const ASTNode& other_node) {
			visitNonStructOrNamespaceNode(other_node);
		});
}

void AstToIr::visitNonStructOrNamespaceNode(const ASTNode& node) {
	if (node.is<FunctionDeclarationNode>()) {
		visitFunctionDeclarationNode(node.as<FunctionDeclarationNode>());
		// Clear function context after completing a top-level function
		current_function_name_ = StringHandle();
	} else if (node.is<ReturnStatementNode>()) {
		visitReturnStatementNode(node.as<ReturnStatementNode>());
	} else if (node.is<VariableDeclarationNode>()) {
		visitVariableDeclarationNode(node);
	} else if (node.is<StructuredBindingNode>()) {
		visitStructuredBindingNode(node);
	} else if (node.is<IfStatementNode>()) {
		visitIfStatementNode(node.as<IfStatementNode>());
	} else if (node.is<ForStatementNode>()) {
		visitForStatementNode(node.as<ForStatementNode>());
	} else if (node.is<RangedForStatementNode>()) {
		visitRangedForStatementNode(node.as<RangedForStatementNode>());
	} else if (node.is<WhileStatementNode>()) {
		visitWhileStatementNode(node.as<WhileStatementNode>());
	} else if (node.is<DoWhileStatementNode>()) {
		visitDoWhileStatementNode(node.as<DoWhileStatementNode>());
	} else if (node.is<SwitchStatementNode>()) {
		visitSwitchStatementNode(node.as<SwitchStatementNode>());
	} else if (node.is<BreakStatementNode>()) {
		visitBreakStatementNode(node.as<BreakStatementNode>());
	} else if (node.is<ContinueStatementNode>()) {
		visitContinueStatementNode(node.as<ContinueStatementNode>());
	} else if (node.is<GotoStatementNode>()) {
		visitGotoStatementNode(node.as<GotoStatementNode>());
	} else if (node.is<LabelStatementNode>()) {
		visitLabelStatementNode(node.as<LabelStatementNode>());
	} else if (node.is<CaseLabelNode>()) {
		visitCaseLabelNode(node.as<CaseLabelNode>());
	} else if (node.is<DefaultLabelNode>()) {
		visitDefaultLabelNode(node.as<DefaultLabelNode>());
	} else if (node.is<TryStatementNode>()) {
		visitTryStatementNode(node.as<TryStatementNode>());
	} else if (node.is<ThrowStatementNode>()) {
		visitThrowStatementNode(node.as<ThrowStatementNode>());
	} else if (node.is<SehTryExceptStatementNode>()) {
		visitSehTryExceptStatementNode(node.as<SehTryExceptStatementNode>());
	} else if (node.is<SehTryFinallyStatementNode>()) {
		visitSehTryFinallyStatementNode(node.as<SehTryFinallyStatementNode>());
	} else if (node.is<SehLeaveStatementNode>()) {
		visitSehLeaveStatementNode(node.as<SehLeaveStatementNode>());
	} else if (node.is<BlockNode>()) {
		visitBlockNode(node.as<BlockNode>());
	} else if (node.is<ExpressionNode>()) {
		visitExpressionNode(node.as<ExpressionNode>());
		emitAndClearFullExpressionTempDestructors();
	} else if (node.is<EnumDeclarationNode>()) {
		visitEnumDeclarationNode(node.as<EnumDeclarationNode>());
	} else if (node.is<UsingDirectiveNode>()) {
		visitUsingDirectiveNode(node.as<UsingDirectiveNode>());
	} else if (node.is<UsingDeclarationNode>()) {
		visitUsingDeclarationNode(node.as<UsingDeclarationNode>());
	} else if (node.is<UsingEnumNode>()) {
		visitUsingEnumNode(node.as<UsingEnumNode>());
	} else if (node.is<NamespaceAliasNode>()) {
		visitNamespaceAliasNode(node.as<NamespaceAliasNode>());
	} else if (node.is<ConstructorDeclarationNode>()) {
		visitConstructorDeclarationNode(node.as<ConstructorDeclarationNode>());
		// Clear function context after completing a top-level constructor
		current_function_name_ = StringHandle();
	} else if (node.is<DestructorDeclarationNode>()) {
		visitDestructorDeclarationNode(node.as<DestructorDeclarationNode>());
		// Clear function context after completing a top-level destructor
		current_function_name_ = StringHandle();
	} else if (node.is<DeclarationNode>()) {
		// Forward declarations or global variable declarations
		// These are already in the symbol table, no code generation needed
		return;
	} else if (node.is<TypeSpecifierNode>()) {
		// Type specifier nodes can appear in the AST for forward declarations
		// No code generation needed
		return;
	} else if (node.is<TypedefDeclarationNode>()) {
		// Typedef declarations don't generate code - they're handled during parsing
		return;
	} else if (node.is<TemplateFunctionDeclarationNode>()) {
		// Template declarations produce no IR of their own; IR is generated when each
		// instantiation is visited (see try_instantiate_class_template / try_instantiate_function_template).
		return;
	} else if (node.is<TemplateClassDeclarationNode>()) {
		// Class template declarations produce no IR of their own; IR is generated when each
		// instantiation is visited (see try_instantiate_class_template).
		return;
	} else if (node.is<TemplateAliasNode>()) {
		// Template alias declarations don't generate code - they're compile-time type substitutions
		// The type is resolved during parsing when the alias is used
		return;
	} else if (node.is<TemplateVariableDeclarationNode>()) {
		// Template variable declarations don't generate code yet - they're stored for later instantiation
		// Instantiations are generated when the template is used with explicit template arguments
		return;
	} else if (node.is<ConceptDeclarationNode>()) {
		// Concept declarations don't generate code - they're compile-time constraints
		// Concepts are evaluated during template instantiation (constraint checking not yet implemented)
		return;
	} else if (node.is<RequiresExpressionNode>()) {
		// Requires expressions don't generate code - they're compile-time constraints
		// They are evaluated during constraint checking
		return;
	} else if (node.is<CompoundRequirementNode>()) {
		// Compound requirements don't generate code - they're compile-time constraints
		// They are part of requires expressions and evaluated during constraint checking
		return;
	} else if (node.is<LambdaExpressionNode>()) {
		// Lambda expression as a statement
		// Evaluate the lambda (creates closure instance) but discard the result
		generateLambdaExpressionIr(node.as<LambdaExpressionNode>(), std::string_view{}, LocalVarId{});
		emitAndClearFullExpressionTempDestructors();
	} else {
		puts(node.type_name());
		assert(false && "Unhandled AST node type");
	}
}

void AstToIr::generateCollectedLambdas() {
	// Generate lambdas, processing newly added ones as they appear.
	// Nested lambdas are collected during body generation and will be processed
	// in subsequent iterations of this loop.
	// Example: auto maker = []() { return [](int x) { return x; }; };
	//          When generating maker's body, the inner lambda is collected
	//          and will be processed in the next iteration.

	// Process until no new lambdas are added
	size_t processed_count = 0;
	size_t deferred_scan_start = 0;
	while (true) {
		while (processed_count < collected_lambdas_.size()) {
			// Process from the end (newly added lambdas) backwards
			size_t current_size = collected_lambdas_.size();
			for (size_t i = current_size; i > processed_count; --i) {
				// Re-access via index after normalization to avoid any stale-
				// reference risk (the vector could theoretically reallocate).
				LambdaInfo& stored_lambda_info = collected_lambdas_[i - 1];

				// Generic lambdas are only emitted once an instantiation has provided
				// concrete deduced parameter types. Untouched generic lambdas remain in
				// the deferred list and are generated on demand after a real call site.
				if (stored_lambda_info.is_generic && stored_lambda_info.deduced_auto_types.empty()) {
					continue;
				}
				if (stored_lambda_info.is_generic && stored_lambda_info.generation_id >= kLambdaVariantGenerationBase) {
					// Variant instantiations re-normalize the shared lambda body with
					// their own deduced parameter types immediately before emission.
					stored_lambda_info.normalized_deduced_auto_types_generation = 0;
				}
				sema_.normalizeInstantiatedLambdaBody(stored_lambda_info);

				// Skip if this lambda generation has already been emitted (prevents
				// duplicate definitions while allowing several instantiations).
				if (generated_lambda_ids_.find(stored_lambda_info.generation_id) != generated_lambda_ids_.end()) {
					continue;
				}

				// Copy the LambdaInfo before calling generateLambdaFunctions because that
				// function may push new lambdas which can reallocate the vector and
				// invalidate any references.
				LambdaInfo lambda_info = stored_lambda_info;
				generated_lambda_ids_.insert(lambda_info.generation_id);
				generateLambdaFunctions(lambda_info);
			}
			processed_count = current_size;
		}

		bool generated_deferred_lambda = false;
		for (size_t di = deferred_scan_start; di < collected_lambdas_.size(); ++di) {
			LambdaInfo& stored_lambda_info = collected_lambdas_[di];

			if (!stored_lambda_info.is_generic || stored_lambda_info.deduced_auto_types.empty()) {
				// Only advance the scan window past non-generic lambdas.
				// Generic lambdas with empty deduced_auto_types may become
				// ready later (e.g., a call site in a subsequently generated
				// lambda body populates their deduced types), so they must
				// remain in the scan window.
				if (di == deferred_scan_start && (!stored_lambda_info.is_generic || stored_lambda_info.deduced_auto_types.empty())) {
					deferred_scan_start = di + 1;
				}
				continue;
			}
			if (stored_lambda_info.generation_id >= kLambdaVariantGenerationBase) {
				stored_lambda_info.normalized_deduced_auto_types_generation = 0;
			}
			sema_.normalizeInstantiatedLambdaBody(stored_lambda_info);
			if (generated_lambda_ids_.find(stored_lambda_info.generation_id) != generated_lambda_ids_.end()) {
				continue;
			}

			LambdaInfo lambda_info = stored_lambda_info;
			generated_lambda_ids_.insert(lambda_info.generation_id);
			generateLambdaFunctions(lambda_info);
			generated_deferred_lambda = true;
		}

		if (!generated_deferred_lambda && processed_count >= collected_lambdas_.size()) {
			break;
		}
	}
}

void AstToIr::generateCollectedLocalStructMembers() {
	for (const auto& member_info : collected_local_struct_members_) {
		// A function-local class obeys the same ODR-use rules as a namespace-scope
		// one: implicit special members and in-class inline bodies are emitted only
		// when the enclosing function ODR-uses them.
		const ASTNode& member_node = member_info.member_function_node;
		if (member_node.is<ConstructorDeclarationNode>()) {
			const auto& constructor = member_node.as<ConstructorDeclarationNode>();
			if (shouldDeferImplicitConstructorCodegen(constructor)) {
				continue;
			}
			if (constructor.is_inline() && constructor.is_materialized() &&
				needed_inline_function_nodes_.count(static_cast<const void*>(&constructor)) == 0) {
				continue;
			}
		}
		if (member_node.is<DestructorDeclarationNode>()) {
			const auto& destructor = member_node.as<DestructorDeclarationNode>();
			if (destructor.is_inline() && destructor.is_materialized() &&
				needed_inline_function_nodes_.count(static_cast<const void*>(&destructor)) == 0) {
				continue;
			}
		}
		if (member_node.is<FunctionDeclarationNode>()) {
			const auto& member_function = member_node.as<FunctionDeclarationNode>();
			if (member_function.is_implicit() &&
				(member_info.operator_kind == OverloadableOperator::CopyAssign ||
				 member_info.operator_kind == OverloadableOperator::MoveAssign)) {
				continue;
			}
			if (member_function.is_inline() && member_function.is_materialized() && !member_function.is_implicit() &&
				needed_inline_function_nodes_.count(static_cast<const void*>(&member_function)) == 0) {
				continue;
			}
		}

		// Temporarily restore context
		StringHandle saved_function = current_function_name_;
		current_struct_name_ = member_info.struct_name;
		current_function_name_ = member_info.enclosing_function_name;

		auto current_struct_it = getTypesByNameMap().find(current_struct_name_);
		if (current_struct_it != getTypesByNameMap().end() &&
			(current_struct_it->second->is_incomplete_instantiation_ ||
			 typeIndexContainsDependentPlaceholder(current_struct_it->second->registeredTypeIndex(), kMaxPlaceholderRecursionDepth))) {
			current_function_name_ = saved_function;
			continue;
		}

		// Visit the member function
		visit(member_info.member_function_node);

		// Restore
		current_function_name_ = saved_function;
	}
}

void AstToIr::generateDeferredMemberFunctions() {
	while (true) {
		queueOdrUsedSpecialMembers();
		if (deferred_member_functions_processed_ >= deferred_member_functions_.size()) {
			break;
		}
		DeferredMemberFunctionInfo info = deferred_member_functions_[deferred_member_functions_processed_++];
		StringHandle saved_function = current_function_name_;
		auto saved_namespace = current_namespace_stack_;
		current_struct_name_ = info.struct_name;
		current_function_name_ = StringHandle();
		current_namespace_stack_ = buildNamespaceStackFromHandle(info.namespace_handle);
		try {
			if (info.function_node.is<FunctionDeclarationNode>()) {
				const FunctionDeclarationNode& func = info.function_node.as<FunctionDeclarationNode>();
				// Deferred function entries are expected to arrive fully materialized.
				// Queue feeders normalize/materialize them before enqueue, so reaching
				// this path with a stub indicates a broken sema/codegen contract.
				if (!func.is_materialized()) {
					throw InternalError(std::string(StringBuilder()
						.append("Deferred function queue received unmaterialized function '")
						.append(func.parent_struct_name())
						.append("::")
						.append(func.decl_node().identifier_token().value())
						.append("'")
						.commit()));
				}
				if (func.ownership_phase() != AstOwnershipPhase::SemaNormalized) {
					recordCodegenToParserCallback();
					parser_.enqueuePendingSemanticRootIfNeeded(info.function_node);
					normalizePendingSemanticRoots();
				}
				visitFunctionDeclarationNode(func);
			} else if (info.function_node.is<ConstructorDeclarationNode>()) {
				const ConstructorDeclarationNode& ctor = info.function_node.as<ConstructorDeclarationNode>();
				bool has_unresolved_template_signature = ctor.has_template_parameters();
				for (const ASTNode& parameter : ctor.parameter_nodes()) {
					if (!parameter.is<DeclarationNode>()) {
						continue;
					}
					const TypeSpecifierNode& parameter_type =
						parameter.as<DeclarationNode>().type_specifier_node();
					if (typeSpecStillUsesDependentPlaceholder(parameter_type)) {
						has_unresolved_template_signature = true;
						break;
					}
				}
				if (has_unresolved_template_signature) {
					// A constructor template pattern is an overload-resolution
					// candidate, not a code-generation target.  Only its concrete
					// materializations may enter the deferred emission queue.
					continue;
				}
				if (!ctor.is_materialized()) {
					if (!ctor.is_implicit()) {
						continue;
					}
				}
				if (!ctor.is_materialized() ||
					(!ctor.is_implicit() && ctor.ownership_phase() != AstOwnershipPhase::SemaNormalized)) {
					recordCodegenToParserCallback();
					parser_.enqueuePendingSemanticRootIfNeeded(info.function_node);
					normalizePendingSemanticRoots();
				}
				visitConstructorDeclarationNode(info.function_node.as<ConstructorDeclarationNode>());
			} else if (info.function_node.is<DestructorDeclarationNode>()) {
				const DestructorDeclarationNode& destructor = info.function_node.as<DestructorDeclarationNode>();
				if (!destructor.is_materialized() || destructor.ownership_phase() != AstOwnershipPhase::SemaNormalized) {
					recordCodegenToParserCallback();
					parser_.enqueuePendingSemanticRootIfNeeded(info.function_node);
					normalizePendingSemanticRoots();
				}
				visitDestructorDeclarationNode(destructor);
			} else if (info.function_node.is<TemplateFunctionDeclarationNode>()) {
				const auto& tmpl = info.function_node.as<TemplateFunctionDeclarationNode>();
				if (tmpl.function_declaration().is<FunctionDeclarationNode>()) {
					recordCodegenToParserCallback();
					parser_.enqueuePendingSemanticRootIfNeeded(tmpl.function_declaration());
					normalizePendingSemanticRoots();
					visitFunctionDeclarationNode(tmpl.function_declaration().as<FunctionDeclarationNode>());
				}
			}
		} catch (...) {
			// Restore caller context, then fail loudly. Soft-skipping deferred
			// members left callers with missing definitions / silent wrong objects.
			current_function_name_ = saved_function;
			current_namespace_stack_ = saved_namespace;
			throw;
		}

		current_function_name_ = saved_function;
		current_namespace_stack_ = saved_namespace;
	}
}

void AstToIr::generateCollectedTemplateInstantiations() {
	for (const auto& inst_info : collected_template_instantiations_) {
		generateTemplateInstantiation(inst_info);
	}
}

void AstToIr::generateStaticMemberDeclarations() {
	auto append_bytes = [](unsigned long long value, int size_in_bits, std::vector<char>& target) {
		size_t byte_count = size_in_bits / 8;
		for (size_t i = 0; i < byte_count; ++i) {
			target.push_back(static_cast<char>((value >> (i * 8)) & 0xFF));
		}
	};
	auto evalResultMemberToRaw = [](const ConstExpr::EvalResult& r, TypeCategory member_type) -> unsigned long long {
		if (member_type == TypeCategory::MemberObjectPointer) {
			return ConstExpr::memberObjectPointerObjectRepresentation(r);
		}
		if (member_type == TypeCategory::Float) {
			float fval = static_cast<float>(r.as_double());
			uint32_t fbits = 0;
			std::memcpy(&fbits, &fval, sizeof(float));
			return static_cast<unsigned long long>(fbits);
		}
		if (member_type == TypeCategory::Double || member_type == TypeCategory::LongDouble) {
			double dval = r.as_double();
			unsigned long long dbits = 0;
			std::memcpy(&dbits, &dval, sizeof(double));
			return dbits;
		}
		return evalResultScalarToRaw(r);
	};
	auto writeRawValueAtOffset = [](std::vector<char>& data, size_t offset, size_t byte_count, unsigned long long value) {
		for (size_t i = 0; i < byte_count && (offset + i) < data.size(); ++i) {
			data[offset + i] = static_cast<char>((value >> (i * 8)) & 0xFF);
		}
	};
	static constexpr size_t kPackStructMaxDepth = 64;
	auto packStructEvalResultIntoInitData = [&](auto& self, std::vector<char>& init_data, const StructTypeInfo& struct_info, const ConstExpr::EvalResult& eval_result, size_t base_offset, size_t depth) -> void {
		if (depth >= kPackStructMaxDepth) {
			FLASH_LOG(Codegen, Warning, "packStructEvalResultIntoInitData: recursion depth limit (",
					  kPackStructMaxDepth, ") exceeded, skipping deeper nesting");
			return;
		}
		for (const auto& member : struct_info.members) {
			std::string_view member_name = StringTable::getStringView(member.getName());
			auto it = eval_result.object_member_bindings.find(member_name);
			if (it == eval_result.object_member_bindings.end()) {
				continue;
			}

			const ConstExpr::EvalResult& member_result = it->second;
			// A union group has at most one active member. Writing every bound
			// variant would let an inactive all-zero scalar overwrite the active
			// member, including a data-member pointer's null sentinel.
			if ((struct_info.is_union || member.anonymous_union_group_index.has_value()) && !member_result.is_active_union_member) {
				continue;
			}
			const size_t abs_offset = base_offset + member.offset;
			if (member.is_array && member_result.is_array) {
				CanonicalArrayExtents storage;
				size_t total_elements = 1;
				for (size_t dim : memberArrayExtents(member, storage)) {
					total_elements *= dim;
				}
				if (total_elements == 0) {
					continue;
				}

				if (const TypeInfo* elem_type_info = resolveToConcreteStructTypeInfo(member.type_index)) {
					if (const StructTypeInfo* elem_struct = elem_type_info->getStructInfo()) {
						for (size_t elem_i = 0; elem_i < member_result.array_elements.size() && elem_i < total_elements; ++elem_i) {
							self(self,
								 init_data,
								 *elem_struct,
								 member_result.array_elements[elem_i],
								 abs_offset + elem_i * toSizeT(elem_struct->sizeInBytes()),
								 depth + 1);
						}
						continue;
					}
				}

				const size_t element_size = member.size / total_elements;
				if (!member_result.array_elements.empty()) {
					for (size_t elem_i = 0; elem_i < member_result.array_elements.size() && elem_i < total_elements; ++elem_i) {
						writeRawValueAtOffset(
							init_data,
							abs_offset + elem_i * element_size,
							element_size,
							aggregateMemberLeafRawValue(member, member_result.array_elements[elem_i]));
					}
				} else {
					for (size_t elem_i = 0; elem_i < member_result.array_values.size() && elem_i < total_elements; ++elem_i) {
						writeRawValueAtOffset(
							init_data,
							abs_offset + elem_i * element_size,
							element_size,
							aggregateMemberLeafRawValue(member, ConstExpr::EvalResult::from_int(member_result.array_values[elem_i])));
					}
				}
				continue;
			}

			if (const TypeInfo* member_type_info = resolveToConcreteStructTypeInfo(member.type_index)) {
				if (const StructTypeInfo* nested_struct = member_type_info->getStructInfo();
					nested_struct && !member_result.object_member_bindings.empty()) {
					self(self, init_data, *nested_struct, member_result, abs_offset, depth + 1);
					continue;
				}
			}

			unsigned long long value = aggregateMemberLeafRawValue(member, member_result);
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
				writeRawValueAtOffset(init_data, abs_offset, member.size, existing);
			} else {
				writeRawValueAtOffset(init_data, abs_offset, member.size, value);
			}
		}
	};
	auto makeStaticMemberEvalContext = [&](const StructTypeInfo* context_struct_info) {
		ConstExpr::EvaluationContext ctx = makeEvalContext(*global_symbol_table_);
		ctx.storage_duration = ConstExpr::StorageDuration::Static;
		ctx.struct_info = context_struct_info;
		if (context_struct_info) {
			bool context_loaded = false;
			if (context_struct_info->own_type_index_.has_value()) {
				if (const TypeInfo* ti = tryGetTypeInfo(*context_struct_info->own_type_index_)) {
					ConstExpr::Evaluator::load_template_bindings_from_type(ti, ctx);
					context_loaded = !ctx.template_param_names.empty() || !ctx.template_args.empty();
				}
			}

			if (!context_loaded) {
				if (const LazyClassInstantiationInfo* lazy_class_info =
						LazyClassInstantiationRegistry::getInstance().getLazyClassInfo(context_struct_info->name)) {
					ctx.template_args = lazy_class_info->template_args;
					ctx.template_param_names.reserve(lazy_class_info->template_params.size());
					for (const auto& template_param : lazy_class_info->template_params) {
						ctx.template_param_names.push_back(template_param.name());
					}
				}
			}
		}
		return ctx;
	};
	auto evaluate_static_initializer = [&](const ASTNode& expr_node, unsigned long long& out_value, const StructTypeInfo* struct_info) -> bool {
		ConstExpr::EvaluationContext ctx = makeStaticMemberEvalContext(struct_info);
		auto eval_result = ConstExpr::Evaluator::evaluate(expr_node, ctx);
		if (!eval_result.success()) {
			if (struct_info && expr_node.is<ExpressionNode>()) {
				const auto& expr = expr_node.as<ExpressionNode>();
				if (const auto* qualified_id = std::get_if<QualifiedIdentifierNode>(&expr);
					qualified_id != nullptr &&
					struct_info->name.isValid()) {
					auto build_textual_member_chain = [&](std::string_view original_ns) {
						std::optional<std::vector<QualifiedTypeMemberAccess>> member_chain;
						size_t first_colon = original_ns.find("::");
						if (first_colon == std::string_view::npos ||
							first_colon + 2 >= original_ns.size()) {
							return member_chain;
						}
						recordCodegenToParserCallback();
						member_chain = parser_.buildQualifiedTypeMemberChainForLookup(
							original_ns.substr(first_colon + 2));
						if (member_chain->empty()) {
							member_chain.reset();
						}
						return member_chain;
					};
					auto build_record_member_chain = [&](const QualifiedIdentifierNode& source_qid) {
						std::optional<std::vector<QualifiedTypeMemberAccess>> member_chain;
						const TypeInfo::DependentQualifiedNameRecord* dependent_record =
							source_qid.dependentQualifiedName();
						if (dependent_record == nullptr ||
							dependent_record->member_chain.empty()) {
							return member_chain;
						}

						size_t member_count = dependent_record->member_chain.size();
						if (dependent_record->member_chain.back().name == source_qid.nameHandle()) {
							--member_count;
						}
						if (member_count == 0) {
							return member_chain;
						}

						member_chain.emplace();
						member_chain->reserve(member_count);
						for (size_t member_index = 0; member_index < member_count; ++member_index) {
							const auto& member_record = dependent_record->member_chain[member_index];
							QualifiedTypeMemberAccess member_access;
							member_access.member_name = member_record.name;
							if (member_record.has_template_arguments) {
								std::vector<TemplateTypeArg> member_args;
								member_args.reserve(member_record.template_arguments.size());
								for (const TypeInfo::TemplateArgInfo& stored_arg :
									 member_record.template_arguments) {
									TemplateTypeArg member_arg = toTemplateTypeArg(stored_arg);
									if (member_arg.is_dependent || member_arg.is_pack) {
										return std::optional<std::vector<QualifiedTypeMemberAccess>>{};
									}
									member_args.push_back(std::move(member_arg));
								}
								member_access.has_template_arguments = true;
								member_access.template_arguments =
									&gChunkedAnyStorage.emplace_back<std::vector<TemplateTypeArg>>(
										std::move(member_args));
							}
							member_chain->push_back(std::move(member_access));
						}
						return member_chain;
					};
					auto member_chains_match = [](
						const std::vector<QualifiedTypeMemberAccess>& candidate_chain,
						size_t candidate_start,
						const std::vector<QualifiedTypeMemberAccess>& textual_chain) {
						if (candidate_start > candidate_chain.size() ||
							candidate_chain.size() - candidate_start != textual_chain.size()) {
							return false;
						}
						for (size_t member_index = 0; member_index < textual_chain.size(); ++member_index) {
							if (candidate_chain[candidate_start + member_index].member_name !=
								textual_chain[member_index].member_name) {
								return false;
							}
						}
						return true;
					};
					auto build_member_chain = [&]() {
						std::string_view original_ns =
							gNamespaceRegistry.getQualifiedName(qualified_id->namespace_handle());
						std::optional<std::vector<QualifiedTypeMemberAccess>> textual_chain =
							build_textual_member_chain(original_ns);
						if (!textual_chain.has_value()) {
							return textual_chain;
						}
						std::optional<std::vector<QualifiedTypeMemberAccess>> record_chain =
							build_record_member_chain(*qualified_id);
						if (record_chain.has_value()) {
							if (member_chains_match(*record_chain, 0, *textual_chain)) {
								return record_chain;
							}
							if (!record_chain->empty() &&
								member_chains_match(*record_chain, 1, *textual_chain)) {
								record_chain->erase(record_chain->begin());
								return record_chain;
							}
						}
						return textual_chain;
					};
					auto evaluate_resolved_static_member = [&](
						const TypeInfo* resolved_owner_type,
						const StructTypeInfo* fallback_context_struct_info) {
						if (resolved_owner_type == nullptr ||
							!resolved_owner_type->name().isValid()) {
							return false;
						}
						NamespaceHandle rebound_ns_handle = gNamespaceRegistry.getOrCreateNamespace(
							NamespaceRegistry::GLOBAL_NAMESPACE,
							resolved_owner_type->name());
						QualifiedIdentifierNode& rebound_qid =
							gChunkedAnyStorage.emplace_back<QualifiedIdentifierNode>(
								rebound_ns_handle,
								qualified_id->identifier_token());
						if (qualified_id->has_template_arguments()) {
							rebound_qid.set_template_arguments(
								std::vector<ASTNode>(
									qualified_id->template_arguments().begin(),
									qualified_id->template_arguments().end()));
						}
						ExpressionNode& rebound_expr =
							gChunkedAnyStorage.emplace_back<ExpressionNode>(rebound_qid);
						const StructTypeInfo* resolved_owner_struct_info =
							resolved_owner_type->getStructInfo();
						ConstExpr::EvaluationContext rebound_ctx =
							makeStaticMemberEvalContext(
								resolved_owner_struct_info != nullptr
									? resolved_owner_struct_info
									: fallback_context_struct_info);
						auto rebound_result = ConstExpr::Evaluator::evaluate(
							ASTNode(&rebound_expr),
							rebound_ctx);
						if (rebound_result.success()) {
							eval_result = std::move(rebound_result);
							return true;
						}
						return false;
					};
					auto evaluate_from_root = [&](
						const StructTypeInfo* root_struct_info,
						const std::vector<QualifiedTypeMemberAccess>& member_chain) {
						if (root_struct_info == nullptr ||
							!root_struct_info->name.isValid()) {
							return false;
						}
						recordCodegenToParserCallback();
						const TypeInfo* resolved_owner_type =
							parser_.resolveBaseClassMemberTypeChainForLookup(
								StringTable::getStringView(root_struct_info->name),
								member_chain);
						return evaluate_resolved_static_member(
							resolved_owner_type,
							root_struct_info);
					};

					std::optional<std::vector<QualifiedTypeMemberAccess>> member_chain =
						build_member_chain();
					if (member_chain.has_value()) {
						evaluate_from_root(struct_info, *member_chain);
					}
					if (!eval_result.success() &&
						!struct_info->base_classes.empty()) {
						for (const auto& base_class : struct_info->base_classes) {
							if (!base_class.type_index.is_valid()) {
								continue;
							}
							const StructTypeInfo* base_struct_info =
								tryGetStructTypeInfo(base_class.type_index);
							if (base_struct_info == nullptr) {
								continue;
							}
							if (member_chain.has_value() &&
								evaluate_from_root(base_struct_info, *member_chain)) {
								break;
							}
							ConstExpr::EvaluationContext base_ctx =
								makeStaticMemberEvalContext(base_struct_info);
							auto base_eval_result =
								ConstExpr::Evaluator::evaluate(expr_node, base_ctx);
							if (base_eval_result.success()) {
								eval_result = std::move(base_eval_result);
								break;
							}
						}
					}
				}
				if (auto call_info = CallInfo::tryFrom(expr)) {
					StringHandle func_name_handle = call_info->declaration->identifier_token().handle();

					// The first ConstExpr::Evaluator pass above already materializes any
					// needed lazy member bodies through sema. This retry only rebuilds the
					// static-initializer lookup context (symbol-table rebind + template
					// bindings) so the selected static member call becomes resolvable here.

					const ASTNode* member_function_node = nullptr;
					const FunctionDeclarationNode* member_function_decl = nullptr;
					for (const auto& member_func : struct_info->member_functions) {
						if (member_func.getName() != func_name_handle || !member_func.function_decl.is<FunctionDeclarationNode>()) {
							continue;
						}

						const auto& func_decl = member_func.function_decl.as<FunctionDeclarationNode>();
						if (!func_decl.is_static() || !func_decl.is_materialized() ||
							func_decl.parameter_nodes().size() != call_info->arguments->size()) {
							continue;
						}

						member_function_node = &member_func.function_decl;
						member_function_decl = &func_decl;
						break;
					}

					if (member_function_node) {
						global_symbol_table_->enter_scope(ScopeType::Block);
						global_symbol_table_->insert(call_info->declaration->identifier_token().value(), *member_function_node);

						ConstExpr::EvaluationContext rebound_ctx = makeEvalContext(*global_symbol_table_);
						rebound_ctx.storage_duration = ConstExpr::StorageDuration::Static;
						rebound_ctx.template_param_names = ctx.template_param_names;
						rebound_ctx.template_args = ctx.template_args;
						if (rebound_ctx.template_param_names.empty() && rebound_ctx.template_args.empty() && member_function_decl) {
							// Try type-owned instantiation context first
							auto parent_struct_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(member_function_decl->parent_struct_name()));
							const TypeInfo* parent_struct_type = parent_struct_it != getTypesByNameMap().end() ? parent_struct_it->second : nullptr;
							if (parent_struct_type) {
								ConstExpr::Evaluator::load_template_bindings_from_type(parent_struct_type, rebound_ctx);
							}
#ifndef NDEBUG
							if (rebound_ctx.template_param_names.empty() && rebound_ctx.template_args.empty() &&
								parent_struct_type && parent_struct_type->isTemplateInstantiation()) {
								assert(false && "Static member rebound evaluation missing parent InstantiationContext");
							}
#endif
						}

						auto rebound_result = ConstExpr::Evaluator::evaluate(expr_node, rebound_ctx);
						global_symbol_table_->exit_scope();
						if (rebound_result.success()) {
							eval_result = std::move(rebound_result);
						}
					}
				}
			}
		}
		if (!eval_result.success()) {
			return false;
		}

		if (const auto* ull_val = std::get_if<unsigned long long>(&eval_result.value)) {
			out_value = *ull_val;
			return true;
		}
		if (const auto* ll_val = std::get_if<long long>(&eval_result.value)) {
			out_value = static_cast<unsigned long long>(*ll_val);
			return true;
		}
		if (const auto* b_val = std::get_if<bool>(&eval_result.value)) {
			out_value = *b_val ? 1ULL : 0ULL;
			return true;
		}
		if (const auto* d_val = std::get_if<double>(&eval_result.value)) {
			double d = *d_val;
			out_value = static_cast<unsigned long long>(d);
			return true;
		}

		return false;
	};
	auto evalAggregateLeafToRaw = [&](const ASTNode& leaf_expr, TypeCategory target_type, const StructTypeInfo* context_struct_info) -> unsigned long long {
		unsigned long long leaf_value = 0;
		if (evaluate_static_initializer(leaf_expr, leaf_value, context_struct_info)) {
			auto evalFloatingLeaf = [&]() -> std::optional<ConstExpr::EvalResult> {
				if (target_type != TypeCategory::Float &&
					target_type != TypeCategory::Double &&
					target_type != TypeCategory::LongDouble) {
					return std::nullopt;
				}
				ConstExpr::EvaluationContext ctx = makeStaticMemberEvalContext(context_struct_info);
				auto eval_result = ConstExpr::Evaluator::evaluate(leaf_expr, ctx);
				if (!eval_result.success()) {
					return std::nullopt;
				}
				return eval_result;
			};
			if (target_type == TypeCategory::Float) {
				if (auto eval_result = evalFloatingLeaf()) {
					float f = static_cast<float>(eval_result->as_double());
					uint32_t f_bits;
					std::memcpy(&f_bits, &f, sizeof(float));
					return f_bits;
				}
			} else if (target_type == TypeCategory::Double || target_type == TypeCategory::LongDouble) {
				if (auto eval_result = evalFloatingLeaf()) {
					double d = eval_result->as_double();
					unsigned long long bits;
					std::memcpy(&bits, &d, sizeof(double));
					return bits;
				}
			}
			return leaf_value;
		}
		return 0;
	};

	auto isDependentStaticInitTypeInfo = [](const TypeInfo* type_info) {
		if (type_info == nullptr) {
			return false;
		}
		return type_info->isDependentPlaceholder() ||
			   type_info->is_incomplete_instantiation_ ||
			   type_info->hasDependentQualifiedName() ||
			   type_info->isTemplatePlaceholder();
	};
	auto isTemplateOwnedOrDependentTypeInfo = [&](const TypeInfo* type_info) {
		return isDependentStaticInitTypeInfo(type_info) ||
			   (type_info != nullptr &&
				(type_info->isTemplateInstantiation() || type_info->hasInstantiationContext()));
	};
	auto isTemplateOwnedOrDependentTypeName = [&](StringHandle type_name_handle) {
		if (!type_name_handle.isValid()) {
			return false;
		}
		if (gTemplateRegistry.lookupTemplate(type_name_handle).has_value()) {
			return true;
		}
		if (gTemplateRegistry.isPatternStructName(type_name_handle)) {
			return true;
		}
		std::string_view type_name_view = StringTable::getStringView(type_name_handle);
		size_t separator = type_name_view.size();
		while ((separator = type_name_view.rfind("::", separator)) != std::string_view::npos) {
			std::string_view owner_name_view = type_name_view.substr(0, separator);
			StringHandle owner_name_handle = StringTable::getOrInternStringHandle(owner_name_view);
			if (gTemplateRegistry.lookupTemplate(owner_name_handle).has_value()) {
				return true;
			}
			if (gTemplateRegistry.isPatternStructName(owner_name_handle)) {
				return true;
			}
			if (auto owner_it = getTypesByNameMap().find(owner_name_handle);
				owner_it != getTypesByNameMap().end() &&
				isTemplateOwnedOrDependentTypeInfo(owner_it->second)) {
				return true;
			}
			if (separator == 0) {
				break;
			}
			--separator;
		}
		return false;
	};
	auto hasUnsubstitutedTemplateDependency = [&](const ASTNode& initializer, const StructTypeInfo* owner_struct) -> bool {
		auto hasUnresolvedTypeSpecifier = [&](const ASTNode& node) {
			if (!node.is<TypeSpecifierNode>()) {
				return false;
			}

			const auto& type_spec = node.as<TypeSpecifierNode>();
			const TypeIndex type_index = type_spec.type_index();
			if (type_index.needsTypeIndex()) {
				if (!type_index.is_valid()) {
					return true;
				}
				return isDependentStaticInitTypeInfo(tryGetTypeInfo(type_index));
			}
			return false;
		};

		return RebindStaticMemberAst::visitASTUntil(initializer, [&](const ASTNode& current) {
			if (current.is<SizeofPackNode>() || current.is<TemplateParameterReferenceNode>()) {
				return true;
			}
			if (hasUnresolvedTypeSpecifier(current)) {
				return true;
			}

			if (current.is<IdentifierNode>()) {
				const auto& identifier = current.as<IdentifierNode>();
				if (global_symbol_table_->lookup(identifier.name()).has_value()) {
					return false;
				}

				StringHandle member_name_handle = identifier.getOrInternNameHandle();
				if (owner_struct != nullptr &&
					owner_struct->findStaticMemberRecursive(member_name_handle).first != nullptr) {
					return false;
				}

				return true;
			}

			auto qualifiedIdentifierHasDependency = [&](const QualifiedIdentifierNode& qualified_id) {
					NamespaceHandle ns_handle = qualified_id.namespace_handle();
					if (ns_handle.isGlobal()) {
						return false;
					}
					if (global_symbol_table_ != nullptr &&
						global_symbol_table_->has_namespace_symbols(ns_handle)) {
						return false;
					}
					StringHandle owner_handle = gNamespaceRegistry.getQualifiedNameHandle(ns_handle);
					if (!owner_handle.isValid()) {
						owner_handle = StringTable::getOrInternStringHandle(gNamespaceRegistry.getName(ns_handle));
					}
					if (!owner_handle.isValid()) {
						return false;
					}
					std::string_view owner_name_view = StringTable::getStringView(owner_handle);
					if (owner_name_view.find('$') != std::string_view::npos) {
						return true;
					}

					if (const TypeInfo* owner_type = lookupTypeInCurrentContext(owner_handle)) {
						if (!isTemplateOwnedOrDependentTypeInfo(owner_type)) {
							return false;
						}
						return true;
					}
					if (auto type_it = getTypesByNameMap().find(owner_handle);
						type_it != getTypesByNameMap().end()) {
						return isTemplateOwnedOrDependentTypeInfo(type_it->second);
					}
					if (gTemplateRegistry.lookupTemplate(owner_handle).has_value()) {
						return false;
					}
					return true;
			};
			if (current.is<QualifiedIdentifierNode>()) {
				return qualifiedIdentifierHasDependency(current.as<QualifiedIdentifierNode>());
			}
			if (current.is<ExpressionNode>()) {
				const ExpressionNode& expr = current.as<ExpressionNode>();
				if (std::holds_alternative<QualifiedIdentifierNode>(expr)) {
					return qualifiedIdentifierHasDependency(std::get<QualifiedIdentifierNode>(expr));
				}
			}

			if (current.is<SizeofExprNode>()) {
				const auto& sizeof_expr = current.as<SizeofExprNode>();
				return sizeof_expr.is_type() && hasUnresolvedTypeSpecifier(sizeof_expr.type_or_expr());
			}

			if (current.is<AlignofExprNode>()) {
				const auto& alignof_expr = current.as<AlignofExprNode>();
				return alignof_expr.is_type() && hasUnresolvedTypeSpecifier(alignof_expr.type_or_expr());
			}

			return false;
		});
	};
	auto hasMissingQualifiedOwner = [&](const ASTNode& initializer) -> bool {
		return RebindStaticMemberAst::visitASTUntil(initializer, [&](const ASTNode& current) {
			const QualifiedIdentifierNode* qualified_id_ptr = nullptr;
			if (current.is<QualifiedIdentifierNode>()) {
				qualified_id_ptr = &current.as<QualifiedIdentifierNode>();
			} else if (current.is<ExpressionNode>()) {
				const ExpressionNode& expr = current.as<ExpressionNode>();
				if (std::holds_alternative<QualifiedIdentifierNode>(expr)) {
					qualified_id_ptr = &std::get<QualifiedIdentifierNode>(expr);
				}
			}
			if (qualified_id_ptr == nullptr) {
				return false;
			}
			const auto& qualified_id = *qualified_id_ptr;
			NamespaceHandle ns_handle = qualified_id.namespace_handle();
			if (ns_handle.isGlobal()) {
				return false;
			}
			if (global_symbol_table_ != nullptr &&
				global_symbol_table_->has_namespace_symbols(ns_handle)) {
				return false;
			}
			StringHandle owner_handle = gNamespaceRegistry.getQualifiedNameHandle(ns_handle);
			if (!owner_handle.isValid()) {
				owner_handle = StringTable::getOrInternStringHandle(gNamespaceRegistry.getName(ns_handle));
			}
			if (!owner_handle.isValid()) {
				return false;
			}
			if (auto type_it = getTypesByNameMap().find(owner_handle);
				type_it != getTypesByNameMap().end()) {
				return isDependentStaticInitTypeInfo(type_it->second);
			}
			return !gTemplateRegistry.lookupTemplate(owner_handle).has_value();
		});
	};

	for (const auto& [type_name, type_info] : getTypesByNameMap()) {
		if (!type_info->isStruct()) {
			continue;
		}
		// Skip pattern structs - they're templates and shouldn't generate code
		if (gTemplateRegistry.isPatternStructName(type_name)) {
			continue;
		}
		if (gTemplateRegistry.lookupTemplate(type_name).has_value()) {
			continue;
		}

		// Skip structs with incomplete instantiation - they have unresolved template params
		if (type_info->is_incomplete_instantiation_) {
			FLASH_LOG(Codegen, Debug, "Skipping struct '", StringTable::getStringView(type_name), "' (incomplete instantiation)");
			continue;
		}

		// Skip if we've already processed this TypeInfo pointer
		// (same struct can be registered under multiple keys in getTypesByNameMap())
		if (processed_type_infos_.count(type_info) > 0) {
			continue;
		}
		processed_type_infos_.insert(type_info);

		const StructTypeInfo* struct_info = type_info->getStructInfo();
		if (!struct_info) {
			continue;
		}

		// Generate static members that this struct directly owns
		if (!struct_info->static_members.empty()) {
			for (const auto& static_member : struct_info->static_members) {
				StringHandle static_member_owner_name = type_info->name();
				bool static_member_owner_is_template_dependent =
					type_info->isTemplateInstantiation() ||
					type_info->is_incomplete_instantiation_ ||
					type_info->hasInstantiationContext() ||
					type_info->hasDependentQualifiedName() ||
					type_info->isDependentPlaceholder() ||
					isTemplateOwnedOrDependentTypeName(static_member_owner_name) ||
					gTemplateRegistry.lookupTemplate(static_member_owner_name).has_value();

				// A pure declaration inside an uninstantiated template pattern
				// (including a plain nested class of a class template) has no
				// storage of its own; its instantiated definitions emit it.
				if (!type_info->isTemplateInstantiation() && !type_info->hasInstantiationContext() && isTemplateOwnedOrDependentTypeName(static_member_owner_name) &&
					!static_member.initializer.has_value() && !static_member.normalized_init.has_value()) {
					continue;
				}

				bool unresolved_identifier_initializer = false;
				// Skip static members with unsubstituted template parameters, identifiers, or sizeof...
				// These are in pattern templates and should only generate code when instantiated
				if (static_member.initializer.has_value() && static_member.initializer->is<ExpressionNode>()) {
					const ExpressionNode& expr = static_member.initializer->as<ExpressionNode>();
					if (std::holds_alternative<SizeofPackNode>(expr)) {
						// This is an uninstantiated template - skip
						if (static_member_owner_is_template_dependent) {
							FLASH_LOG(Codegen, Debug, "Skipping static member '", static_member.getName(),
									  "' with unsubstituted sizeof... in type '", type_name, "'");
							continue;
						}
					}
					if (std::holds_alternative<TemplateParameterReferenceNode>(expr)) {
						// Template parameter not substituted - this is a template pattern, not an instantiation
						// Skip it (instantiated versions will have NumericLiteralNode instead)
						if (static_member_owner_is_template_dependent) {
							const auto& tparam = std::get<TemplateParameterReferenceNode>(expr);
							FLASH_LOG(Codegen, Debug, "Skipping static member '", static_member.getName(),
									  "' with unsubstituted template parameter '", tparam.param_name(),
									  "' in type '", type_name, "'");
							continue;
						}
					}
					// Also skip IdentifierNode that looks like an unsubstituted template parameter
					// (pattern templates may have IdentifierNode instead of TemplateParameterReferenceNode)
					if (std::holds_alternative<IdentifierNode>(expr)) {
						const auto& id = std::get<IdentifierNode>(expr);
						// If the identifier is not in the global symbol table and is a simple name (no qualified access),
						// it's likely an unsubstituted template parameter - skip it
						// Instantiated templates will have NumericLiteralNode or other concrete expressions
						auto symbol = global_symbol_table_->lookup(id.name());
						// Also try resolved name (e.g. qualified name set by sema binding)
						if (!symbol.has_value() && id.resolved_name().isValid()) {
							symbol = global_symbol_table_->lookup(id.resolved_name());
						}
						// Also try namespace-qualified lookup for identifiers from the struct's namespace
						// (e.g. enum enumerators like 'denorm_absent' that live in the same namespace as the struct)
						if (!symbol.has_value() && struct_info != nullptr) {
							NamespaceHandle ns_handle = struct_info->getNamespaceHandle();
							if (ns_handle.isValid() && !ns_handle.isGlobal()) {
								symbol = global_symbol_table_->lookup_qualified(ns_handle, id.name());
							}
						}
						if (!symbol.has_value()) {
							bool is_current_struct_static_member = false;
							if (struct_info != nullptr) {
								StringHandle member_name_handle = id.getOrInternNameHandle();
								is_current_struct_static_member =
									struct_info->findStaticMemberRecursive(member_name_handle).first != nullptr;
							}
							if (is_current_struct_static_member) {
								FLASH_LOG(Codegen, Debug, "Static member '", static_member.getName(),
										  "' references same-struct static member '", id.name(),
										  "' in type '", type_name, "'; deferring to constexpr evaluation");
							} else {
								unresolved_identifier_initializer = true;
							}
						}
					}
				}

				// Build the qualified name for deduplication
				// Use type_info->name() (the canonical name) instead of type_name (the lookup key)
				// This ensures consistency when the same TypeInfo is registered under multiple names
				// (e.g., "result_true" and "detail::result_true" both point to the same TypeInfo)
				StringBuilder qualified_name_sb;
				qualified_name_sb.append(StringTable::getStringView(static_member_owner_name)).append("::").append(static_member.getName());
				std::string_view qualified_name = qualified_name_sb.commit();
				StringHandle name_handle = StringTable::getOrInternStringHandle(qualified_name);
				const NameMangling::MangledName canonical_symbol = NameMangling::tryGenerateCanonicalDataMemberSymbolName(
					*type_info, static_member, NameMangling::tryGetStaticMemberDeclaredTypeSyntax(static_member));
				const StringHandle emission_name = canonical_symbol.empty() ? name_handle : static_cast<StringHandle>(canonical_symbol);
				if (emission_name != name_handle) {
					global_variable_names_[name_handle] = emission_name;
				}

				// Skip if already emitted
				if (!claimGlobalStorageEmission(emission_name)) {
					continue;
				}

				GlobalVariableDeclOp op;
				CanonicalArrayExtents storage;
				const std::span<const size_t> dimensions = staticMemberArrayExtents(static_member, storage);
				bool allowNormalizedWriteBack = true;
				op.type_index = static_member.type_index;
				op.binding = NameMangling::isTranslationUnitLocalClassOwner(*type_info)
					? GlobalDataBinding::TranslationUnitLocal
					: GlobalDataBinding::External;
				op.size_in_bits = SizeInBits{static_cast<int>(static_member.size * 8)};
				// A non-projectable ordered pointer object is pointer-sized; the
				// flat member size only reflects the base type.
				if (std::optional<TypeSpecifierNode> ordered_type =
						orderedTypeFromStaticMemberDeclaration(static_member);
					ordered_type.has_value() &&
					ordered_type->runtime_pointer_depth() > 0) {
					op.size_in_bits = SizeInBits{static_cast<int>(sizeof(void*)) * 8};
				}
				// If size is 0 for struct-like types, look up from resolved struct info.
				if (!op.size_in_bits.is_set()) {
					if (const StructTypeInfo* member_si = tryGetStructTypeInfo(static_member.type_index)) {
						size_t total_size = toSizeT(member_si->sizeInBytes());
						if (static_member.is_array) {
							for (size_t dim_size : dimensions) {
								total_size *= dim_size;
							}
						}
						op.size_in_bits = SizeInBits{static_cast<int>(total_size * 8)};
					}
				}
				op.var_name = emission_name;

				// Check if static member has an initializer
				op.is_initialized = static_member.initializer.has_value() || unresolved_identifier_initializer;
				bool defer_constexpr_initializer = false;

				// Phase C: if a NormalizedInitializer with pre-packed bytes exists, use it
				// directly and skip all AST-based classification / evaluation.
				if (static_member.normalized_init.has_value() && static_member.normalized_init->isConstant()) {
					op.is_initialized = true;
					op.init_data = static_member.normalized_init->constant_bytes;
					FLASH_LOG(Codegen, Debug, "Using pre-materialized NormalizedInitializer for static member '",
							  qualified_name, "' (", op.init_data.size(), " bytes)");
				} else if (static_member.normalized_init.has_value() &&
						   static_member.normalized_init->kind == NormalizedInitializer::Kind::Relocation) {
					op.is_initialized = true;
					op.reloc_target = static_member.normalized_init->reloc_target;
					size_t byte_count = op.size_in_bits.value / 8;
					op.init_data.resize(byte_count, 0);
					FLASH_LOG(Codegen, Debug, "Using pre-materialized relocation for static member '", qualified_name, "'");
				} else {
				// No pre-packed NormalizedInitializer was available, so classify the
				// user-written initializer AST directly.
				auto zero_initialize = [&]() {
					size_t byte_count = op.size_in_bits.value / 8;
					fillStaticStorageZeroRepresentation(op.init_data, static_member.type_index, static_member.canonical_type_id, byte_count);
				};
				auto can_defer_constexpr_initializer = [&]() {
					if (!static_member.initializer.has_value()) {
						return false;
					}
					if (!static_member_owner_is_template_dependent) {
						return false;
					}
					if (hasUnsubstitutedTemplateDependency(*static_member.initializer, struct_info)) {
						return true;
					}
					return hasMissingQualifiedOwner(*static_member.initializer);
				};
				auto fail_constexpr_initializer = [&](std::string_view reason) {
					if (static_member.isStaticConstexpr()) {
						if (can_defer_constexpr_initializer()) {
							defer_constexpr_initializer = true;
							return;
						}
						const std::string message =
							std::string("static constexpr member initializer for '") +
							std::string(qualified_name) +
							"' is not a constant expression: " +
							std::string(reason);
						SourceLocation location{};
						if (static_member.declaration.has_value()) {
							const DeclarationNode* declaration = nullptr;
							if (static_member.declaration->is<DeclarationNode>()) {
								declaration = &static_member.declaration->as<DeclarationNode>();
							} else if (static_member.declaration->is<VariableDeclarationNode>()) {
								declaration = &static_member.declaration->as<VariableDeclarationNode>().declaration();
							}
							if (declaration != nullptr) {
								location = SourceLocation::fromToken(declaration->identifier_token());
							}
						}
						throw makeStructuredCompileError(
							context_->diagnostics(),
							DiagnosticId::ConstexprStaticMemberInitializerNotConstant,
							DiagnosticSeverity::Error,
							location,
							message,
							{});
					}
				};
				auto write_back_constant_bytes = [&]() {
					if (!defer_constexpr_initializer && !op.init_data.empty()) {
						if (StructStaticMember* mutable_member =
								const_cast<StructTypeInfo*>(struct_info)->findStaticMember(static_member.getName())) {
							NormalizedInitializer ni;
							ni.kind = NormalizedInitializer::Kind::ConstantBytes;
							ni.constant_bytes = op.init_data;
							mutable_member->normalized_init = std::move(ni);
							FLASH_LOG(Codegen, Debug, "Wrote back aggregate NormalizedInitializer for '", qualified_name, "' (", op.init_data.size(), " bytes)");
						}
					}
				};
				if (unresolved_identifier_initializer) {
					FLASH_LOG(Codegen, Debug, "Initializer unresolved; zero-initializing static member '", qualified_name, "'");
					fail_constexpr_initializer("initializer is unresolved");
					allowNormalizedWriteBack = false;
					zero_initialize();
				} else if (op.is_initialized) {
					if (static_member.initializer->is<InitializerListNode>()) {
						const StructTypeInfo* static_struct_info = tryGetStructTypeInfo(static_member.type_index);
						if (static_member.is_array && !dimensions.empty() && static_struct_info) {
							const auto& init_list = static_member.initializer->as<InitializerListNode>();
							size_t total_elements = 1;
							for (size_t dim_size : dimensions) {
								total_elements *= dim_size;
							}
							size_t element_size = toSizeT(static_struct_info->sizeInBytes());
							fillStaticStorageZeroRepresentation(op.init_data, static_member.type_index, static_member.canonical_type_id,
								element_size * total_elements);

							auto pack_struct_array_level =
								[&](const auto& self, const InitializerListNode& current_list, size_t dim_index, size_t base_offset) -> void {
								const size_t current_dim = dimensions[dim_index];
								if (dim_index + 1 == dimensions.size()) {
									size_t element_index = 0;
									for (const ASTNode& node : current_list.initializers()) {
										if (element_index >= current_dim) {
											throwTooManyInitializers(*context_, "Too many initializers for array");
										}
										std::vector<char> element_bytes(element_size, 0);
										if (node.is<InitializerListNode>()) {
											ConstExpr::EvaluationContext element_ctx = makeStaticMemberEvalContext(struct_info);
											ConstExpr::EvalResult object_result = materializeStructInitializerForStaticStorage(
												*static_struct_info,
												static_member.type_index,
												node.as<InitializerListNode>(),
												element_ctx);
											if (!object_result.success()) {
												fail_constexpr_initializer(
													object_result.error_message.empty()
														? "struct-array element initializer did not evaluate"
														: std::string_view(object_result.error_message));
												auto eval_leaf = [&](const ASTNode& leaf_expr, TypeCategory target_type) {
													return evalAggregateLeafToRaw(leaf_expr, target_type, struct_info);
												};
												fillAggregateInitData(
													element_bytes,
													*static_struct_info,
													node.as<InitializerListNode>(),
													eval_leaf);
												std::copy(
													element_bytes.begin(),
													element_bytes.end(),
													op.init_data.begin() + static_cast<std::ptrdiff_t>(base_offset + element_index * element_size));
												element_index++;
												continue;
											}
											packStructEvalResultIntoInitData(
												packStructEvalResultIntoInitData,
												element_bytes,
												*static_struct_info,
												object_result,
												0,
												0);
										} else {
											ConstExpr::EvaluationContext eval_ctx = makeEvalContext(*global_symbol_table_);
											eval_ctx.storage_duration = ConstExpr::StorageDuration::Static;
											eval_ctx.struct_info = struct_info;
											if (struct_info && struct_info->own_type_index_.has_value()) {
												if (const TypeInfo* ti = tryGetTypeInfo(*struct_info->own_type_index_)) {
													ConstExpr::Evaluator::load_template_bindings_from_type(ti, eval_ctx);
												}
											}

											ConstExpr::EvalResult object_result = ConstExpr::Evaluator::evaluate(node, eval_ctx);
											if (!object_result.success() || object_result.object_member_bindings.empty()) {
												throw InternalError("Expected constexpr struct initializer for array element");
											}
											packStructEvalResultIntoInitData(
												packStructEvalResultIntoInitData,
												element_bytes,
												*static_struct_info,
												object_result,
												0,
												0);
										}
										std::copy(
											element_bytes.begin(),
											element_bytes.end(),
											op.init_data.begin() + static_cast<std::ptrdiff_t>(base_offset + element_index * element_size));
										element_index++;
									}
									return;
								}

								size_t subarray_elements = 1;
								for (size_t next_dim = dim_index + 1; next_dim < dimensions.size(); ++next_dim) {
									subarray_elements *= dimensions[next_dim];
								}
								size_t subarray_size = subarray_elements * element_size;
								size_t subarray_index = 0;
								for (const ASTNode& node : current_list.initializers()) {
									if (subarray_index >= current_dim) {
										throwTooManyInitializers(*context_, "Too many initializers for array");
									}
									if (!node.is<InitializerListNode>()) {
										throw InternalError("Expected braced initializer for array subobject");
									}
									self(self, node.as<InitializerListNode>(), dim_index + 1, base_offset + subarray_index * subarray_size);
									subarray_index++;
								}
							};

							pack_struct_array_level(pack_struct_array_level, init_list, 0, 0);
							FLASH_LOG(Codegen, Debug, "Packed struct-array initializer for static member '", qualified_name, "' (", op.init_data.size(), " bytes)");
							write_back_constant_bytes();
						} else if (static_struct_info) {
							FLASH_LOG(Codegen, Debug, "Aggregate static member '", qualified_name,
									  "': struct total_size=", static_struct_info->sizeInBytes(),
									  ", members=", static_struct_info->members.size(),
									  ", type_index=", static_member.type_index.index());
							fillStaticStorageZeroRepresentation(op.init_data, static_member.type_index, static_member.canonical_type_id,
								toSizeT(static_struct_info->sizeInBytes()));
							ConstExpr::EvaluationContext object_ctx = makeStaticMemberEvalContext(struct_info);
							ConstExpr::EvalResult object_result = materializeStructInitializerForStaticStorage(
								*static_struct_info,
								static_member.type_index,
								static_member.initializer->as<InitializerListNode>(),
								object_ctx);
							if (object_result.success()) {
								packStructEvalResultIntoInitData(
									packStructEvalResultIntoInitData,
									op.init_data,
									*static_struct_info,
									object_result,
									0,
									0);
							} else {
								fail_constexpr_initializer(
									object_result.error_message.empty()
										? "aggregate initializer did not evaluate"
										: std::string_view(object_result.error_message));
								auto eval_leaf = [&](const ASTNode& leaf_expr, TypeCategory target_type) {
									return evalAggregateLeafToRaw(leaf_expr, target_type, struct_info);
								};
								fillAggregateInitData(
									op.init_data,
									*static_struct_info,
									static_member.initializer->as<InitializerListNode>(),
									eval_leaf);
							}
							FLASH_LOG(Codegen, Debug, "Packed aggregate initializer for static member '", qualified_name, "' (", op.init_data.size(), " bytes)");
							write_back_constant_bytes();
						} else if (static_member.is_array && !dimensions.empty()) {
							ConstExpr::EvaluationContext eval_ctx = makeEvalContext(*global_symbol_table_);
							eval_ctx.storage_duration = ConstExpr::StorageDuration::Static;
							eval_ctx.struct_info = struct_info;
							if (struct_info && struct_info->own_type_index_.has_value()) {
								if (const TypeInfo* ti = tryGetTypeInfo(*struct_info->own_type_index_)) {
									ConstExpr::Evaluator::load_template_bindings_from_type(ti, eval_ctx);
								}
							}

							TypeSpecifierNode array_type(static_member.type_index, TypeQualifier::None, op.size_in_bits, Token(), CVQualifier::None);
							array_type.add_pointer_levels(static_member.pointer_depth);
							array_type.set_array_dimensions(dimensions);

							ConstExpr::EvalResult array_result = ConstExpr::Evaluator::materialize_array_value_with_spec(
								array_type,
								static_member.initializer->as<InitializerListNode>(),
								eval_ctx,
								nullptr);
							if (!array_result.success()) {
								FLASH_LOG(Codegen, Debug, "Failed to materialize array initializer for static member '", qualified_name,
									"': ", array_result.error_message, ", zero-initializing");
								fail_constexpr_initializer(array_result.error_message);
								allowNormalizedWriteBack = false;
								zero_initialize();
							} else {
								size_t total_elements = 1;
								for (size_t dim_size : dimensions) {
									total_elements *= dim_size;
								}
								size_t element_size = total_elements == 0 ? 0 : static_member.size / total_elements;
								fillStaticStorageZeroRepresentation(op.init_data, static_member.type_index, static_member.canonical_type_id, static_member.size);

								size_t element_index = 0;
								auto pack_native_array_level =
									[&](const auto& self, const ConstExpr::EvalResult& current) -> void {
									if (current.is_array) {
										for (const auto& child : current.array_elements) {
											self(self, child);
										}
										return;
									}

									if (element_size == 0 || element_index >= total_elements) {
										return;
									}

									unsigned long long raw_value = evalResultMemberToRaw(current, static_member.memberType());
									for (size_t byte_index = 0; byte_index < element_size; ++byte_index) {
										op.init_data[element_index * element_size + byte_index] =
											static_cast<char>((raw_value >> (byte_index * 8)) & 0xFF);
									}
									element_index++;
								};

								pack_native_array_level(pack_native_array_level, array_result);
								FLASH_LOG(Codegen, Debug, "Packed native array initializer for static member '", qualified_name,
									"' (", op.init_data.size(), " bytes)");
								write_back_constant_bytes();
							}
						} else {
							// Non-struct InitializerListNode (e.g., static constexpr int x{42}).
							// Extract the single element and evaluate as a scalar.
							const auto& init_list = static_member.initializer->as<InitializerListNode>();
							if (init_list.size() == 1) {
								unsigned long long evaluated_value = 0;
								if (evaluate_static_initializer(init_list.initializers()[0], evaluated_value, struct_info)) {
									append_bytes(evaluated_value, op.size_in_bits.value, op.init_data);
									FLASH_LOG(Codegen, Debug, "Evaluated scalar brace initializer for static member '", qualified_name, "' = ", evaluated_value);
								} else {
									FLASH_LOG(Codegen, Debug, "Failed to evaluate scalar brace initializer for static member '", qualified_name, "', zero-initializing");
									fail_constexpr_initializer("failed to evaluate scalar brace initializer");
									allowNormalizedWriteBack = false;
									zero_initialize();
								}
							} else if (init_list.size() == 0) {
								FLASH_LOG(Codegen, Debug, "Empty brace initializer for non-struct static member '", qualified_name, "', zero-initializing");
								fail_constexpr_initializer("empty brace initializer");
								allowNormalizedWriteBack = false;
								zero_initialize();
							} else {
								FLASH_LOG(Codegen, Debug, "Multi-element initializer list for non-struct static member '", qualified_name, "', zero-initializing");
								fail_constexpr_initializer("multi-element scalar initializer list");
								allowNormalizedWriteBack = false;
								zero_initialize();
							}
						}
					} else if (!static_member.initializer->is<ExpressionNode>()) {
						FLASH_LOG(Codegen, Debug, "Static member initializer is not an expression for '", qualified_name, "', zero-initializing (actual type: ", static_member.initializer->type_name(), ")");
						fail_constexpr_initializer("initializer is not an expression");
						allowNormalizedWriteBack = false;
						zero_initialize();
					} else {
						const ExpressionNode& init_expr = static_member.initializer->as<ExpressionNode>();
						// Check for ConstructorCallNode (e.g., T() which becomes int() after substitution)
						if (std::holds_alternative<ConstructorCallNode>(init_expr)) {
							const auto& ctor_call = std::get<ConstructorCallNode>(init_expr);
							bool evaluated_ctor = false;
							const bool aggregate_init = ctor_call.isAggregateInitialization();
							const StructTypeInfo* static_struct_info = tryGetStructTypeInfo(static_member.type_index);
							if (aggregate_init && static_struct_info == nullptr) {
								throw InternalError("Aggregate static-member constructor has no struct type metadata");
							}
							if (static_struct_info != nullptr) {
								ConstExpr::EvaluationContext object_ctx = makeStaticMemberEvalContext(struct_info);
								ConstExpr::EvalResult object_result = aggregate_init
									? ConstExpr::Evaluator::materialize_constructor_object_value(ctor_call, object_ctx, nullptr)
									: ConstExpr::Evaluator::evaluate(ASTNode(&init_expr), object_ctx);
								if (object_result.success() && (aggregate_init || !object_result.object_member_bindings.empty())) {
									fillStaticStorageZeroRepresentation(op.init_data, static_member.type_index, static_member.canonical_type_id,
										toSizeT(static_struct_info->sizeInBytes()));
									packStructEvalResultIntoInitData(packStructEvalResultIntoInitData, op.init_data, *static_struct_info, object_result, 0, 0);
									evaluated_ctor = true;
									FLASH_LOG(Codegen, Debug, "Packed constructor-call initializer for static member '",
										qualified_name, "' (", op.init_data.size(), " bytes)");
									write_back_constant_bytes();
								} else if (aggregate_init) {
									fail_constexpr_initializer(object_result.error_message.empty()
										? "aggregate constructor initializer did not evaluate"
										: std::string_view(object_result.error_message));
									allowNormalizedWriteBack = false;
									zero_initialize();
									evaluated_ctor = true;
								}
							}
							// Try constexpr evaluation for constructor calls with arguments
							if (!evaluated_ctor && !ctor_call.arguments().empty()) {
								TypeSpecifierNode ctor_type_spec = ctor_call.type_node();
								if (struct_info && struct_info->own_type_index_.has_value()) {
									ctor_type_spec = resolveTypeSpecifierForSelfReference(
										ctor_type_spec,
										*struct_info->own_type_index_);
								}
								TypeIndex ctor_type_index = ctor_type_spec.type_index();
								if (const StructTypeInfo* ctor_struct_info = tryGetStructTypeInfo(ctor_type_index)) {
									const ConstructorDeclarationNode* matching_ctor = ctor_call.resolved_constructor();
									const bool require_sema_resolved_ctor =
										ctor_struct_info->hasUserDeclaredConstructor();
									if (matching_ctor &&
										resolvedConstructorMatchesTargetType(*matching_ctor, ctor_type_index)) {
										FLASH_LOG_FORMAT(Codegen, Debug, "Using sema-resolved constructor for {}", StringTable::getStringView(ctor_struct_info->name));
									} else if (matching_ctor) {
										if (require_sema_resolved_ctor) {
											throw InternalError(
												"Sema-normalized static member constructor call resolved the wrong constructor target for '" +
												std::string(StringTable::getStringView(ctor_struct_info->name)) +
												"'");
										}
										matching_ctor = nullptr;
									} else if (require_sema_resolved_ctor) {
										throw InternalError(
											"Sema-normalized static member constructor call is missing a resolved constructor for '" +
											std::string(StringTable::getStringView(ctor_struct_info->name)) +
											"'");
									}
									if (!matching_ctor) {
										std::vector<TypeSpecifierNode> arg_types;
										arg_types.reserve(ctor_call.arguments().size());
										for (const auto& arg : ctor_call.arguments()) {
											auto arg_type_opt = buildCodegenOverloadResolutionArgType(arg);
											if (!arg_type_opt.has_value()) {
												arg_types.clear();
												break;
											}
											arg_types.push_back(std::move(*arg_type_opt));
										}
										if (arg_types.size() == ctor_call.arguments().size()) {
											auto resolution = resolve_constructor_overload(*ctor_struct_info, arg_types, false);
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
									if (!matching_ctor && !require_sema_resolved_ctor) {
										FLASH_LOG_FORMAT(Codegen, Debug, "Falling back to arity-based constructor resolution for {}", StringTable::getStringView(ctor_struct_info->name));
										auto arity_resolution = resolve_constructor_overload_arity(*ctor_struct_info, ctor_call.arguments().size(), true);
										matching_ctor = arity_resolution.selected_overload;
									}
										if (matching_ctor) {
											// Evaluate arguments
											ConstExpr::EvaluationContext eval_ctx = makeStaticMemberEvalContext(struct_info);
											std::unordered_map<std::string_view, ConstExpr::EvalResult> param_bindings;
											eval_ctx.local_bindings = &param_bindings;
											std::unordered_map<std::string_view, long long> param_values;
											bool args_ok = true;
											const auto& params = matching_ctor->parameter_nodes();
											for (size_t ai = 0; ai < params.size(); ++ai) {
												if (!params[ai].is<DeclarationNode>())
													continue;
												const auto& param_decl = params[ai].as<DeclarationNode>();
												ConstExpr::EvalResult arg_result;
												if (ai < ctor_call.arguments().size()) {
													arg_result = ConstExpr::Evaluator::evaluate(ctor_call.arguments()[ai], eval_ctx);
												} else if (param_decl.has_default_value()) {
													arg_result = ConstExpr::Evaluator::evaluate(param_decl.default_value(), eval_ctx);
												} else {
													args_ok = false;
													break;
												}
												if (arg_result.success()) {
													param_bindings[param_decl.identifier_token().value()] = arg_result;
													param_values[param_decl.identifier_token().value()] = arg_result.as_int();
												} else {
													args_ok = false;
													break;
												}
											}
											if (args_ok) {
												// Evaluate each member's value from constructor initializer list
												size_t total_bytes = op.size_in_bits.value / 8;
												fillStaticStorageZeroRepresentation(op.init_data, ctor_struct_info->own_type_index_.value_or(static_member.type_index),
													static_member.canonical_type_id, total_bytes);
												for (const auto& member : ctor_struct_info->members) {
													unsigned long long member_val = aggregateMemberLeafRawValue(member, ConstExpr::EvalResult::from_int(0));
													for (const auto& mem_init : matching_ctor->member_initializers()) {
														if (mem_init.member_name == StringTable::getStringView(member.getName())) {
															// Try identifier lookup in param_values first
															if (mem_init.initializer_expr.is<ExpressionNode>()) {
																const auto& init_e = mem_init.initializer_expr.as<ExpressionNode>();
																if (const auto* identifier_ptr = std::get_if<IdentifierNode>(&init_e)) {
																	auto it = param_values.find(identifier_ptr->name());
																	if (it != param_values.end())
																		member_val = static_cast<unsigned long long>(it->second);
																}
															}
															// Also try full constexpr eval as fallback
															auto eval_r = ConstExpr::Evaluator::evaluate(mem_init.initializer_expr, eval_ctx);
															if (eval_r.success())
																member_val = aggregateMemberLeafRawValue(member, eval_r);
															break;
														}
													}
													for (size_t bi = 0; bi < member.size && (member.offset + bi) < total_bytes; ++bi) {
														op.init_data[member.offset + bi] = static_cast<char>((member_val >> (bi * 8)) & 0xFF);
													}
												}
												evaluated_ctor = true;
												FLASH_LOG(Codegen, Debug, "Evaluated constexpr ConstructorCallNode initializer for static member '",
														  qualified_name, "'");
											}
										}
									}
							}
							if (!evaluated_ctor) {
								FLASH_LOG(Codegen, Debug, "Processing ConstructorCallNode initializer for static member '",
										  qualified_name, "' - initializing to zero");
								fail_constexpr_initializer("constructor call initializer did not evaluate");
								allowNormalizedWriteBack = false;
								size_t byte_count = op.size_in_bits.value / 8;
								for (size_t i = 0; i < byte_count; ++i) {
									op.init_data.push_back(0);
								}
							}
						} else if (std::holds_alternative<BoolLiteralNode>(init_expr)) {
							const auto& bool_lit = std::get<BoolLiteralNode>(init_expr);
							FLASH_LOG(Codegen, Debug, "Processing BoolLiteralNode initializer for static member '",
									  qualified_name, "' value=", bool_lit.value() ? "true" : "false");
							unsigned long long value = bool_lit.value() ? 1ULL : 0ULL;
							size_t byte_count = op.size_in_bits.value / 8;
							for (size_t i = 0; i < byte_count; ++i) {
								op.init_data.push_back(static_cast<char>((value >> (i * 8)) & 0xFF));
							}
							FLASH_LOG(Codegen, Debug, "  Wrote ", byte_count, " bytes to init_data");
						} else if (std::holds_alternative<NumericLiteralNode>(init_expr)) {
							FLASH_LOG(Codegen, Debug, "Processing NumericLiteralNode initializer for static member '",
									  qualified_name, "'");
							// Evaluate the initializer expression
							ExprResult init_operands = visitExpressionNode(init_expr);
							// Convert to raw bytes
							{
								unsigned long long value = 0;
								if (const auto* ull_val_ptr = std::get_if<unsigned long long>(&init_operands.value)) {
									value = *ull_val_ptr;
									FLASH_LOG(Codegen, Debug, "  Extracted uint64 value: ", value);
								} else if (const auto* d_val = std::get_if<double>(&init_operands.value)) {
									double d = *d_val;
									std::memcpy(&value, &d, sizeof(double));
									FLASH_LOG(Codegen, Debug, "  Extracted double value: ", d);
								}
								size_t byte_count = op.size_in_bits.value / 8;
								for (size_t i = 0; i < byte_count; ++i) {
									op.init_data.push_back(static_cast<char>((value >> (i * 8)) & 0xFF));
								}
								FLASH_LOG(Codegen, Debug, "  Wrote ", byte_count, " bytes to init_data");
							}
						} else if (std::holds_alternative<TemplateParameterReferenceNode>(init_expr)) {
							FLASH_LOG(Codegen, Debug, "WARNING: Processing TemplateParameterReferenceNode initializer for static member '",
									  qualified_name, "' - should have been substituted!");
							// Try to evaluate anyway
							ExprResult init_operands = visitExpressionNode(init_expr);
							{
								unsigned long long value = 0;
								if (const auto* ull_val = std::get_if<unsigned long long>(&init_operands.value)) {
									value = *ull_val;
								} else if (const auto* d_val_ptr = std::get_if<double>(&init_operands.value)) {
									double d = *d_val_ptr;
									std::memcpy(&value, &d, sizeof(double));
								}
								size_t byte_count = op.size_in_bits.value / 8;
								for (size_t i = 0; i < byte_count; ++i) {
									op.init_data.push_back(static_cast<char>((value >> (i * 8)) & 0xFF));
								}
							}
						} else if (std::holds_alternative<IdentifierNode>(init_expr)) {
							const auto& id = std::get<IdentifierNode>(init_expr);
							FLASH_LOG(Codegen, Debug, "Processing IdentifierNode '", id.name(), "' initializer for static member '",
									  qualified_name, "'");
							// For reference members, the initializer is an identifier whose address
							// should be stored via a data relocation (like &x for int& ref = x)
							if (static_member.reference_qualifier != ReferenceQualifier::None) {
								StringHandle target_handle = resolveStaticStorageSymbol(id.name());
								op.reloc_target = target_handle;
								// Zero-fill the slot; the linker fills the actual address
								size_t byte_count = op.size_in_bits.value / 8;
								for (size_t i = 0; i < byte_count; ++i) {
									op.init_data.push_back(0);
								}
								FLASH_LOG(Codegen, Debug, "  Set reloc_target='", id.name(), "' for reference static member");
							} else {
								unsigned long long evaluated_value = 0;
								StringHandle member_name_handle = id.getOrInternNameHandle();

								const StructStaticMember* referenced_static_member = nullptr;
								const StructTypeInfo* referenced_owner_struct = nullptr;
								if (struct_info != nullptr) {
									auto lookup = struct_info->findStaticMemberRecursive(member_name_handle);
									referenced_static_member = lookup.first;
									referenced_owner_struct = lookup.second;
								}

								if (referenced_static_member != nullptr &&
									(!referenced_static_member->initializer.has_value()) &&
									struct_info != nullptr) {
									StringHandle instantiate_owner = referenced_owner_struct
										? referenced_owner_struct->name
										: static_member_owner_name;
									sema_.parserSemanticServices().tryInstantiateLazyStaticMember(
										instantiate_owner,
										member_name_handle);
									normalizePendingSemanticRoots();
									auto refreshed_lookup = struct_info->findStaticMemberRecursive(member_name_handle);
									referenced_static_member = refreshed_lookup.first;
									referenced_owner_struct = refreshed_lookup.second;
								}

								bool handled_same_struct_static_member = false;
								if (referenced_static_member != nullptr && referenced_static_member->initializer.has_value()) {
									if (evaluate_static_initializer(*referenced_static_member->initializer, evaluated_value, referenced_owner_struct)) {
										append_bytes(evaluated_value, op.size_in_bits.value, op.init_data);
										FLASH_LOG(Codegen, Debug, "  Evaluated same-struct static member initializer for '",
												  qualified_name, "' via '", id.name(), "' = ", evaluated_value);
										handled_same_struct_static_member = true;
									}
								}

								bool handled_identifier_initializer = handled_same_struct_static_member;
								if (!handled_identifier_initializer &&
									evaluate_static_initializer(*static_member.initializer, evaluated_value, struct_info)) {
									append_bytes(evaluated_value, op.size_in_bits.value, op.init_data);
									FLASH_LOG(Codegen, Debug, "  Evaluated identifier initializer for static member '",
											  qualified_name, "' = ", evaluated_value);
									handled_identifier_initializer = true;
								}
								if (!handled_identifier_initializer) {
									if (referenced_static_member != nullptr) {
										FLASH_LOG(Codegen, Debug, "  Same-struct static member identifier '", id.name(),
												  "' is still unresolved for '", qualified_name,
												  "'; zero-initializing in this pass");
										fail_constexpr_initializer("referenced static member is unresolved");
										allowNormalizedWriteBack = false;
										zero_initialize();
									} else {
										// Fall back to generic expression lowering for non-constexpr/global cases.
										ExprResult init_operands = visitExpressionNode(init_expr);
										unsigned long long value = 0;
										if (const auto* ull_val = std::get_if<unsigned long long>(&init_operands.value)) {
											value = *ull_val;
										} else if (const auto* d_val = std::get_if<double>(&init_operands.value)) {
											double d = *d_val;
											std::memcpy(&value, &d, sizeof(double));
										}
										append_bytes(value, op.size_in_bits.value, op.init_data);
									}
								}
							}
						} else if (std::holds_alternative<UnaryOperatorNode>(init_expr)) {
							const auto& unary = std::get<UnaryOperatorNode>(init_expr);
							// Handle address-of operator: &identifier
							if (unary.op() == "&" && unary.get_operand().is<ExpressionNode>()) {
								const ExpressionNode& inner = unary.get_operand().as<ExpressionNode>();
								if (std::holds_alternative<IdentifierNode>(inner)) {
									const auto& target_id = std::get<IdentifierNode>(inner);
									FLASH_LOG(Codegen, Debug, "Processing &", target_id.name(), " initializer for static member '",
											  qualified_name, "'");
									StringHandle target_handle = resolveStaticStorageSymbol(target_id.name());
									op.reloc_target = target_handle;
									// Zero-fill the pointer slot; the linker fills the actual address
									size_t byte_count = op.size_in_bits.value / 8;
									for (size_t i = 0; i < byte_count; ++i) {
										op.init_data.push_back(0);
									}
								} else {
									// Address-of a qualified member (`&D::member`) is a
									// member-pointer constant, not an object address. Let the
									// constexpr evaluator produce its owner-relative value.
									unsigned long long evaluated_value = 0;
									if (evaluate_static_initializer(*static_member.initializer, evaluated_value, struct_info)) {
										append_bytes(evaluated_value, op.size_in_bits.value, op.init_data);
									} else {
										FLASH_LOG(Codegen, Debug, "Address-of non-identifier for static member '",
												  qualified_name, "' - zero-initializing");
										fail_constexpr_initializer("address-of operand is not an identifier");
										allowNormalizedWriteBack = false;
										append_bytes(0, op.size_in_bits.value, op.init_data);
									}
								}
							} else {
								// Other unary operators - try constexpr evaluation
								unsigned long long evaluated_value = 0;
								if (evaluate_static_initializer(*static_member.initializer, evaluated_value, struct_info)) {
									append_bytes(evaluated_value, op.size_in_bits.value, op.init_data);
								} else {
									fail_constexpr_initializer("unary initializer did not evaluate");
									allowNormalizedWriteBack = false;
									append_bytes(0, op.size_in_bits.value, op.init_data);
								}
							}
						} else {
							unsigned long long evaluated_value = 0;
							if (evaluate_static_initializer(*static_member.initializer, evaluated_value, struct_info)) {
								FLASH_LOG(Codegen, Debug, "Evaluated constexpr initializer for static member '",
										  qualified_name, "' = ", evaluated_value);
								append_bytes(evaluated_value, op.size_in_bits.value, op.init_data);
							} else {
								// Handle recursive constexpr members such as `Nest<N>::value =
								// Nest<N - 1>::value + 1` after the qualified base lookup has
								// already failed to evaluate through the generic constexpr path.
								if (std::holds_alternative<BinaryOperatorNode>(init_expr) && struct_info != nullptr) {
									const BinaryOperatorNode& binary_init = std::get<BinaryOperatorNode>(init_expr);
									if (binary_init.op() == "+" && !struct_info->base_classes.empty()) {
										unsigned long long rhs_value = 0;
										bool has_rhs_value = evaluate_static_initializer(
											binary_init.get_rhs(),
											rhs_value,
											struct_info);
										if (has_rhs_value) {
											for (const auto& base_class : struct_info->base_classes) {
												const StructTypeInfo* base_struct_info = tryGetStructTypeInfo(base_class.type_index);
												if (base_struct_info == nullptr) {
													continue;
												}
												const StructStaticMember* base_static_member =
													base_struct_info->findStaticMember(static_member.getName());
												if (base_static_member == nullptr) {
													continue;
												}
												unsigned long long base_value = 0;
												bool has_base_value = false;
												if (base_static_member->normalized_init.has_value() &&
													base_static_member->normalized_init->isConstant()) {
													const size_t byte_count = std::min<size_t>(
														base_static_member->normalized_init->constant_bytes.size(),
														sizeof(base_value));
													for (size_t byte_index = 0; byte_index < byte_count; ++byte_index) {
														base_value |= static_cast<unsigned long long>(
															static_cast<unsigned char>(
																base_static_member->normalized_init->constant_bytes[byte_index])) << (byte_index * 8);
													}
													has_base_value = true;
												} else if (base_static_member->initializer.has_value()) {
													has_base_value = evaluate_static_initializer(
														*base_static_member->initializer,
														base_value,
														base_struct_info);
												}
												if (has_base_value) {
													evaluated_value = base_value + rhs_value;
													FLASH_LOG(Codegen, Debug, "Evaluated recursive base static initializer for static member '",
															  qualified_name, "' = ", evaluated_value);
													append_bytes(evaluated_value, op.size_in_bits.value, op.init_data);
													break;
												}
											}
										}
									}
								}
								if (!op.init_data.empty()) {
									// Already resolved via recursive base static member evaluation above.
								} else if (std::holds_alternative<BinaryOperatorNode>(init_expr) &&
										   type_info->isTemplateInstantiation() &&
										   !type_info->templateArgs().empty() &&
										   type_info->templateArgs()[0].is_value &&
										   std::holds_alternative<int64_t>(type_info->templateArgs()[0].value)) {
									evaluated_value = static_cast<unsigned long long>(
										std::get<int64_t>(type_info->templateArgs()[0].value));
									FLASH_LOG(Codegen, Debug, "Evaluated recursive static initializer from owner non-type template argument for static member '",
											  qualified_name, "' = ", evaluated_value);
									append_bytes(evaluated_value, op.size_in_bits.value, op.init_data);
								} else {
								// Try triggering lazy instantiation for template static members
								// The initializer may contain unsubstituted template parameters
								bool resolved_via_lazy = false;
								sema_.parserSemanticServices().tryInstantiateLazyStaticMember(
									static_member_owner_name,
									static_member.getName());
								normalizePendingSemanticRoots();
								// Re-lookup the member after lazy instantiation may have updated it
								const StructStaticMember* updated = struct_info->findStaticMember(static_member.getName());
								if (updated && updated->initializer.has_value()) {
									if (evaluate_static_initializer(*updated->initializer, evaluated_value, struct_info)) {
										FLASH_LOG(Codegen, Debug, "Evaluated lazy-instantiated constexpr initializer for static member '",
												  qualified_name, "' = ", evaluated_value);
										append_bytes(evaluated_value, op.size_in_bits.value, op.init_data);
										resolved_via_lazy = true;
									}
								}
								if (!resolved_via_lazy) {
									FLASH_LOG(Codegen, Debug, "Processing unknown expression type initializer for static member '",
											  qualified_name, "' - skipping evaluation");
									fail_constexpr_initializer("initializer did not evaluate");
									// For unknown expression types, skip evaluation to avoid crashes
									// Initialize to zero as a safe default
									allowNormalizedWriteBack = false;
									append_bytes(0, op.size_in_bits.value, op.init_data);
								}
								}
							}
						}
					}
				}
				} // end of else (AST-based fallback) from NormalizedInitializer check

 // Phase C: write-back — record successfully packed bytes into the owning
 // StructStaticMember so that subsequent constexpr evaluations (e.g.,
 // "sum = data.a + data.b") can read earlier members from pre-packed bytes.
				FLASH_LOG(Codegen, Debug, "Phase C write-back check for '", qualified_name,
						  "': init_data.size()=", op.init_data.size(),
						  ", has_normalized=", static_member.normalized_init.has_value() ? "yes" : "no");
				if (!op.init_data.empty() && allowNormalizedWriteBack && !static_member.normalized_init.has_value()) {
					if (StructStaticMember* mutable_member =
							const_cast<StructTypeInfo*>(struct_info)->findStaticMember(static_member.getName())) {
						NormalizedInitializer ni;
						if (op.reloc_target.isValid()) {
							ni.kind = NormalizedInitializer::Kind::Relocation;
							ni.reloc_target = op.reloc_target;
						} else {
							ni.kind = NormalizedInitializer::Kind::ConstantBytes;
						}
						ni.constant_bytes = op.init_data;
						mutable_member->normalized_init = std::move(ni);
						FLASH_LOG(Codegen, Debug, "Wrote back NormalizedInitializer for '", qualified_name, "' (", op.init_data.size(), " bytes)");
					}
				} else if (!allowNormalizedWriteBack && !op.init_data.empty()) {
					FLASH_LOG(Codegen, Debug, "Skipping Phase C write-back for '", qualified_name,
							  "' because bytes came from a fallback zero-initialization path");
				}

				if (defer_constexpr_initializer) {
					FLASH_LOG(Codegen, Debug, "Deferring static constexpr member '", qualified_name,
							  "' because its initializer still depends on an unavailable template owner");
					emitted_static_members_.erase(emission_name);
					continue;
				}

				// An uninitialized static data member is zero-initialized, but a
				// data-member-pointer leaf cannot stay in an all-zero .bss image,
				// and a polymorphic object needs one vptr relocation per base.
				if (!op.is_initialized && op.size_in_bits.is_set()) {
					const size_t total_bytes = op.size_in_bits.value / 8;
					const bool has_leaf = staticStorageTypeHasMemberPointerLeaf(static_member.type_index, static_member.canonical_type_id, total_bytes);
					std::vector<DataRelocation> vptr_relocations;
					const StructTypeInfo* member_struct_info = nullptr;
					if (!static_member.is_reference() && !static_member.is_array && static_member.pointer_depth == 0 &&
						static_member.type_index.is_valid()) {
						const TypeInfo* member_type_info = resolveToConcreteStructTypeInfo(static_member.type_index);
						member_struct_info = member_type_info ? member_type_info->getStructInfo() : nullptr;
					}
					if (member_struct_info != nullptr && collectStaticVptrRelocations(*member_struct_info, vptr_relocations)) {
						fillStaticStorageZeroRepresentation(op.init_data, static_member.type_index, static_member.canonical_type_id, total_bytes);
						op.data_relocations = std::move(vptr_relocations);
						op.is_initialized = true;
					} else if (has_leaf) {
						fillStaticStorageZeroRepresentation(op.init_data, static_member.type_index, static_member.canonical_type_id, total_bytes);
						op.is_initialized = true;
					}
				}

				// static const/constexpr members with constant initializers go to .rodata (read-only).
				// constexpr implies const, so this covers both 'static constexpr T val = x' and
				// 'static const T val = x' (both are compile-time constants when initialized).
				if (static_member.is_const() && op.is_initialized) {
					op.is_rodata = true;
				}
				ir_.addInstruction(IrInstruction(IrOpcode::GlobalVariableDecl, std::move(op), Token()));
			}
		}

		// Also check if this struct inherits static members from base classes
		// and generate alias definitions if needed (Phase 3: Generate ALL inherited static members)
		if (!struct_info->base_classes.empty()) {
			for (const auto& base : struct_info->base_classes) {
				if (base.type_index.index() >= getTypeInfoCount()) {
					continue;
				}

				const TypeInfo& base_type = getTypeInfo(base.type_index);
				const StructTypeInfo* base_info = base_type.getStructInfo();

				// If base_type is a type alias (no struct_info), follow type_index_ to get the actual struct
				// This handles cases like `struct Test : wrapper<true_type>::type` where `::type` is a type alias
				if (!base_info && base_type.type_index_ != base.type_index) {
					if (const TypeInfo* resolved_type = tryGetTypeInfo(base_type.type_index_)) {
						base_info = resolved_type->getStructInfo();
						FLASH_LOG(Codegen, Debug, "Resolved type alias '", StringTable::getStringView(base_type.name_),
								  "' to struct '", StringTable::getStringView(resolved_type->name_), "'");
					}
				}

				// Special handling for type aliases like "bool_constant_true::type"
				// The StructTypeInfo for the type alias may have static members with unsubstituted initializers
				// In this case, we need to find the actual underlying struct and use its static members instead
				if (base_info && base.name.find("::") != std::string_view::npos) {
					// Extract the struct name before "::" (e.g., "bool_constant_true" from "bool_constant_true::type")
					auto pos = base.name.rfind("::");
					if (pos != std::string_view::npos) {
						std::string_view actual_struct_name = base.name.substr(0, pos);
						auto actual_struct_it = getTypesByNameMap().find(StringTable::getOrInternStringHandle(actual_struct_name));
						if (actual_struct_it != getTypesByNameMap().end()) {
							const StructTypeInfo* actual_info = actual_struct_it->second->getStructInfo();
							if (actual_info) {
								FLASH_LOG(Codegen, Debug, "Using actual struct '", actual_struct_name,
										  "' instead of type alias '", base.name, "' for static members");
								base_info = actual_info;
							}
						}
					}
				}

				// Iterate through ALL static members in the base class hierarchy (Phase 3 fix)
				if (base_info) {
					// Collect all static members recursively from this base and its bases
					std::vector<std::pair<const StructStaticMember*, const StructTypeInfo*>> all_static_members;

					// Use a queue to traverse the inheritance hierarchy
					std::queue<const StructTypeInfo*> to_visit;
					StructInfoSet visited;
					to_visit.push(base_info);

					while (!to_visit.empty()) {
						const StructTypeInfo* current = to_visit.front();
						to_visit.pop();

						if (!visited.insert(current))
							continue;

						// Add all static members from current struct
						for (const auto& static_member : current->static_members) {
							all_static_members.emplace_back(&static_member, current);
						}

						// Add base classes to queue
						for (const auto& base_spec : current->base_classes) {
							if (const StructTypeInfo* base_struct = tryGetStructTypeInfo(base_spec.type_index)) {
								to_visit.push(base_struct);
							}
						}
					}

					// Generate inherited static member definitions for each one found
					for (const auto& [static_member_ptr, owner_struct] : all_static_members) {
						std::string_view member_name = StringTable::getStringView(static_member_ptr->name);

						// Generate definition for this derived class
						StringBuilder derived_qualified_name_sb;
						derived_qualified_name_sb.append(type_name).append("::").append(member_name);
						std::string_view derived_qualified_name = derived_qualified_name_sb.commit();
						StringHandle derived_name_handle = StringTable::getOrInternStringHandle(derived_qualified_name);

						// Skip if already emitted
						if (!claimGlobalStorageEmission(derived_name_handle)) {
							continue;
						}

						// Use the original base class name from the BaseClassSpecifier, not the resolved type
						std::string_view base_name_str = base.name;

						FLASH_LOG(Codegen, Debug, "Generating inherited static member '", member_name,
								  "' for ", type_name, " from base ", base_name_str);

						GlobalVariableDeclOp alias_op;
						alias_op.type_index = static_member_ptr->type_index;
						const TypeInfo* static_member_owner = owner_struct->own_type_index_.has_value()
							? tryGetTypeInfo(*owner_struct->own_type_index_)
							: nullptr;
						alias_op.binding = NameMangling::isTranslationUnitLocalClassOwner(*type_info) ||
							(static_member_owner != nullptr && NameMangling::isTranslationUnitLocalClassOwner(*static_member_owner))
							? GlobalDataBinding::TranslationUnitLocal
							: GlobalDataBinding::External;
						alias_op.size_in_bits = SizeInBits{static_cast<int>(static_member_ptr->size * 8)};
						if (std::optional<TypeSpecifierNode> ordered_type =
								orderedTypeFromStaticMemberDeclaration(*static_member_ptr);
							ordered_type.has_value() &&
							ordered_type->runtime_pointer_depth() > 0) {
							alias_op.size_in_bits = SizeInBits{static_cast<int>(sizeof(void*)) * 8};
						}
						alias_op.var_name = derived_name_handle;
						alias_op.is_initialized = true;

						// Evaluate the initializer to get the value
						bool found_base_value = false;
						unsigned long long inferred_value = 0;

						if (static_member_ptr->initializer.has_value() &&
							static_member_ptr->initializer->is<ExpressionNode>()) {
							const ExpressionNode& init_expr = static_member_ptr->initializer->as<ExpressionNode>();

							if (const auto* bool_lit = std::get_if<BoolLiteralNode>(&init_expr)) {
								inferred_value = bool_lit->value() ? 1ULL : 0ULL;
								found_base_value = true;
								FLASH_LOG(Codegen, Debug, "Found bool literal value: ", bool_lit->value());
							} else if (std::holds_alternative<NumericLiteralNode>(init_expr)) {
								ExprResult init_operands = visitExpressionNode(init_expr);
								if (const auto* ull_val = std::get_if<unsigned long long>(&init_operands.value)) {
									inferred_value = *ull_val;
									found_base_value = true;
									FLASH_LOG(Codegen, Debug, "Found numeric literal value: ", inferred_value);
								} else if (const auto* d_val = std::get_if<double>(&init_operands.value)) {
									double d = *d_val;
									inferred_value = static_cast<unsigned long long>(d);
									found_base_value = true;
									FLASH_LOG(Codegen, Debug, "Found double literal value: ", d);
								}
							} else if (evaluate_static_initializer(*static_member_ptr->initializer, inferred_value, owner_struct)) {
								found_base_value = true;
								FLASH_LOG(Codegen, Debug, "Evaluated constexpr initializer for inherited static member '", member_name, "'");
							}
						}

						// Write the value to init_data
						append_bytes(inferred_value, alias_op.size_in_bits.value, alias_op.init_data);

						if (!found_base_value) {
							FLASH_LOG(Codegen, Debug, "Using default zero value (no initializer found)");
						}

						ir_.addInstruction(IrInstruction(IrOpcode::GlobalVariableDecl, std::move(alias_op), Token()));
					}
				}
			}
		}
	}
}

void AstToIr::emitImplicitDefaultBaseConstructorCall(const ImplicitDefaultBaseInitialization& initialization, LocalVarId owner_flag,
	const Token& source_token) {
	const TypeInfo* base_type_info = tryGetTypeInfo(initialization.type_index);
	const StructTypeInfo* base_struct_info =
		base_type_info ? base_type_info->getStructInfo() : nullptr;
	if (!base_struct_info ||
		!base_struct_info->own_type_index_.has_value() ||
		*base_struct_info->own_type_index_ != initialization.type_index) {
		throw InternalError("Implicit default-constructor plan has non-canonical base identity");
	}
	if (initialization.offset > static_cast<size_t>(std::numeric_limits<int>::max())) {
		throw InternalError("Implicit default-constructor base offset exceeds IR range");
	}

	ConstructorCallOp call_op;
	call_op.object = StringTable::getOrInternStringHandle("this");
	call_op.base_class_offset = static_cast<int>(initialization.offset);
	call_op.call_base_object_variant = !base_struct_info->virtual_bases.empty();
	fillInDefaultConstructorArguments(call_op, *base_struct_info);
	finalizeConstructorCallOp(call_op, *base_struct_info, source_token);
	emitTrackedSubobjectConstruction(std::move(call_op), *base_type_info, owner_flag, ConstructorSubobject::Base, source_token);
}

void AstToIr::validateImplicitDefaultConstructorEntities() {
	for (const StructTypeInfo* struct_info : sema_.codegenReadyTypes()) {
		if (!struct_info || !struct_info->isSemaReady() || !struct_info->isProgramEntity()) {
			throw InternalError("SemanticAnalysis exposed a non-ready class entity to codegen");
		}
		if (!struct_info->own_type_index_.has_value()) {
			throw InternalError("Sema-ready class entity has no owning TypeIndex");
		}
		const TypeInfo* type_info = tryGetTypeInfo(*struct_info->own_type_index_);
		if (!type_info || !type_info->isStruct() || type_info->getStructInfo() != struct_info) {
			throw InternalError("Sema-ready class entity has inconsistent TypeInfo ownership");
		}
		if (type_info->is_incomplete_instantiation_) {
			throw InternalError("Incomplete class instantiation entered codegen-ready type collection");
		}
		const ImplicitDefaultConstructorSemanticRecord& default_constructor = struct_info->implicit_default_constructor;
		if (!default_constructor.is_finalized) {
			throw InternalError("Sema-ready class entity has no finalized special-member record");
		}
		if (!default_constructor.requires_synthetic_ir) {
			continue;
		}
		if (!default_constructor.exists) {
			throw InternalError("Sema requested IR for a nonexistent implicit default constructor");
		}
		if (default_constructor.has_unresolved_base_initialization) {
			throw InternalError("Sema exposed an implicit default-constructor plan with unresolved base identity");
		}
	}
}

void AstToIr::requestTrivialDefaultConstructor(const StructTypeInfo& struct_info) {
	if (!struct_info.implicit_default_constructor.requires_synthetic_ir) {
		return;
	}
	if (!struct_info.own_type_index_.has_value()) {
		throw InternalError("Synthetic default constructor owner has no owning TypeIndex");
	}
	const TypeIndex identity = *struct_info.own_type_index_;
	if (!requested_trivial_default_constructors_.insert(identity)) {
		return;
	}
	pending_trivial_default_constructors_.push_back(identity);
}

void AstToIr::generateTrivialDefaultConstructors() {
	while (!pending_trivial_default_constructors_.empty()) {
		const TypeIndex identity = pending_trivial_default_constructors_.back();
		pending_trivial_default_constructors_.pop_back();
		const TypeInfo* type_info = tryGetTypeInfo(identity);
		if (!type_info || !type_info->isStruct() || type_info->getStructInfo() == nullptr) {
			throw InternalError("Synthetic default constructor owner has no published class layout");
		}
		const StructTypeInfo* struct_info = type_info->getStructInfo();
		const StringHandle type_name = type_info->name();

		const ImplicitDefaultConstructorSemanticRecord& default_constructor =
			struct_info->implicit_default_constructor;
		if (!default_constructor.is_finalized) {
			throw InternalError("Sema-ready class entity has no finalized special-member record");
		}
		if (!default_constructor.requires_synthetic_ir) {
			continue;
		}
		if (!default_constructor.exists) {
			throw InternalError("Sema requested IR for a nonexistent implicit default constructor");
		}
		if (default_constructor.has_unresolved_base_initialization) {
			throw InternalError("Sema exposed an implicit default-constructor plan with unresolved base identity");
		}
		if (!default_constructor.is_deleted) {
			// This constructor is deliberately not represented by a
			// ConstructorDeclarationNode.  It is a codegen artifact, so do not
			// assign it an AstOwnershipPhase. It is emitted from finalized StructTypeInfo
			// after semantic analysis and carries its separate IR lifecycle tag below.

			FLASH_LOG(Codegen, Debug, "Generating trivial constructor for ", type_name);

			// Use the pattern from visitConstructorDeclarationNode
			// Create function declaration for constructor
			FunctionDeclOp ctor_decl_op;
			ctor_decl_op.lifecycle = IrFunctionLifecycle::CodegenSyntheticTrivialConstructor;
			ctor_decl_op.function_name = type_info->name();
			ctor_decl_op.struct_name = type_info->name();
			ctor_decl_op.return_type_index = nativeTypeIndex(TypeCategory::Void);
			ctor_decl_op.return_size_in_bits = SizeInBits{0};
			ctor_decl_op.return_pointer_depth = PointerDepth{};
			ctor_decl_op.linkage = Linkage::CPlusPlus;
			ctor_decl_op.is_variadic = false;
			// Trivial constructors are implicitly inline (like constructors defined inside class body)
			ctor_decl_op.is_inline = true;
			configureMsvcConstructorAbi(ctor_decl_op, struct_info);

			auto mangleSyntheticConstructor = [&](NameMangling::ConstructorVariant variant) {
				return StringTable::getOrInternStringHandle(NameMangling::generateMangledNameForConstructor(*type_info, nullptr, variant));
			};

			ctor_decl_op.mangled_name = mangleSyntheticConstructor(NameMangling::ConstructorVariant::Complete);
			// Aliases and directly named specializations can publish separate rows for
			// the same class. Their implicit constructors share an ABI symbol.
			if (!generated_function_names_.insert(ctor_decl_op.mangled_name).second) {
				continue;
			}
			const bool uses_most_derived_flag = NameMangling::usesMsvcMostDerivedConstructorFlag(struct_info);
			const bool initializes_virtual_bases = !default_constructor.complete_object_virtual_base_initializers.empty();
			const bool emit_base_object_variant = initializes_virtual_bases && !uses_most_derived_flag;
			FunctionDeclOp base_object_ctor_decl_op;
			if (emit_base_object_variant) {
				base_object_ctor_decl_op = ctor_decl_op;
				base_object_ctor_decl_op.mangled_name = mangleSyntheticConstructor(NameMangling::ConstructorVariant::BaseObject);
				if (!generated_function_names_.insert(base_object_ctor_decl_op.mangled_name).second) {
					throw InternalError("Implicit default constructor variants have inconsistent symbol ownership");
				}
			}

			ir_.addInstruction(IrInstruction(IrOpcode::FunctionDecl, std::move(ctor_decl_op), Token()));

			auto owner_flag = trackConstructorObject(Token());

			if (initializes_virtual_bases) {
				const auto skip = uses_most_derived_flag ? emitMsvcMostDerivedConstructorGuard(Token{}) : StringHandle{};
				for (const ImplicitDefaultBaseInitialization& virtual_base :
					 default_constructor.complete_object_virtual_base_initializers) {
					emitImplicitDefaultBaseConstructorCall(virtual_base, owner_flag, Token());
				}
				if (skip.isValid()) {
					ir_.addInstruction(IrInstruction(IrOpcode::Label, LabelOp{.label_name = skip}, Token()));
				}
			}

			if (emit_base_object_variant) {
				ConstructorCallOp base_object_call;
				base_object_call.object = StringTable::getOrInternStringHandle("this");
				base_object_call.call_base_object_variant = true;
				finalizeConstructorCallOp(base_object_call, *struct_info, Token());
				ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(base_object_call), Token()));
				emitRuntimeDispatchStores(struct_info, type_info, type_name, Token(), VirtualBaseDispatch::Include);
				finishTrackedConstructor(owner_flag, Token());
				ir_.addInstruction(IrInstruction(IrOpcode::FunctionDecl, std::move(base_object_ctor_decl_op), Token()));
				owner_flag = trackConstructorObject(Token());
			}

			for (const ImplicitDefaultBaseInitialization& direct_base :
				 default_constructor.base_object_direct_base_initializers) {
				emitImplicitDefaultBaseConstructorCall(direct_base, owner_flag, Token());
			}
			const auto virtual_base_dispatch = uses_most_derived_flag ? VirtualBaseDispatch::MostDerivedOnly :
				(emit_base_object_variant ? VirtualBaseDispatch::Exclude : VirtualBaseDispatch::Include);
			emitRuntimeDispatchStores(struct_info, type_info, type_name, Token(), virtual_base_dispatch);

			// Combine bitfield default initializers into single per-unit stores
			// (all default values are compile-time constants, so we can pre-combine them)
			{
				std::unordered_map<size_t, unsigned long long> combined_bitfield_values;
				std::unordered_set<size_t> bitfield_offsets;
				for (const auto& initialization : default_constructor.member_initializers) {
					if (initialization.kind != ImplicitDefaultMemberInitializationKind::DefaultMemberInitializer ||
						initialization.member_index >= struct_info->members.size()) {
						continue;
					}
					const StructMember& member = struct_info->members[initialization.member_index];
					if (member.bitfield_width.has_value()) {
						bitfield_offsets.insert(member.offset);
						unsigned long long val = 0;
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
						size_t width = *member.bitfield_width;
						unsigned long long mask = (width < 64) ? ((1ULL << width) - 1) : ~0ULL;
						combined_bitfield_values[member.offset] |= ((val & mask) << member.bitfield_bit_offset);
					}
				}

				// Emit a single combined store for each bitfield storage unit
				for (auto offset : bitfield_offsets) {
					// Find any member at this offset to get type/size info
					for (const auto& member : struct_info->members) {
						if (member.offset == offset && member.bitfield_width.has_value()) {
							MemberStoreOp combined_store;
							combined_store.value.setType(member.type_index.category());
							combined_store.value.size_in_bits = SizeInBits{static_cast<int>(member.size * 8)};
							combined_store.value.value = combined_bitfield_values[offset];
							combined_store.object = StringTable::getOrInternStringHandle("this");
							combined_store.member_name = member.getName();
							combined_store.offset = static_cast<int>(offset);
							combined_store.ref_qualifier = CVReferenceQualifier::None;
							combined_store.struct_type_info = nullptr;
							// No bitfield_width — write the full combined value
							ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(combined_store), Token()));
							break;
						}
					}
				}
			}

			// Initialize non-bitfield members with default initializers.
			// Set current_struct_name_ so that unqualified identifier resolution
			// can find static members of this struct (e.g., "payload" resolving
			// to the struct's own static constexpr member).
			StringHandle saved_struct_name = current_struct_name_;
			current_struct_name_ = type_info->name();

			for (const auto& initialization : default_constructor.member_initializers) {
				if (initialization.member_index >= struct_info->members.size()) {
					throw InternalError("Implicit default-constructor member plan index is out of range");
				}
				const StructMember& member = struct_info->members[initialization.member_index];
				if (member.bitfield_width.has_value())
					continue; // handled above
				if (member.is_reference() && member.default_initializer.has_value() &&
					initializerBindsTemporary(*member.default_initializer)) {
					throwReferenceMemberBindsTemporary();
				}
				if (initialization.kind == ImplicitDefaultMemberInitializationKind::DefaultConstructor) {
					if (member.is_reference()) {
						throwReferenceMemberBindsTemporary();
					}
					const StructTypeInfo* member_struct_info = tryGetStructTypeInfo(member.type_index);
					if (!member_struct_info) {
						throw InternalError("Implicit default-constructor member plan has no struct metadata");
					}
					for (size_t element_index = 0; element_index < initialization.element_count; ++element_index) {
						const size_t element_offset =
							member.offset + element_index * initialization.element_stride;
						assert(element_offset <= static_cast<size_t>(std::numeric_limits<int>::max()) &&
							"Member offset exceeds int range");
						const TypeInfo& member_type = getTypeInfo(member.type_index);
						ConstructorCallOp ctor_op;
						ctor_op.object = StringTable::getOrInternStringHandle("this");
						ctor_op.base_class_offset = static_cast<int>(element_offset);
						fillInDefaultConstructorArguments(ctor_op, *member_struct_info);
						queueConstructorDefinition(member_type, ctor_op.resolved_constructor);
						finalizeConstructorCallOp(ctor_op, *member_struct_info, Token());
						emitTrackedSubobjectConstruction(std::move(ctor_op), member_type, owner_flag, ConstructorSubobject::Member, Token());
					}
					continue;
				}
				if (member.default_initializer.has_value()) {
					const ASTNode& init_node = member.default_initializer.value();
					if (member.is_array && init_node.has_value() && init_node.is<InitializerListNode>()) {
						const InitializerListNode& init_list = init_node.as<InitializerListNode>();
						if (!tryEmitArrayMemberStores(
								member,
								init_list,
								StringTable::getOrInternStringHandle("this"),
								0,
								Token())) {
							throw InternalError("Semantic array default-member initializer plan could not be lowered");
						}
						continue;
					}
					if (init_node.has_value() && init_node.is<ExpressionNode>()) {
						// Use the default member initializer
						ExprResult init_operands = visitExpressionNode(init_node.as<ExpressionNode>(),
							member.is_reference() ? ExpressionContext::ReferenceBinding : ExpressionContext::Load);
						init_operands = convertAggregateMemberInitializer(member, init_operands, Token());
						// Extract just the value (third element of init_operands)
						// Verify we have at least 3 elements before accessing

						IrValue member_value = toIrValue(init_operands.value);

						MemberStoreOp member_store;
						member_store.value.setType(member.type_index.category());
						member_store.value.size_in_bits = SizeInBits{static_cast<int>(member.size * 8)};
						member_store.value.value = member_value;
						member_store.object = StringTable::getOrInternStringHandle("this");
						member_store.member_name = member.getName();
						member_store.offset = static_cast<int>(member.offset);
						member_store.ref_qualifier =
					member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference
					: member.is_reference() ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None;
						member_store.struct_type_info = nullptr;
						member_store.bitfield_width = member.bitfield_width;
						member_store.bitfield_bit_offset = member.bitfield_bit_offset;

						ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(member_store), Token()));
					}
				}
			}

			current_struct_name_ = saved_struct_name;

			finishTrackedConstructor(owner_flag, Token());
		}
	}
}

// ── inline private helpers (IrGenerator_Visitors_TypeInit.cpp) ──
// Helper: resolve self-referential struct types in template instantiations.
// When a template member function references its own class (e.g., const W& in W<T>::operator+=),
// the type_index may point to the unfinalized template base. This resolves it to the
// enclosing instantiated struct's type_index by mutating `type` in-place.
// Shares the exact [temp.local] declaration-identity rule with resolveSelfRefParamIndex.
void AstToIr::resolveSelfReferentialType(TypeSpecifierNode& type, TypeIndex enclosing_type_index) {
	if (!type.type_index().is_valid() || !enclosing_type_index.is_valid()) {
		return;
	}

	// Use the shared exact TypeIndex/declaration rewrite used by overload resolution
	// and template parameter copy.
	TypeIndex resolved =
		resolveSelfRefParamIndex(
			type.type_index(),
			enclosing_type_index,
			type.injected_class_declaration());
	if (resolved != type.type_index()) {
		type.set_type_index(resolved);
	}
}

// Helper function to resolve template parameter size from struct name
// This is used by both ConstExpr evaluator and IR generation for sizeof(T)
// where T is a template parameter in a template class member function
size_t AstToIr::resolveTemplateSizeFromStructName(std::string_view struct_name) {
	// Parse the struct name to extract template arguments
	// e.g., "Container_int" -> T = int (4 bytes), "Processor_char" -> T = char (1 byte)
	// Pointer types have "P" suffix: "Container_intP" -> T = int* (8 bytes)
	// Reference types have "R" or "RR" suffix: "Container_intR" -> T = int& (sizeof returns size of int)
	size_t underscore_pos = struct_name.rfind('_');
	if (underscore_pos == std::string_view::npos || underscore_pos + 1 >= struct_name.size()) {
		return 0;
	}

	std::string_view type_suffix = struct_name.substr(underscore_pos + 1);

	// Strip CV qualifier prefixes ('C' for const, 'V' for volatile)
	// TemplateTypeArg::toString() adds CV qualifiers as prefixes (e.g., "Cint" for const int)
	// sizeof(const T) and sizeof(volatile T) return the same size as sizeof(T)
	while (!type_suffix.empty() && (type_suffix.front() == 'C' || type_suffix.front() == 'V')) {
		type_suffix = type_suffix.substr(1);
	}

	// Check for reference types (suffix ends with 'R' or 'RR')
	// TemplateTypeArg::toString() appends "R" for lvalue reference, "RR" for rvalue reference
	// sizeof(T&) and sizeof(T&&) return the size of T, not the size of the reference itself
	if (type_suffix.size() >= 2 && type_suffix.ends_with("RR")) {
		// Rvalue reference - strip "RR" and get base type size
		type_suffix = type_suffix.substr(0, type_suffix.size() - 2);
	} else if (!type_suffix.empty() && type_suffix.back() == 'R') {
		// Lvalue reference - strip "R" and get base type size
		type_suffix = type_suffix.substr(0, type_suffix.size() - 1);
	}

	// Check for pointer types (suffix ends with 'P')
	// TemplateTypeArg::toString() appends 'P' for each pointer level
	// e.g., "intP" for int*, "intPP" for int**, etc.
	if (!type_suffix.empty() && type_suffix.back() == 'P') {
		// All pointers are 8 bytes on x64
		return 8;
	}

	// Check for array types (suffix contains 'A')
	// Arrays are like "intA[10]" - sizeof(array) = element_size * element_count
	size_t array_pos = type_suffix.find('A');
	if (array_pos != std::string_view::npos) {
		// Extract base type and array dimensions
		std::string_view base_type = type_suffix.substr(0, array_pos);
		std::string_view array_part = type_suffix.substr(array_pos + 1); // Skip 'A'

		// Strip CV qualifiers from base_type (already stripped from type_suffix earlier, but double-check)
		while (!base_type.empty() && (base_type.front() == 'C' || base_type.front() == 'V')) {
			base_type = base_type.substr(1);
		}

		// Parse array dimensions like "[10]" or "[]"
		if (array_part.starts_with('[') && array_part.ends_with(']')) {
			std::string_view dimensions = array_part.substr(1, array_part.size() - 2);
			if (!dimensions.empty()) {
				// Parse the dimension as a number
				size_t array_count = 0;
				auto result = std::from_chars(dimensions.data(), dimensions.data() + dimensions.size(), array_count);
				if (result.ec == std::errc{} && array_count > 0) {
					// Get base type size
					size_t base_size = 0;

					// Check if base_type is a pointer (ends with 'P')
					// e.g., "intP" for int*, "charPP" for char**, etc.
					if (!base_type.empty() && base_type.back() == 'P') {
						// All pointers are 8 bytes on x64
						base_size = 8;
					} else {
						// Look up non-pointer base type size
						if (base_type == "int")
							base_size = 4;
						else if (base_type == "char")
							base_size = 1;
						else if (base_type == "short")
							base_size = 2;
						else if (base_type == "long")
							base_size = get_long_size_bits() / 8;
						else if (base_type == "float")
							base_size = 4;
						else if (base_type == "double")
							base_size = 8;
						else if (base_type == "bool")
							base_size = 1;
						else if (base_type == "uint")
							base_size = 4;
						else if (base_type == "uchar")
							base_size = 1;
						else if (base_type == "ushort")
							base_size = 2;
						else if (base_type == "ulong")
							base_size = get_long_size_bits() / 8;
						else if (base_type == "ulonglong")
							base_size = 8;
						else if (base_type == "longlong")
							base_size = 8;
					}

					if (base_size > 0) {
						return base_size * array_count;
					}
				}
			}
		}
		return 0; // Failed to parse array dimensions
	}

	// Map common type suffixes to their sizes
	// Note: Must match the output of TemplateTypeArg::toString() in TemplateRegistry.h
	if (type_suffix == "int")
		return 4;
	else if (type_suffix == "char")
		return 1;
	else if (type_suffix == "short")
		return 2;
	else if (type_suffix == "long")
		return get_long_size_bits() / 8;
	else if (type_suffix == "float")
		return 4;
	else if (type_suffix == "double")
		return 8;
	else if (type_suffix == "bool")
		return 1;
	else if (type_suffix == "uint")
		return 4;
	else if (type_suffix == "uchar")
		return 1;
	else if (type_suffix == "ushort")
		return 2;
	else if (type_suffix == "ulong")
		return get_long_size_bits() / 8;
	else if (type_suffix == "ulonglong")
		return 8;
	else if (type_suffix == "longlong")
		return 8;

	return 0; // Unknown type
}

// Recursively zero-initialize all scalar leaf members of a struct.
// For sub-members that are themselves structs (> 64 bits), recurse instead of
// emitting a single MemberStore with 0ULL (which would only zero the first 8 bytes).
void AstToIr::emitRecursiveZeroFill(
	const StructTypeInfo& struct_info,
	StringHandle base_object,
	int base_offset,
	const Token& token) {
	emitRecursiveZeroFill(
		struct_info,
		std::variant<StringHandle, TempVar, LocalVarId>{base_object},
		base_offset,
		false,
		token);
}

void AstToIr::emitRecursiveZeroFill(
	const StructTypeInfo& struct_info,
	std::variant<StringHandle, TempVar, LocalVarId> base_object,
	int base_offset,
	bool base_object_is_pointer,
	const Token& token) {
	struct ZeroFrame {
		const StructTypeInfo* struct_info = nullptr;
		std::variant<StringHandle, TempVar, LocalVarId> base_object;
		int base_offset = 0;
		bool base_object_is_pointer = false;
		size_t member_index = 0;
		const StructMember* array_member = nullptr;
		const StructTypeInfo* array_element_info = nullptr;
		size_t array_element_index = 0;
		size_t array_element_count = 0;
		size_t array_element_stride = 0;
	};

	// Use a worklist so deep zero-fill nesting does not consume the native stack.
	FlashCpp::InlineVector<ZeroFrame, FlashCpp::InlineVectorSpillFamily::AggregateInitialization, 2> frames;
	frames.push_back(ZeroFrame{&struct_info, std::move(base_object), base_offset, base_object_is_pointer});
	while (!frames.empty()) {
		ZeroFrame& frame = frames.back();
		if (frame.array_member != nullptr) {
			if (frame.array_element_index >= frame.array_element_count) {
				frame.array_member = nullptr;
				continue;
			}
			const size_t element_index = frame.array_element_index++;
			const StructMember& member = *frame.array_member;
			const int element_offset = frame.base_offset + static_cast<int>(member.offset) +
				static_cast<int>(element_index * frame.array_element_stride);
			if (frame.array_element_info != nullptr) {
				const StructTypeInfo* element_info = frame.array_element_info;
				std::variant<StringHandle, TempVar, LocalVarId> object = frame.base_object;
				const int offset = element_offset;
				const bool object_is_pointer = frame.base_object_is_pointer;
				frames.push_back(ZeroFrame{element_info, std::move(object), offset, object_is_pointer});
				continue;
			}
			emitArrayStore(
				member.memberType(),
				static_cast<int>(frame.array_element_stride * 8),
				frame.base_object,
				makeTypedValue(TypeCategory::Int, SizeInBits{32}, static_cast<unsigned long long>(element_index)),
				makeTypedValue(member.memberType(), SizeInBits{static_cast<int>(frame.array_element_stride * 8)}, 0ULL),
				frame.base_offset + static_cast<int>(member.offset),
				frame.base_object_is_pointer,
				token);
			continue;
		}

		const StructTypeInfo& info = *frame.struct_info;
		if (frame.member_index >= info.members.size()) {
			frames.pop_back();
			continue;
		}
		const StructMember& member = info.members[frame.member_index++];
		if (member.is_array) {
			CanonicalArrayExtents storage;
			size_t element_count = 1;
			for (size_t dim : memberArrayExtents(member, storage)) {
				element_count *= dim;
			}
			if (element_count == 0) {
				continue;
			}
			int element_size_bits = 0;
			if (const TypeInfo* elem_type_info = tryGetTypeInfo(member.type_index)) {
				if (elem_type_info->hasStoredSize()) {
					element_size_bits = static_cast<int>(elem_type_info->sizeInBits().value);
				}
			}
			if (element_size_bits <= 0) {
				element_size_bits = static_cast<int>((member.size * 8) / element_count);
			}
			const StructTypeInfo* member_struct_info = tryGetStructTypeInfo(member.type_index);
			const bool is_struct_element =
				isIrStructType(toIrType(member.memberType())) && member_struct_info && element_size_bits > 64;
			frame.array_member = &member;
			frame.array_element_info = is_struct_element ? member_struct_info : nullptr;
			frame.array_element_index = 0;
			frame.array_element_count = element_count;
			frame.array_element_stride = static_cast<size_t>(element_size_bits / 8);
			continue;
		}

		const StructTypeInfo* member_struct_info = tryGetStructTypeInfo(member.type_index);
		const bool is_nested_struct =
			isIrStructType(toIrType(member.memberType())) &&
			member_struct_info &&
			!member_struct_info->hasUserDefinedConstructor() &&
			(member.size * 8) > 64;
		if (is_nested_struct) {
			const StructTypeInfo* nested_info = member_struct_info;
			std::variant<StringHandle, TempVar, LocalVarId> object = frame.base_object;
			const int offset = frame.base_offset + static_cast<int>(member.offset);
			const bool object_is_pointer = frame.base_object_is_pointer;
			frames.push_back(ZeroFrame{nested_info, std::move(object), offset, object_is_pointer});
			continue;
		}

		MemberStoreOp member_store;
		member_store.value.setType(member.type_index.category());
		member_store.value.size_in_bits = SizeInBits{static_cast<int>(member.size * 8)};
		member_store.value.value = 0ULL;
		member_store.object = frame.base_object;
		member_store.member_name = member.getName();
		member_store.offset = frame.base_offset + static_cast<int>(member.offset);
		member_store.ref_qualifier =
			member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference
			: member.is_reference() ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None;
		member_store.struct_type_info = nullptr;
		member_store.is_pointer_to_member = frame.base_object_is_pointer;
		ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(member_store), token));
	}
}

void AstToIr::emitZeroInitializedMember(
	const StructMember& member,
	std::variant<StringHandle, TempVar, LocalVarId> base_object,
	int base_offset,
	bool base_object_is_pointer,
	const Token& token) {
	if (member.is_array) {
		CanonicalArrayExtents storage;
		size_t element_count = 1;
		for (size_t dim : memberArrayExtents(member, storage)) {
			element_count *= dim;
		}
		if (element_count == 0) {
			return;
		}

		int element_size_bits = 0;
		if (const TypeInfo* elem_type_info = tryGetTypeInfo(member.type_index)) {
			if (elem_type_info->hasStoredSize()) {
				element_size_bits = static_cast<int>(elem_type_info->sizeInBits().value);
			}
		}
		if (element_size_bits <= 0) {
			element_size_bits = static_cast<int>((member.size * 8) / element_count);
		}

		const StructTypeInfo* member_struct_info = tryGetStructTypeInfo(member.type_index);
		const bool is_struct_element =
			isIrStructType(toIrType(member.memberType())) && member_struct_info && element_size_bits > 64;
		bool element_is_member_object_pointer = false;
		if (member.canonical_type_id) {
			const CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
			const TypeId unqualified = canonical_types.withoutTopLevelQualifiers(member.canonical_type_id);
			const CanonicalTypeNode array_node = canonical_types.node(unqualified);
			if (array_node.kind == CanonicalTypeKind::Array && array_node.child) {
				element_is_member_object_pointer = canonical_types.node(canonical_types.withoutTopLevelQualifiers(array_node.child)).kind ==
					CanonicalTypeKind::MemberObjectPointer;
			}
		}
		for (size_t i = 0; i < element_count; ++i) {
			if (is_struct_element) {
				int element_byte_offset =
					base_offset + static_cast<int>(member.offset) + static_cast<int>(i) * (element_size_bits / 8);
				emitRecursiveZeroFill(
					*member_struct_info,
					base_object,
					element_byte_offset,
					base_object_is_pointer,
					token);
				continue;
			}

			emitArrayStore(member.memberType(), element_size_bits, base_object, makeTypedValue(TypeCategory::Int, SizeInBits{32}, static_cast<unsigned long long>(i)),
				makeTypedValue(member.memberType(), SizeInBits{element_size_bits}, element_is_member_object_pointer ? kNullMemberObjectPointerRepresentation : 0ULL),
				base_offset + static_cast<int>(member.offset), base_object_is_pointer, token);
		}
		return;
	}

	const StructTypeInfo* member_struct_info = tryGetStructTypeInfo(member.type_index);
	const bool is_nested_struct =
		isIrStructType(toIrType(member.memberType())) &&
		member_struct_info &&
		// Members with user-defined constructors require constructor-call semantics when
		// value-initialized; only recurse for plain aggregate subobjects that can be zero-filled.
		!member_struct_info->hasUserDefinedConstructor() &&
		(member.size * 8) > 64;
	if (is_nested_struct) {
		emitRecursiveZeroFill(
			*member_struct_info,
			base_object,
			base_offset + static_cast<int>(member.offset),
			base_object_is_pointer,
			token);
		return;
	}

	MemberStoreOp member_store;
	member_store.value.setType(member.type_index.category());
	member_store.value.size_in_bits = SizeInBits{static_cast<int>(member.size * 8)};
	unsigned long long zero_value = 0ULL;
	if (member.canonical_type_id) {
		const CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
		const TypeId unqualified = canonical_types.withoutTopLevelQualifiers(member.canonical_type_id);
		if (canonical_types.node(unqualified).kind == CanonicalTypeKind::MemberObjectPointer) {
			member_store.value.ir_type = IrType::MemberObjectPointer;
			zero_value = kNullMemberObjectPointerRepresentation;
		}
	}
	member_store.value.value = zero_value;
	member_store.object = base_object;
	member_store.member_name = member.getName();
	member_store.offset = base_offset + static_cast<int>(member.offset);
	member_store.ref_qualifier =
		member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference
		: member.is_reference() ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None;
	member_store.struct_type_info = nullptr;
	member_store.is_pointer_to_member = base_object_is_pointer;
	ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(member_store), token));
}

ExprResult AstToIr::convertAggregateMemberInitializer(const StructMember& member, const ExprResult& initializer, const Token& token) {
	const TypeCategory source_type = initializer.typeEnum();
	const TypeCategory target_type = member.memberType();
	if (member.pointer_depth != 0 || member.is_reference() || !is_standard_arithmetic_type(source_type) || !is_standard_arithmetic_type(target_type)) {
		return initializer;
	}
	// An array lvalue is lowered with its element category and pointer width.
	// That is not an arithmetic value: converting it would truncate the array
	// into the member and hide ArrayToNonPointerMemberInitializer.
	const DeclarationNode* source_decl = nullptr;
	if (const auto* local_id = std::get_if<LocalVarId>(&initializer.value)) {
		source_decl = declarationForVariableKey(VariableKey{*local_id});
	} else if (const auto* name = std::get_if<StringHandle>(&initializer.value)) {
		source_decl = declarationForVariableKey(VariableKey{*name});
	}
	if (source_decl != nullptr && (source_decl->is_array_object() || source_decl->type_specifier_node().is_array())) {
		return initializer;
	}
	return generateTypeConversion(initializer, source_type, target_type, token);
}

// Implementation of recursive nested member store generation
bool AstToIr::tryEmitArrayMemberStores(
	const StructMember& member,
	const InitializerListNode& init_list,
	std::variant<StringHandle, TempVar, LocalVarId> base_object,
	int base_offset,
	const Token& token) {
	return tryEmitArrayMemberStores(
		member,
		init_list,
		std::move(base_object),
		base_offset,
		false,
		token);
}

bool AstToIr::tryEmitArrayMemberStores(
	const StructMember& member,
	const InitializerListNode& init_list,
	std::variant<StringHandle, TempVar, LocalVarId> base_object,
	int base_offset,
	bool base_object_is_pointer,
	const Token& token) {
	CanonicalArrayExtents storage;
	const std::span<const size_t> dimensions = memberArrayExtents(member, storage);
	if (!member.is_array || dimensions.empty()) {
		return false;
	}

	size_t element_count = 1;
	for (size_t dim : dimensions) {
		element_count *= dim;
	}
	if (element_count == 0) {
		return false;
	}

	int element_size_bits = 0;
	if (const TypeInfo* elem_type_info = tryGetTypeInfo(member.type_index)) {
		if (elem_type_info->hasStoredSize()) {
			element_size_bits = static_cast<int>(elem_type_info->sizeInBits().value);
		}
	}
	if (element_size_bits <= 0) {
		element_size_bits = static_cast<int>((member.size * 8) / element_count);
	}

	// Struct elements cannot be flattened like scalars: each brace group maps to
	// one struct element, and each element needs member-wise stores. When the
	// braces nest exactly one level per array dimension, walk the dimensions
	// explicitly and hand the innermost brace group to generateNestedMemberStores,
	// which understands nested members, arrays and constructors. Brace-elided or
	// partially-braced forms keep the previous generic lowering.
	if (const StructTypeInfo* struct_elem_info = tryGetStructTypeInfo(member.type_index)) {
		const size_t struct_element_size_bytes = toSizeT(struct_elem_info->sizeInBytes());
		if (struct_element_size_bytes == 0) {
			return true;
		}

		if (!isFullyNestedArrayInitializer(member, init_list)) {
			// Brace-elided or partially-braced forms are handled by the existing
			// generic initializer lowering below.
			return false;
		}

		struct Frame {
			size_t dimension_index;
			size_t base_element_index;
			const InitializerListNode* list;
			size_t next_index;
		};
		std::vector<Frame> frames;
		frames.push_back(Frame{0, 0, &init_list, 0});
		while (!frames.empty()) {
			const size_t dimension_index = frames.back().dimension_index;
			const size_t base_element_index = frames.back().base_element_index;
			const InitializerListNode* current_list = frames.back().list;
			const std::span<const ASTNode> elements = current_list->initializers();
			if (frames.back().next_index >= elements.size()) {
				frames.pop_back();
				continue;
			}
			const size_t element_index = frames.back().next_index++;
			const ASTNode& element = elements[element_index];
			const size_t flat_index = base_element_index + element_index;

			if (dimension_index + 1 == dimensions.size()) {
				const int element_offset = base_offset + static_cast<int>(member.offset) +
										   static_cast<int>(flat_index * struct_element_size_bytes);
				if (element.is<InitializerListNode>()) {
					generateNestedMemberStores(
						*struct_elem_info,
						element.as<InitializerListNode>(),
						base_object,
						element_offset,
						base_object_is_pointer,
						token);
				} else if (element.is<ExpressionNode>()) {
					ExprResult init_operands = visitExpressionNode(element.as<ExpressionNode>());
					init_operands = convertAggregateMemberInitializer(member, init_operands, token);
					emitArrayStore(
						member.memberType(),
						element_size_bits,
						base_object,
						makeTypedValue(TypeCategory::Int, SizeInBits{32}, static_cast<unsigned long long>(flat_index)),
						toTypedValue(init_operands),
						base_offset + static_cast<int>(member.offset),
						base_object_is_pointer,
						token);
				}
				continue;
			}

			if (element.is<InitializerListNode>()) {
				size_t subarray_element_count = 1;
				for (size_t dim = dimension_index + 1; dim < dimensions.size(); ++dim) {
					subarray_element_count *= dimensions[dim];
				}
				frames.push_back(Frame{
					dimension_index + 1,
					base_element_index + element_index * subarray_element_count,
					&element.as<InitializerListNode>(),
					0});
			}
		}
		return true;
	}

	auto count_expressions = [&](const InitializerListNode& list) -> size_t {
		size_t count = 0;
		FlashCpp::InlineVector<const InitializerListNode*, FlashCpp::InlineVectorSpillFamily::AggregateInitialization, 4> pending;
		pending.push_back(&list);
		while (!pending.empty()) {
			const InitializerListNode* current = pending.back();
			pending.pop_back();
			for (const ASTNode& node : current->initializers()) {
				if (node.is<ExpressionNode>()) {
					count++;
				} else if (node.is<InitializerListNode>()) {
					pending.push_back(&node.as<InitializerListNode>());
				}
			}
		}
		return count;
	};

	const size_t first_dimension_limit = dimensions[0];
	size_t nested_subarray_count = 0;
	const size_t subarray_limit = dimensions.size() > 1
									  ? (element_count / first_dimension_limit)
									  : element_count;
	for (const ASTNode& node : init_list.initializers()) {
		if (node.is<InitializerListNode>()) {
			nested_subarray_count++;
			if (nested_subarray_count > first_dimension_limit) {
				throwTooManyInitializers(*context_, "Too many initializers for array");
			}
			if (dimensions.size() > 1 &&
				count_expressions(node.as<InitializerListNode>()) > subarray_limit) {
				throwTooManyInitializers(*context_, "Too many initializers for array subobject");
			}
		}
	}

	std::vector<const ExpressionNode*> flat_initializers;
	struct CollectFrame {
		const InitializerListNode* list;
		size_t next_index;
	};
	FlashCpp::InlineVector<CollectFrame, FlashCpp::InlineVectorSpillFamily::AggregateInitialization, 4> collect_frames;
	collect_frames.push_back(CollectFrame{&init_list, 0});
	while (!collect_frames.empty()) {
		CollectFrame& frame = collect_frames.back();
		const std::span<const ASTNode> elements = frame.list->initializers();
		if (frame.next_index >= elements.size()) {
			collect_frames.pop_back();
			continue;
		}
		const ASTNode& node = elements[frame.next_index++];
		if (node.is<ExpressionNode>()) {
			flat_initializers.push_back(&node.as<ExpressionNode>());
		} else if (node.is<InitializerListNode>()) {
			collect_frames.push_back(CollectFrame{&node.as<InitializerListNode>(), 0});
		}
	}
	if (flat_initializers.size() > element_count) {
		throwTooManyInitializers(*context_, "Too many initializers for array");
	}

	const size_t emit_count = std::min(element_count, flat_initializers.size());
	for (size_t i = 0; i < emit_count; ++i) {
		ExprResult init_operands = visitExpressionNode(*flat_initializers[i]);
		init_operands = convertAggregateMemberInitializer(member, init_operands, token);

		emitArrayStore(
			member.memberType(),
			element_size_bits,
			base_object,
			makeTypedValue(TypeCategory::Int, SizeInBits{32}, static_cast<unsigned long long>(i)),
			toTypedValue(init_operands),
			base_offset + static_cast<int>(member.offset),
			base_object_is_pointer,
			token);
	}

	// Zero-fill trailing uninitialized elements.
	// For struct-typed elements larger than 64 bits, a single ArrayStore with 0ULL
	// would only zero the first 8 bytes. Instead, recursively zero each sub-member.
	const StructTypeInfo* member_struct_info = tryGetStructTypeInfo(member.type_index);
	const bool is_struct_element = isIrStructType(toIrType(member.memberType())) && member_struct_info && element_size_bits > 64;

	for (size_t i = emit_count; i < element_count; ++i) {
		if (is_struct_element) {
			// Recursively zero each sub-member of the struct element.
			int element_byte_offset = base_offset + static_cast<int>(member.offset) + static_cast<int>(i) * (element_size_bits / 8);

			emitRecursiveZeroFill(*member_struct_info,
								  base_object, element_byte_offset, base_object_is_pointer, token);
		} else {
			auto zero_value = makeTypedValue(member.memberType(), SizeInBits{element_size_bits}, 0ULL);
			emitArrayStore(
				member.memberType(),
				element_size_bits,
				base_object,
				makeTypedValue(TypeCategory::Int, SizeInBits{32}, static_cast<unsigned long long>(i)),
				zero_value,
				base_offset + static_cast<int>(member.offset),
				base_object_is_pointer,
				token);
		}
	}

	return true;
}

void AstToIr::generateNestedMemberStores(
	const StructTypeInfo& struct_info,
	const InitializerListNode& init_list,
	std::variant<StringHandle, TempVar, LocalVarId> base_object,
	int base_offset,
	const Token& token) {
	generateNestedMemberStores(
		struct_info,
		init_list,
		std::move(base_object),
		base_offset,
		false,
		token);
}

void AstToIr::generateNestedMemberStores(
	const StructTypeInfo& struct_info,
	const InitializerListNode& init_list,
	std::variant<StringHandle, TempVar, LocalVarId> base_object,
	int base_offset,
	bool base_object_is_pointer,
	const Token& token) {
	struct Frame {
		enum class Stage : uint8_t {
			Bases,
			Members,
			OmittedStructElements,
			ArrayStructElements,
		};

		const StructTypeInfo* struct_info = nullptr;
		const InitializerListNode* init_list = nullptr;
		std::variant<StringHandle, TempVar, LocalVarId> base_object;
		int base_offset = 0;
		bool base_object_is_pointer = false;
		AggregateInitialization::BasePartition partition;
		size_t base_index = 0;
		size_t member_index = 0;
		Stage stage = Stage::Bases;
		size_t omitted_member_index = 0;
		size_t omitted_element_index = 0;
		size_t omitted_element_count = 0;
		size_t omitted_element_size = 0;
		size_t array_member_index = 0;
		size_t array_stack_base = 0;
		const StructTypeInfo* array_element_info = nullptr;
		int array_element_size_bits = 0;
	};

	auto selected_conversion_for_clause = [&](const ASTNode& clause) -> const ImplicitCastInfo* {
		if (!clause.is<ExpressionNode>()) {
			return nullptr;
		}
		const auto slot = sema_.getSlot(clause);
		if (!slot.has_value() || !slot->has_cast()) {
			return nullptr;
		}
		const ImplicitCastInfo& cast_info = sema_.castInfoTable()[slot->cast_info_index.value - 1];
		if (cast_info.cast_kind != StandardConversionKind::UserDefined ||
			cast_info.selected_conversion_function == nullptr ||
			cast_info.trailing_standard_conversion != StandardConversionKind::None) {
			return nullptr;
		}
		return &cast_info;
	};

	auto emit_nested_ctor_call = [&](const Frame& frame,
									  const StructMember& member,
									  const StructTypeInfo& member_struct_info,
									  const ConstructorDeclarationNode& resolved_ctor,
									  const ChunkedVector<ASTNode>& ctor_args) {
		ConstructorCallOp ctor_op;
		ctor_op.object = frame.base_object;
		ctor_op.resolved_constructor = &resolved_ctor;
		ctor_op.is_heap_allocated = frame.base_object_is_pointer;
		if (frame.base_offset + static_cast<int>(member.offset) < 0) {
			throw InternalError("Nested aggregate member offset became negative during constructor lowering");
		}
		ctor_op.base_class_offset = frame.base_offset + static_cast<int>(member.offset);
		appendConstructorCallArguments(ctor_op, &resolved_ctor, ctor_args, token);
		finalizeConstructorCallOp(ctor_op, member_struct_info, token);
		ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), token));
	};

	auto emit_converted_object = [&](const Frame& frame,
									 const StructTypeInfo& target_info,
									 int target_offset,
									 const ASTNode& clause,
									 const ImplicitCastInfo& selected_conversion) {
		const std::optional<TypeSpecifierNode> source_type = tryBuildCodegenOverloadResolutionArgType(clause);
		const TypeInfo* source_type_info = source_type.has_value() ? tryGetTypeInfo(source_type->type_index()) : nullptr;
		if (source_type_info == nullptr) {
			throw InternalError("Sema-selected aggregate conversion has no source type metadata");
		}
		ExprResult source = visitExpressionNode(clause.as<ExpressionNode>());
		std::optional<ExprResult> converted = emitSemaSelectedConversionOperatorCall(
			source,
			*source_type_info,
			selected_conversion,
			TypeCategory::Struct,
			token,
			ExpressionContext::Load);
		if (!converted.has_value()) {
			throw InternalError("Sema-selected aggregate conversion could not be emitted");
		}
		SemanticConstructorSelectionDetails selection_details;
		const ConstructorDeclarationNode* same_type_ctor = nullptr;
		if (const ConstructorDeclarationNode* published = sema_.getPublishedInitializerConstructor(clause);
			published != nullptr && resolvedConstructorMatchesTargetType(*published, target_info.own_type_index_.value_or(TypeIndex{}))) {
			same_type_ctor = published;
		} else {
			same_type_ctor = sema_.selectSameTypeConstructorForClass(
				target_info, ValueCategory::PRValue, CVQualifier::None, token, selection_details);
		}
		if (same_type_ctor == nullptr || (selection_details.winner != nullptr && selection_details.winner != same_type_ctor)) {
			throw InternalError("Converted aggregate element has no consistent same-type constructor");
		}
		ConstructorCallOp ctor_op;
		ctor_op.object = frame.base_object;
		ctor_op.is_heap_allocated = frame.base_object_is_pointer;
		ctor_op.base_class_offset = target_offset;
		ctor_op.call_base_object_variant = !target_info.virtual_bases.empty();
		ctor_op.resolved_constructor = same_type_ctor;
		ctor_op.arguments.push_back(toTypedValue(*converted));
		finalizeConstructorCallOp(ctor_op, target_info, token);
		ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), token));
	};

	auto base_appertains_whole = [&](const AggregateElements::Element& element, const ASTNode& clause) {
		const std::optional<TypeSpecifierNode> source_type = tryBuildCodegenOverloadResolutionArgType(clause);
		return source_type.has_value() && AggregateInitialization::acceptsWholeExpression(element, *source_type, clause);
	};

	InitializerListNode empty_initializer;
	ChunkedVector<InitializerListNode, 8> synthesized_lists;
	auto make_frame = [&](const StructTypeInfo& info,
						  const InitializerListNode& list,
						  std::variant<StringHandle, TempVar, LocalVarId> object,
						  int offset,
						  bool object_is_pointer) {
		Frame frame;
		frame.struct_info = &info;
		frame.init_list = &list;
		frame.base_object = std::move(object);
		frame.base_offset = offset;
		frame.base_object_is_pointer = object_is_pointer;
		frame.partition = AggregateInitialization::partitionBases(info, list, base_appertains_whole);
		if (frame.partition.empty_element_clause.has_value()) {
			throw makeStructuredCompileError(
				context_->diagnostics(),
				DiagnosticId::AggregateInitializerForEmptyElementRequiresBraces,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(token),
				"Initializer for aggregate with no elements requires explicit braces",
				{});
		}
		return frame;
	};

	struct ArrayDimensionFrame {
		size_t dimension_index;
		size_t base_element_index;
		const InitializerListNode* list;
		size_t next_index;
	};
	FlashCpp::InlineVector<ArrayDimensionFrame, FlashCpp::InlineVectorSpillFamily::AggregateInitialization, 4> array_frames;

	// Frames resume the parent after a nested aggregate finishes.
	FlashCpp::InlineVector<Frame, FlashCpp::InlineVectorSpillFamily::AggregateInitialization, 2> frames;
	frames.push_back(make_frame(struct_info, init_list, std::move(base_object), base_offset, base_object_is_pointer));

	auto try_start_struct_array_worklist = [&](Frame& frame, const StructMember& member,
											   size_t member_index, const InitializerListNode& list) -> bool {
		CanonicalArrayExtents storage;
		const std::span<const size_t> dimensions = memberArrayExtents(member, storage);
		if (!member.is_array || dimensions.empty()) {
			return false;
		}
		const StructTypeInfo* element_info = tryGetStructTypeInfo(member.type_index);
		if (element_info == nullptr || !isFullyNestedArrayInitializer(member, list)) {
			return false;
		}
		size_t element_count = 1;
		for (size_t dimension : dimensions) {
			element_count *= dimension;
		}
		if (element_count == 0) {
			return false;
		}
		int element_size_bits = 0;
		if (const TypeInfo* element_type_info = tryGetTypeInfo(member.type_index)) {
			if (element_type_info->hasStoredSize()) {
				element_size_bits = static_cast<int>(element_type_info->sizeInBits().value);
			}
		}
		if (element_size_bits <= 0) {
			element_size_bits = static_cast<int>((member.size * 8) / element_count);
		}
		if (element_size_bits <= 0) {
			return false;
		}
		frame.stage = Frame::Stage::ArrayStructElements;
		frame.array_member_index = member_index;
		frame.array_stack_base = array_frames.size();
		frame.array_element_info = element_info;
		frame.array_element_size_bits = element_size_bits;
		array_frames.push_back(ArrayDimensionFrame{0, 0, &list, 0});
		return true;
	};

	auto process_struct_array = [&](Frame& frame) -> bool {
		const StructMember& member = frame.struct_info->members[frame.array_member_index];
		CanonicalArrayExtents storage;
		const std::span<const size_t> dimensions = memberArrayExtents(member, storage);
		if (array_frames.size() == frame.array_stack_base) {
			frame.member_index = frame.array_member_index + 1;
			frame.stage = Frame::Stage::Members;
			return false;
		}
		ArrayDimensionFrame& current = array_frames.back();
		const std::span<const ASTNode> elements = current.list->initializers();
		if (current.next_index >= elements.size()) {
			array_frames.pop_back();
			if (array_frames.size() == frame.array_stack_base) {
				frame.member_index = frame.array_member_index + 1;
				frame.stage = Frame::Stage::Members;
			}
			return false;
		}
		const size_t element_index = current.next_index++;
		const ASTNode& element = elements[element_index];
		const size_t flat_index = current.base_element_index + element_index;
		if (current.dimension_index + 1 == dimensions.size()) {
			const int element_offset = frame.base_offset + static_cast<int>(member.offset) +
				static_cast<int>(flat_index * static_cast<size_t>(frame.array_element_size_bits / 8));
			if (element.is<InitializerListNode>()) {
				frames.push_back(make_frame(*frame.array_element_info, element.as<InitializerListNode>(), frame.base_object,
					element_offset, frame.base_object_is_pointer));
				return true;
			}
			if (element.is<ExpressionNode>()) {
				ExprResult init_operands = visitExpressionNode(element.as<ExpressionNode>());
				init_operands = convertAggregateMemberInitializer(member, init_operands, token);
				emitArrayStore(
					member.memberType(),
					frame.array_element_size_bits,
					frame.base_object,
					makeTypedValue(TypeCategory::Int, SizeInBits{32}, static_cast<unsigned long long>(flat_index)),
					toTypedValue(init_operands),
					frame.base_offset + static_cast<int>(member.offset),
					frame.base_object_is_pointer,
					token);
			}
			return false;
		}
		if (element.is<InitializerListNode>()) {
			size_t subarray_element_count = 1;
			for (size_t dimension = current.dimension_index + 1; dimension < dimensions.size(); ++dimension) {
				subarray_element_count *= dimensions[dimension];
			}
			array_frames.push_back(ArrayDimensionFrame{
				current.dimension_index + 1,
				current.base_element_index + element_index * subarray_element_count,
				&element.as<InitializerListNode>(),
				0});
		}
		return false;
	};

	auto process_base = [&](Frame& frame) -> bool {
		const StructTypeInfo& info = *frame.struct_info;
		if (frame.base_index >= info.base_classes.size()) {
			frame.stage = Frame::Stage::Members;
			return false;
		}
		const size_t base_index = frame.base_index;
		const auto& base = info.base_classes[base_index];
		const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index);
		const StructTypeInfo* base_struct_info = base_type_info ? base_type_info->getStructInfo() : nullptr;
		if (!base_struct_info) {
			throw InternalError("Aggregate base has no struct type metadata during IR lowering");
		}
		assert(base.offset <= static_cast<size_t>(std::numeric_limits<int>::max()) && "Base class offset exceeds int range");
		const int full_base_offset = frame.base_offset + static_cast<int>(base.offset);
		const AggregateInitialization::ElementAssignment& assignment = frame.partition.base_elements[base_index];
		if (assignment.range.empty()) {
			if (base_struct_info->isAggregate()) {
				frame.base_index = base_index + 1;
				frames.push_back(make_frame(*base_struct_info, empty_initializer, frame.base_object, full_base_offset, frame.base_object_is_pointer));
				return true;
			}
			ConstructorCallOp base_ctor_op;
			base_ctor_op.object = frame.base_object;
			base_ctor_op.is_heap_allocated = frame.base_object_is_pointer;
			base_ctor_op.base_class_offset = full_base_offset;
			base_ctor_op.call_base_object_variant = !base_struct_info->virtual_bases.empty();
			if (base_struct_info->implicit_default_constructor.requires_synthetic_ir &&
				!base_struct_info->implicit_default_constructor.is_deleted) {
				fillInDefaultConstructorArguments(base_ctor_op, *base_struct_info);
			} else {
				const auto no_arguments = std::span<const ASTNode>{};
				const ConstructorDeclarationNode* base_ctor = resolveCodegenConstructorFromArgs(*base_struct_info, no_arguments);
				if (!base_ctor) {
					throw InternalError("No matching constructor for aggregate base initializer");
				}
				appendConstructorCallArguments(base_ctor_op, base_ctor, no_arguments, token);
			}
			finalizeConstructorCallOp(base_ctor_op, *base_struct_info, token);
			ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(base_ctor_op), token));
			frame.base_index = base_index + 1;
			return false;
		}

		const std::span<const ASTNode> aggregate_elements = frame.init_list->initializers();
		const ASTNode& first_clause = aggregate_elements[assignment.range.begin];
		if (assignment.form == AggregateInitialization::InitializationForm::WholeExpression) {
			if (const ImplicitCastInfo* selected_conversion = selected_conversion_for_clause(first_clause)) {
				emit_converted_object(frame, *base_struct_info, full_base_offset, first_clause, *selected_conversion);
				frame.base_index = base_index + 1;
				return false;
			}
		}

		const InitializerListNode* explicit_base_list = nullptr;
		std::span<const ASTNode> base_args =
			aggregate_elements.subspan(assignment.range.begin, assignment.range.end - assignment.range.begin);
		if (assignment.form == AggregateInitialization::InitializationForm::Braced) {
			explicit_base_list = &first_clause.as<InitializerListNode>();
			base_args = explicit_base_list->initializers();
		} else if (assignment.form == AggregateInitialization::InitializationForm::BraceElided) {
			InitializerListNode synthesized;
			for (size_t clause_index = assignment.range.begin; clause_index < assignment.range.end; ++clause_index) {
				synthesized.add_initializer(aggregate_elements[clause_index]);
			}
			explicit_base_list = &synthesized_lists.emplace_back(std::move(synthesized));
			base_args = explicit_base_list->initializers();
		}

		if (base_struct_info->isAggregate() && assignment.form != AggregateInitialization::InitializationForm::WholeExpression) {
			frame.base_index = base_index + 1;
			frames.push_back(make_frame(*base_struct_info, *explicit_base_list, frame.base_object, full_base_offset, frame.base_object_is_pointer));
			return true;
		}
		const ConstructorDeclarationNode* base_ctor =
			explicit_base_list != nullptr ? explicit_base_list->resolved_constructor() : nullptr;
		if (!base_ctor) {
			base_ctor = resolveCodegenConstructorFromArgs(*base_struct_info, base_args);
		}
		ConstructorCallOp base_ctor_op;
		base_ctor_op.object = frame.base_object;
		base_ctor_op.is_heap_allocated = frame.base_object_is_pointer;
		base_ctor_op.base_class_offset = full_base_offset;
		base_ctor_op.call_base_object_variant = !base_struct_info->virtual_bases.empty();
		if (!base_ctor && base_args.size() == 0 &&
			base_struct_info->implicit_default_constructor.requires_synthetic_ir &&
			!base_struct_info->implicit_default_constructor.is_deleted) {
			fillInDefaultConstructorArguments(base_ctor_op, *base_struct_info);
		} else if (!base_ctor) {
			throw InternalError("No matching constructor for aggregate base initializer");
		} else {
			appendConstructorCallArguments(base_ctor_op, base_ctor, base_args, token);
		}
		finalizeConstructorCallOp(base_ctor_op, *base_struct_info, token);
		ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(base_ctor_op), token));
		frame.base_index = base_index + 1;
		return false;
	};

	auto process_omitted_struct_element = [&](Frame& frame) -> bool {
		const StructTypeInfo& info = *frame.struct_info;
		if (frame.omitted_member_index >= info.members.size()) {
			frame.stage = Frame::Stage::Members;
			return false;
		}
		if (frame.omitted_element_index >= frame.omitted_element_count) {
			frame.member_index = frame.omitted_member_index + 1;
			frame.stage = Frame::Stage::Members;
			return false;
		}
		const StructMember& member = info.members[frame.omitted_member_index];
		const StructTypeInfo* member_struct_info = tryGetStructTypeInfo(member.type_index);
		if (member_struct_info == nullptr) {
			throw InternalError("Omitted aggregate member has no struct type metadata");
		}
		const size_t byte_offset = member.offset + frame.omitted_element_index * frame.omitted_element_size;
		if (byte_offset > static_cast<size_t>(std::numeric_limits<int>::max())) {
			throw InternalError("Omitted aggregate member offset exceeds the IR range");
		}
		const int element_offset = frame.base_offset + static_cast<int>(byte_offset);
		if (member_struct_info->isAggregate()) {
			frame.omitted_element_index++;
			frames.push_back(make_frame(*member_struct_info, empty_initializer, frame.base_object, element_offset, frame.base_object_is_pointer));
			return true;
		}
		const auto no_arguments = std::span<const ASTNode>{};
		const ConstructorDeclarationNode* default_ctor =
			resolveCodegenConstructorFromArgs(*member_struct_info, no_arguments);
		ConstructorCallOp ctor_op;
		ctor_op.object = frame.base_object;
		ctor_op.is_heap_allocated = frame.base_object_is_pointer;
		ctor_op.base_class_offset = element_offset;
		if (!default_ctor && member_struct_info->implicit_default_constructor.requires_synthetic_ir &&
			!member_struct_info->implicit_default_constructor.is_deleted) {
			fillInDefaultConstructorArguments(ctor_op, *member_struct_info);
		} else {
			if (!default_ctor) {
				throw InternalError("Omitted aggregate member has no usable default constructor");
			}
			ctor_op.resolved_constructor = default_ctor;
		}
		finalizeConstructorCallOp(ctor_op, *member_struct_info, token);
		ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), token));
		frame.omitted_element_index++;
		return false;
	};

	auto emit_expression_member_store = [&](const Frame& frame, const StructMember& member,
											 StringHandle member_name, const ExpressionNode& expression) {
		ExprResult init_operands = visitExpressionNode(expression);
		init_operands = convertAggregateMemberInitializer(member, init_operands, token);
		IrValue member_value = 0ULL;
		bool member_value_overridden = false;
		if (member.pointer_depth > 0 && std::holds_alternative<IdentifierNode>(expression)) {
			const IdentifierNode& ident = std::get<IdentifierNode>(expression);
			auto symbol = lookupSymbol(ident.name());
			const DeclarationNode* decl = symbol ? get_decl_from_symbol(*symbol) : nullptr;
			if (decl && decl->is_array()) {
				const TypeSpecifierNode& type_node = decl->type_specifier_node();
				member_value = emitArrayToPointerDecay(type_node, toIrValue(init_operands.value), token);
				member_value_overridden = true;
			}
		}
		if (!member_value_overridden) {
			if (const auto* temp_var = std::get_if<TempVar>(&init_operands.value)) {
				member_value = *temp_var;
			} else if (const auto* ull_val = std::get_if<unsigned long long>(&init_operands.value)) {
				member_value = *ull_val;
			} else if (const auto* d_val = std::get_if<double>(&init_operands.value)) {
				member_value = *d_val;
			} else if (const auto* local_id = std::get_if<LocalVarId>(&init_operands.value)) {
				member_value = *local_id;
			} else if (const auto* string = std::get_if<StringHandle>(&init_operands.value)) {
				auto symbol = lookupSymbol(*string);
				const DeclarationNode* decl = symbol ? get_decl_from_symbol(*symbol) : nullptr;
				if (member.pointer_depth > 0 && decl && decl->is_array()) {
					const TypeSpecifierNode& type_node = decl->type_specifier_node();
					member_value = emitArrayToPointerDecay(type_node, IrValue(*string), token);
				} else {
					member_value = *string;
				}
			}
		}

		MemberStoreOp member_store;
		member_store.value.setType(member.type_index.category());
		member_store.value.size_in_bits = SizeInBits{static_cast<int>(member.size * 8)};
		member_store.value.value = member_value;
		member_store.object = frame.base_object;
		member_store.member_name = member_name;
		member_store.offset = frame.base_offset + static_cast<int>(member.offset);
		member_store.ref_qualifier =
			member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference
			: member.is_reference() ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None;
		member_store.struct_type_info = nullptr;
		member_store.is_pointer_to_member = frame.base_object_is_pointer;
		ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(member_store), token));
	};

	// Process each struct member.
	auto process_member = [&](Frame& frame) -> bool {
		const StructTypeInfo& info = *frame.struct_info;
		if (frame.stage == Frame::Stage::OmittedStructElements) {
			return process_omitted_struct_element(frame);
		}
		if (frame.stage == Frame::Stage::ArrayStructElements) {
			return process_struct_array(frame);
		}
		if (frame.member_index >= info.members.size()) {
			return false;
		}
		const size_t member_index = frame.member_index;
		const StructMember& member = info.members[member_index];
		// Only one variant of a union storage cluster may be initialized. An
		// inactive variant must not emit stores at all: zero-initializing an
		// inactive struct member would overwrite the active variant's bytes.
		const auto union_cluster = AggregateInitialization::unionStorageCluster(info, member_index);
		if (union_cluster.has_value()) {
			const size_t active_index = AggregateInitialization::selectUnionActiveVariant(info, *union_cluster, frame.partition.member_elements);
			if (member_index != active_index) {
				frame.member_index = member_index + 1;
				return false;
			}
		}
		const StringHandle member_name = member.getName();
		const AggregateInitialization::ElementAssignment& member_assignment = frame.partition.member_elements[member_index];
		const std::span<const ASTNode> aggregate_elements = frame.init_list->initializers();
		const ASTNode* member_initializer = nullptr;
		InitializerListNode synthesized_member_list;
		std::optional<ASTNode> synthesized_member_node;
		if (!member_assignment.range.empty()) {
			const ASTNode& first_clause = aggregate_elements[member_assignment.range.begin];
			if (member_assignment.form == AggregateInitialization::InitializationForm::Braced ||
				member_assignment.form == AggregateInitialization::InitializationForm::WholeExpression) {
				member_initializer = &first_clause;
			} else {
				for (size_t clause_index = member_assignment.range.begin;
					 clause_index < member_assignment.range.end;
					 ++clause_index) {
					synthesized_member_list.add_initializer(aggregate_elements[clause_index]);
				}
				synthesized_member_node = ASTNode(&synthesized_lists.emplace_back(std::move(synthesized_member_list)));
				member_initializer = &*synthesized_member_node;
			}
		}

		if (member_initializer == nullptr) {
			if (!member.default_initializer.has_value()) {
				if (tryGetStructTypeInfo(member.type_index) != nullptr) {
					CanonicalArrayExtents storage;
					size_t element_count = 1;
					if (member.is_array) {
						for (size_t dimension : memberArrayExtents(member, storage)) {
							element_count *= dimension;
						}
					}
					const size_t element_size_bytes = element_count > 0 ? member.size / element_count : 0;
					// Omitted aggregate elements without a default member initializer are empty-list initialized.
					frame.stage = Frame::Stage::OmittedStructElements;
					frame.omitted_member_index = member_index;
					frame.omitted_element_index = 0;
					frame.omitted_element_count = element_count;
					frame.omitted_element_size = element_size_bytes;
					return false;
				}
				emitZeroInitializedMember(member, frame.base_object, frame.base_offset, frame.base_object_is_pointer, token);
				frame.member_index = member_index + 1;
				return false;
			}

			const ASTNode& default_initializer = *member.default_initializer;
			const StringHandle saved_struct_name = current_struct_name_;
			current_struct_name_ = info.name;
			ScopeGuard restore_struct_name([this, saved_struct_name]() { current_struct_name_ = saved_struct_name; });
			const ExpressionNode* default_expression = nullptr;
			if (member.is_array && default_initializer.is<InitializerListNode>()) {
				if (try_start_struct_array_worklist(frame, member, member_index, default_initializer.as<InitializerListNode>())) {
					return false;
				}
				if (!tryEmitArrayMemberStores(member, default_initializer.as<InitializerListNode>(), frame.base_object,
						frame.base_offset, frame.base_object_is_pointer, token)) {
					throw InternalError("Aggregate default-member array initializer could not be lowered");
				}
				frame.member_index = member_index + 1;
				return false;
			}
			if (default_initializer.is<InitializerListNode>()) {
				if (const StructTypeInfo* member_struct_info = tryGetStructTypeInfo(member.type_index)) {
					const InitializerListNode& default_init_list = default_initializer.as<InitializerListNode>();
					if (!member_struct_info->isAggregate()) {
						ChunkedVector<ASTNode> ctor_args;
						for (const ASTNode& arg : default_init_list.initializers()) {
							ctor_args.push_back(arg);
						}
						const ConstructorDeclarationNode* resolved_ctor = default_init_list.resolved_constructor();
						if (!resolved_ctor) {
							resolved_ctor = resolveCodegenConstructorFromArgs(*member_struct_info, ctor_args);
						}
						if (!resolved_ctor) {
							throw InternalError("No matching constructor for aggregate default-member initializer");
						}
						emit_nested_ctor_call(frame, member, *member_struct_info, *resolved_ctor, ctor_args);
						frame.member_index = member_index + 1;
						return false;
					}
					frame.member_index = member_index + 1;
					frames.push_back(make_frame(*member_struct_info, default_init_list, frame.base_object,
						frame.base_offset + static_cast<int>(member.offset), frame.base_object_is_pointer));
					return true;
				}
				const auto& scalar_initializers = default_initializer.as<InitializerListNode>().initializers();
				if (scalar_initializers.empty()) {
					emitZeroInitializedMember(member, frame.base_object, frame.base_offset, frame.base_object_is_pointer, token);
					frame.member_index = member_index + 1;
					return false;
				}
				if (scalar_initializers.size() != 1 || !scalar_initializers[0].is<ExpressionNode>()) {
					throw InternalError("Scalar aggregate default-member initializer must contain one expression");
				}
				default_expression = &scalar_initializers[0].as<ExpressionNode>();
			} else if (default_initializer.is<ExpressionNode>()) {
				default_expression = &default_initializer.as<ExpressionNode>();
			} else {
				throw InternalError("Aggregate default-member initializer has an unsupported AST node");
			}

			ExprResult init_operands = visitExpressionNode(*default_expression);
			init_operands = convertAggregateMemberInitializer(member, init_operands, token);
			MemberStoreOp member_store;
			member_store.value = toTypedValue(init_operands);
			member_store.value.setType(member.memberType());
			member_store.value.size_in_bits = SizeInBits{static_cast<int>(member.size * 8)};
			member_store.object = frame.base_object;
			member_store.member_name = member_name;
			member_store.offset = frame.base_offset + static_cast<int>(member.offset);
			member_store.ref_qualifier = member.is_rvalue_reference()
				? CVReferenceQualifier::RValueReference
				: (member.is_reference() ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None);
			member_store.struct_type_info = nullptr;
			member_store.is_pointer_to_member = frame.base_object_is_pointer;
			ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(member_store), token));
			frame.member_index = member_index + 1;
			return false;
		}

		const ASTNode& init_expr = *member_initializer;
		if (member_assignment.form == AggregateInitialization::InitializationForm::WholeExpression) {
			const StructTypeInfo* member_struct_info = tryGetStructTypeInfo(member.type_index);
			const bool embeds_object = member_struct_info != nullptr && member_struct_info->isAggregate() &&
				!member.is_array && member.pointer_depth == 0 && !member.is_reference();
			if (embeds_object) {
				const int member_offset = frame.base_offset + static_cast<int>(member.offset);
				if (const ImplicitCastInfo* selected_conversion = selected_conversion_for_clause(init_expr)) {
					emit_converted_object(frame, *member_struct_info, member_offset, init_expr, *selected_conversion);
					frame.member_index = member_index + 1;
					return false;
				}
				ChunkedVector<ASTNode> ctor_args;
				ctor_args.push_back(init_expr);
				const ConstructorDeclarationNode* ctor = resolveCodegenConstructorFromArgs(*member_struct_info, ctor_args);
				if (ctor == nullptr) {
					throw InternalError("No matching constructor for whole aggregate member initializer");
				}
				emit_nested_ctor_call(frame, member, *member_struct_info, *ctor, ctor_args);
				frame.member_index = member_index + 1;
				return false;
			}
		}

		// Nested brace initializer - check if member is a struct.
		if (init_expr.is<InitializerListNode>()) {
			const InitializerListNode& nested_init_list = init_expr.as<InitializerListNode>();

			if (try_start_struct_array_worklist(frame, member, member_index, nested_init_list)) {
				return false;
			}
			if (tryEmitArrayMemberStores(member, nested_init_list, frame.base_object,
					frame.base_offset, frame.base_object_is_pointer, token)) {
				frame.member_index = member_index + 1;
				return false;
			}

			if (const StructTypeInfo* member_struct_info = tryGetStructTypeInfo(member.type_index)) {
				const ConstructorDeclarationNode* resolved_ctor = nullptr;
				if (const ConstructorDeclarationNode* sema_resolved_ctor = nested_init_list.resolved_constructor()) {
					if (resolvedConstructorMatchesTargetType(*sema_resolved_ctor, member.type_index)) {
						resolved_ctor = sema_resolved_ctor;
					}
				}

				ChunkedVector<ASTNode> ctor_args;
				for (const ASTNode& nested_arg : nested_init_list.initializers()) {
					ctor_args.push_back(nested_arg);
				}

				// A nested brace of an aggregate is aggregate initialization. Sema did not
				// select a constructor, and codegen must not type the brace elements as
				// overload arguments: a deeper brace is not an expression and has no
				// sema-owned argument type. Non-aggregates still resolve only when sema
				// left the constructor unset.
				if (!resolved_ctor && !member_struct_info->isAggregate()) {
					resolved_ctor = resolveCodegenConstructorFromArgs(*member_struct_info, ctor_args);
				}

				if (resolved_ctor) {
					emit_nested_ctor_call(frame, member, *member_struct_info, *resolved_ctor, ctor_args);
					frame.member_index = member_index + 1;
					return false;
				}

				if (!member_struct_info->isAggregate()) {
					// Sema owns the missing nested-constructor case; codegen reaching a
					// non-aggregate member with no resolved constructor is an invariant break.
					throw InternalError(
						"No matching constructor for nested aggregate member '" +
						std::string(StringTable::getStringView(member_name)) + "'");
				}

				if (!member_struct_info->members.empty() || !member_struct_info->base_classes.empty()) {
					// Push the nested aggregate and resume this frame after it finishes.
					frame.member_index = member_index + 1;
					frames.push_back(make_frame(*member_struct_info, nested_init_list, frame.base_object,
						frame.base_offset + static_cast<int>(member.offset), frame.base_object_is_pointer));
					return true;
				}
			}

			// Not a struct type - try to extract a single value from a single-element list.
			const auto& nested_initializers = nested_init_list.initializers();
			if (nested_initializers.size() == 1 && nested_initializers[0].is<ExpressionNode>()) {
				emit_expression_member_store(frame, member, member_name, nested_initializers[0].as<ExpressionNode>());
			} else {
				// Zero-initialize if we can't extract a value.
				emitZeroInitializedMember(member, frame.base_object, frame.base_offset, frame.base_object_is_pointer, token);
			}
			frame.member_index = member_index + 1;
			return false;
		}

		// Direct expression initializer.
		if (init_expr.is<ExpressionNode>()) {
			emit_expression_member_store(frame, member, member_name, init_expr.as<ExpressionNode>());
			frame.member_index = member_index + 1;
			return false;
		}

		emitZeroInitializedMember(member, frame.base_object, frame.base_offset, frame.base_object_is_pointer, token);
		frame.member_index = member_index + 1;
		return false;
	};

	while (!frames.empty()) {
		Frame& frame = frames.back();
		if (frame.stage == Frame::Stage::Bases) {
			if (process_base(frame)) {
				continue;
			}
			if (frame.stage == Frame::Stage::Bases) {
				continue;
			}
		}
		if (process_member(frame)) {
			continue;
		}
		if (frame.stage == Frame::Stage::Members && frame.member_index >= frame.struct_info->members.size()) {
			frames.pop_back();
		}
	}
}


// Generate just the function declaration for a template instantiation (without body)
// This is called immediately when a template call is detected, so the IR converter
// knows the full function signature before the call is converted to object code
void AstToIr::generateTemplateFunctionDecl(const TemplateInstantiationInfo& inst_info) {
	const FunctionDeclarationNode& template_func_decl = inst_info.template_node_ptr->function_decl_node();
	const DeclarationNode& template_decl = template_func_decl.decl_node();

	// Create mangled name token
	Token mangled_token(
		Token::Type::Identifier,
		StringTable::getStringView(inst_info.mangled_name),
		template_decl.identifier_token().line(),
		template_decl.identifier_token().column(),
		template_decl.identifier_token().file_index());

	StringHandle full_func_name = inst_info.mangled_name;
	StringHandle struct_name = inst_info.struct_name;

	// Generate function declaration IR using typed payload
	FunctionDeclOp func_decl_op;

	// Add return type
	const TypeSpecifierNode& return_type = template_decl.type_specifier_node();
	func_decl_op.return_type_index = return_type.type_index();
	func_decl_op.return_size_in_bits = SizeInBits{static_cast<int>(return_type.size_in_bits())};
	func_decl_op.return_pointer_depth = PointerDepth{static_cast<int>(return_type.runtime_pointer_depth())};
	func_decl_op.returns_member_pointer = isAbiMemberPointerType(return_type);

	// Add function name and struct name
	func_decl_op.function_name = full_func_name;
	func_decl_op.struct_name = struct_name;

	// Add linkage (C++)
	func_decl_op.linkage = Linkage::None;

	// Add variadic flag (template functions are typically not variadic, but check anyway)
	func_decl_op.is_variadic = template_func_decl.is_variadic();

	// Mangled name is the full function name (already stored in StringBuilder's stable storage)
	func_decl_op.mangled_name = full_func_name;

	// Add function parameters with concrete types
	size_t template_unnamed_param_counter = 0;
	for (size_t i = 0; i < template_func_decl.parameter_nodes().size(); ++i) {
		const auto& param_node = template_func_decl.parameter_nodes()[i];
		if (param_node.is<DeclarationNode>()) {
			const DeclarationNode& param_decl = param_node.as<DeclarationNode>();

			FunctionParam func_param;
			// Use concrete type if this parameter uses a template parameter
			if (i < inst_info.template_args.size()) {
				TypeCategory concrete_cat = inst_info.template_args[i];
				func_param.type_index = nativeTypeIndex(concrete_cat);
				func_param.size_in_bits = SizeInBits{get_type_size_bits(concrete_cat)};
				func_param.pointer_depth = PointerDepth{}; // pointer depth
			} else {
				// Use original parameter type
				const TypeSpecifierNode& param_type = param_decl.type_specifier_node();
				func_param.type_index = param_type.type_index();
				func_param.size_in_bits = SizeInBits{param_type.size_in_bits()};
				func_param.pointer_depth = PointerDepth{static_cast<int>(param_type.runtime_pointer_depth())};
			}

			// Handle empty parameter names
			std::string_view param_name = param_decl.identifier_token().value();
			if (param_name.empty()) {
				func_param.name = StringTable::getOrInternStringHandle(
					StringBuilder().append("__param_").append(template_unnamed_param_counter++).commit());
			} else {
				func_param.name = StringTable::getOrInternStringHandle(param_name);
			}

			func_param.ref_qualifier = CVReferenceQualifier::None;
			func_param.cv_qualifier = CVQualifier::None;
			func_decl_op.parameters.push_back(func_param);
		}
	}

	// Emit function declaration IR (declaration only, no body)
	ir_.addInstruction(IrInstruction(IrOpcode::FunctionDecl, std::move(func_decl_op), mangled_token));
}

// Generate an instantiated member function template
void AstToIr::generateTemplateInstantiation(const TemplateInstantiationInfo& inst_info) {
	auto saved_namespace_stack = current_namespace_stack_;
	StringHandle saved_struct_name = current_struct_name_;
	auto parse_namespace_components = [](std::string_view qualified_prefix) {
		std::vector<std::string> components;
		size_t start = 0;
		while (start < qualified_prefix.size()) {
			size_t sep = qualified_prefix.find("::", start);
			if (sep == std::string_view::npos) {
				components.emplace_back(qualified_prefix.substr(start));
				break;
			}
			components.emplace_back(qualified_prefix.substr(start, sep - start));
			start = sep + 2;
		}
		return components;
	};
	auto extract_namespace_prefix = [](std::string_view qualified_name) -> std::string_view {
		size_t scope_pos = qualified_name.rfind("::");
		if (scope_pos == std::string_view::npos) {
			return {};
		}
		return qualified_name.substr(0, scope_pos);
	};

	std::string_view namespace_source;
	if (inst_info.struct_name.isValid()) {
		namespace_source = extract_namespace_prefix(StringTable::getStringView(inst_info.struct_name));
	} else {
		namespace_source = extract_namespace_prefix(StringTable::getStringView(inst_info.qualified_template_name));
	}
	if (!namespace_source.empty()) {
		current_namespace_stack_ = parse_namespace_components(namespace_source);
	} else {
		current_namespace_stack_.clear();
	}

	// First, generate the FunctionDecl IR for the template instantiation
	// This must be done at the top level, BEFORE any function bodies that might call it
	generateTemplateFunctionDecl(inst_info);

	// Get the template function declaration
	const FunctionDeclarationNode& template_func_decl = inst_info.template_node_ptr->function_decl_node();
	const DeclarationNode& template_decl = template_func_decl.decl_node();

	// Create mangled name token
	Token mangled_token(
		Token::Type::Identifier,
		StringTable::getStringView(inst_info.mangled_name),
		template_decl.identifier_token().line(),
		template_decl.identifier_token().column(),
		template_decl.identifier_token().file_index());

	// Enter function scope
	symbol_table.enter_scope(ScopeType::Function);
	auto restore_template_instantiation_state = ScopeGuard([&]() {
		symbol_table.exit_scope();
		current_struct_name_ = saved_struct_name;
		current_namespace_stack_ = saved_namespace_stack;
	});

	// Get struct type info for member functions
	const TypeInfo* struct_type_info = nullptr;
	if (inst_info.struct_name.isValid()) {
		auto struct_type_it = getTypesByNameMap().find(inst_info.struct_name);
		if (struct_type_it != getTypesByNameMap().end()) {
			struct_type_info = struct_type_it->second;
		}
	}
	if (struct_type_info != nullptr) {
		current_struct_name_ = inst_info.struct_name;
	}

	// For member functions, add implicit 'this' pointer to symbol table
	// This is needed so member variable access works during template body parsing
	if (struct_type_info) {
		// Create a 'this' pointer type (pointer to the struct)
		auto this_type_node = ASTNode::emplace_node<TypeSpecifierNode>(
			struct_type_info->type_index_.withCategory(TypeCategory::Struct),
			64, // Pointer size in bits
			template_decl.identifier_token(),
			CVQualifier::None,
			ReferenceQualifier::None);

		// Set pointer depth to 1 (this is a pointer)
		this_type_node.as<TypeSpecifierNode>().add_pointer_level(CVQualifier::None);

		// Create 'this' declaration
		Token this_token(Token::Type::Identifier, "this"sv,
						 template_decl.identifier_token().line(),
						 template_decl.identifier_token().column(),
						 template_decl.identifier_token().file_index());
		auto this_decl = ASTNode::emplace_node<DeclarationNode>(this_type_node, this_token);

		// Add 'this' to symbol table
		symbol_table.insert("this"sv, this_decl);
	}

	// Add function parameters to symbol table for name resolution during body parsing
	for (size_t i = 0; i < template_func_decl.parameter_nodes().size(); ++i) {
		const auto& param_node = template_func_decl.parameter_nodes()[i];
		if (param_node.is<DeclarationNode>()) {
			const DeclarationNode& param_decl = param_node.as<DeclarationNode>();

			// Create declaration with concrete type
			if (i < inst_info.template_args.size()) {
				TypeCategory concrete_cat = inst_info.template_args[i];
				auto concrete_type_node = ASTNode::emplace_node<TypeSpecifierNode>(
					concrete_cat,
					TypeQualifier::None,
					get_type_size_bits(concrete_cat),
					param_decl.identifier_token(), CVQualifier::None);
				auto concrete_param_decl = ASTNode::emplace_node<DeclarationNode>(concrete_type_node, param_decl.identifier_token());
				symbol_table.insert(param_decl.identifier_token().value(), concrete_param_decl);
			} else {
				symbol_table.insert(param_decl.identifier_token().value(), param_node);
			}
		}
	}

	// Parse the template body with concrete types
	// Pass the struct name and type index so the parser can set up member function context
	auto body_node_opt = parser_.templateEngine().parseTemplateBody(
		inst_info.body_position,
		inst_info.template_param_names,
		inst_info.template_args,
		inst_info.struct_name.isValid() ? inst_info.struct_name : StringHandle(), // Pass struct name
		struct_type_info ? struct_type_info->type_index_ : TypeIndex{} // Pass type index
	);

	if (body_node_opt.has_value()) {
		if (body_node_opt->is<BlockNode>()) {
			const BlockNode& block = body_node_opt->as<BlockNode>();
			const auto& stmts = block.get_statements();

			// Visit each statement in the block to generate IR
			for (size_t i = 0; i < stmts.size(); ++i) {
				visit(stmts[i]);
			}
		}
	} else {
		throw InternalError(std::string(StringBuilder()
			.append("Template instantiation for '")
			.append(StringTable::getStringView(inst_info.qualified_template_name))
			.append("' reached legacy IR generation without a parsed template body")
			.commit()));
	}

	// Add implicit return for void functions
	const TypeSpecifierNode& return_type = template_decl.type_specifier_node();
	if (return_type.category() == TypeCategory::Void) {
		ReturnOp ret_op; // No return value for void
		ir_.addInstruction(IrInstruction(IrOpcode::Return, std::move(ret_op), mangled_token));
	}
}

ExprResult AstToIr::generateTemplateParameterReferenceIr(const TemplateParameterReferenceNode& templateParamRefNode) {
	throw InternalError(std::string(StringBuilder()
		.append("Template parameter '")
		.append(templateParamRefNode.param_name().view())
		.append("' reached IR generation without being substituted")
		.commit()));
}
