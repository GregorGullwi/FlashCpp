#include "Parser.h"
#include "CallNodeHelpers.h"
#include "IrGenerator.h"
#include "OverloadResolution.h"
#include "SemanticAnalysis.h"
#include "StringLiteralTokenUtils.h"
#include "TypeSizeQuery.h"
#include "AstTraversal.h"
#include "CanonicalShapeTelemetry.h"

namespace {
static bool tryGetOrderedArrayObjectStorage(
	const TypeSpecifierNode& type_node,
	size_t& element_count,
	int& element_size_bits) {
	if (!orderedDeclaratorIsArrayObject(type_node) ||
		type_node.declarator_components().empty()) {
		return false;
	}
	const DeclaratorComponent& outer = type_node.declarator_components().front();
	if (outer.kind == DeclaratorComponentKind::UnknownBoundArray ||
		outer.payload == 0) {
		return false;
	}
	TypeSpecifierNode element_type = type_node;
	element_type.remove_outermost_ordered_declarator_component();
	element_size_bits = requireConcreteAliasResolvedCodegenSizeBits(
		element_type, "ordered array-object element storage");
	if (element_size_bits <= 0) {
		return false;
	}
	element_count = static_cast<size_t>(outer.payload);
	return true;
}

static size_t structMemberArrayElementCount(const StructMember& member) {
	size_t element_count = 1;
	for (const size_t dimension : member.array_dimensions) {
		element_count *= dimension;
	}
	return element_count;
}

// A user-defined conversion selected by sema runs at run time and the constant
// evaluator does not fold conversion functions. For static storage such an
// initializer is therefore a reference-returning call even when the source
// expression is a prvalue such as `A()`, so the expression's own value category
// cannot identify the runtime dependence.
static bool initializerSelectsConversionFunction(const SemanticAnalysis& sema, const ASTNode& init_node) {
	if (!init_node.is<ExpressionNode>()) {
		return false;
	}
	const std::optional<SemanticSlot> slot = sema.getSlot(&init_node.as<ExpressionNode>());
	if (!slot.has_value() || !slot->has_cast()) {
		return false;
	}
	const ImplicitCastInfo& cast_info = sema.castInfoTable()[slot->cast_info_index.value - 1];
	return cast_info.cast_kind == StandardConversionKind::UserDefined && cast_info.selected_conversion_function != nullptr;
}

// [dcl.init.aggr] brace elision: a braced subaggregate owns its clauses, while
// an unbraced scalar starts filling the current subaggregate from the enclosing
// list. The extents are the canonical array extents, so nested rows land on the
// same strides the array type uses. Leaves are visited in row-major order with
// an explicit frame stack, keeping array rank off the native stack.
// This walk covers only arrays whose canonical leaf element is a pointer or
// member pointer; arrays of records and scalars keep their previous paths.
// It is not AggregateElements::ClauseCursor: that cursor has no array-root entry
// point and yields member clause ranges, not the flat scalar index a relocation
// needs.
class StaticArrayInitializerWalker {
public:
	explicit StaticArrayInitializerWalker(std::span<const size_t> extents) : extents_(extents) {
		strides_.resize(extents.size(), 1);
		for (size_t dimension = extents.size(); dimension > 1; --dimension) {
			const size_t extent = extents[dimension - 1];
			if (extent != 0 && strides_[dimension - 1] > std::numeric_limits<size_t>::max() / extent) {
				throw InternalError("static array initializer stride is not representable");
			}
			strides_[dimension - 2] = strides_[dimension - 1] * extent;
		}
	}

	template <typename VisitLeaf> void walk(std::span<const ASTNode> clauses, VisitLeaf&& visit_leaf) {
		struct Frame {
			std::span<const ASTNode> clauses;
			size_t cursor;
			size_t next_index;
			size_t first_index;
			bool shares_parent_cursor;
		};
		std::vector<Frame> stack;
		stack.reserve(extents_.size() + 1);
		stack.push_back(Frame{clauses, 0, 0, 0, false});
		while (!stack.empty()) {
			Frame& frame = stack.back();
			const size_t level = stack.size() - 1;
			const size_t extent = extents_[level];
			if (frame.next_index >= extent || frame.cursor >= frame.clauses.size()) {
				const bool shares_parent_cursor = frame.shares_parent_cursor;
				const size_t cursor = frame.cursor;
				stack.pop_back();
				if (shares_parent_cursor && !stack.empty()) {
					stack.back().cursor = cursor;
				}
				continue;
			}
			const ASTNode& clause = frame.clauses[frame.cursor];
			const size_t element_index = frame.first_index + frame.next_index * strides_[level];
			++frame.next_index;
			if (level + 1 == extents_.size()) {
				++frame.cursor;
				if (const ASTNode* expression = scalarExpression(clause); expression != nullptr) {
					visit_leaf(*expression, element_index);
				}
				continue;
			}
			if (clause.is<InitializerListNode>()) {
				++frame.cursor;
				const std::span<const ASTNode> nested_clauses = clause.as<InitializerListNode>().initializers();
				stack.push_back(Frame{nested_clauses, 0, 0, element_index, false});
				continue;
			}
			// Brace elision: this subaggregate keeps consuming the enclosing list.
			const std::span<const ASTNode> shared_clauses = frame.clauses;
			const size_t shared_cursor = frame.cursor;
			stack.push_back(Frame{shared_clauses, shared_cursor, 0, element_index, true});
		}
	}

private:
	static const ASTNode* scalarExpression(const ASTNode& clause) {
		const ASTNode* current = &clause;
		while (current->is<InitializerListNode>()) {
			const InitializerListNode& list = current->as<InitializerListNode>();
			if (list.size() == 0) {
				return nullptr;
			}
			current = &list.initializers().front();
		}
		return current;
	}

	std::span<const size_t> extents_;
	std::vector<size_t> strides_;
};

[[noreturn]] void throwAmbiguousConstructorCallDiagnostic(CompileContext& context) {
	throw makeStructuredCompileError(
		context.diagnostics(),
		DiagnosticId::AmbiguousConstructorCall,
		DiagnosticSeverity::Error,
		SourceLocation(),
		"Ambiguous constructor call",
		{});
}

bool isExprResultXValue(const ExprResult& expr_result) {
	if (const auto* temp_var = std::get_if<TempVar>(&expr_result.value)) {
		return getTempVarMetadata(*temp_var).category == ValueCategory::XValue;
	}
	return false;
}

bool isExprResultPRValue(const ExprResult& expr_result) {
	if (const auto* temp_var = std::get_if<TempVar>(&expr_result.value)) {
		return getTempVarMetadata(*temp_var).category == ValueCategory::PRValue;
	}
	return false;
}

[[noreturn]] void reportNoMatchingConstructor(
	CompileContext& context,
	StringHandle struct_name,
	std::string_view init_kind,
	const Token& token) {
	const std::string message = std::string(StringBuilder()
									   .append("No matching constructor for ")
									   .append(init_kind)
									   .append(" of '")
									   .append(StringTable::getStringView(struct_name))
									   .append("'")
									   .append(formatTokenLocationSuffix(token))
									   .commit());
	throw makeStructuredCompileError(
		context.diagnostics(),
		DiagnosticId::NoMatchingConstructor,
		DiagnosticSeverity::Error,
		SourceLocation::fromToken(token),
		message,
		{});
}

[[noreturn]] void reportMismatchedSemaResolvedConstructor(StringHandle struct_name, std::string_view init_kind) {
	throw InternalError(std::string(StringBuilder()
		.append("Sema-normalized ")
		.append(init_kind)
		.append(" resolved the wrong constructor target for '")
		.append(StringTable::getStringView(struct_name))
		.append("'")
		.commit()));
}

bool allowsLegacyOverloadArgFallbackInNormalizedBody(const ASTNode& arg) {
	if (!arg.is<ExpressionNode>()) {
		return false;
	}

	const ExpressionNode& expr = arg.as<ExpressionNode>();
	return std::visit([](const auto& inner) -> bool {
		using T = std::decay_t<decltype(inner)>;
		if constexpr (std::is_same_v<T, IdentifierNode>) {
			// Sema-normalized bodies now cache overload-resolution types for
			// identifiers directly (constructor paths) or while annotating unresolved
			// calls, so codegen should not re-lookup declarations here anymore.
			return false;
		} else if constexpr (std::is_same_v<T, NumericLiteralNode> ||
							 std::is_same_v<T, BoolLiteralNode> ||
							 std::is_same_v<T, StringLiteralNode> ||
							 std::is_same_v<T, MemberAccessNode> ||
							 std::is_same_v<T, TernaryOperatorNode> ||
							 std::is_same_v<T, StaticCastNode> ||
							 std::is_same_v<T, ConstCastNode> ||
							 std::is_same_v<T, ReinterpretCastNode> ||
							 std::is_same_v<T, DynamicCastNode> ||
							 std::is_same_v<T, ConstructorCallNode> ||
							 std::is_same_v<T, InitializerListConstructionNode> ||
							 std::is_same_v<T, CallExprNode>) {
			return false;
		} else if constexpr (std::is_same_v<T, UnaryOperatorNode> ||
							 std::is_same_v<T, BinaryOperatorNode>) {
			return false;
		}
		return true;
	},
					  expr);
}

// Returns true when `arg` is a codegen-created overload-resolution argument that
// sema may not yet own through an exact AST slot. Range-for/structured-binding
// lowering still synthesizes IdentifierNode/UnaryOperatorNode expressions after
// sema normalization; prefer sema side tables first, then allow parser fallback
// only for this narrow expression shape.
bool isCodegenSynthesizedOverloadArg(const ASTNode& arg) {
	if (!arg.is<ExpressionNode>()) {
		return false;
	}

	const ExpressionNode& expr = arg.as<ExpressionNode>();
	return std::visit([](const auto& inner) -> bool {
		using T = std::decay_t<decltype(inner)>;
		if constexpr (std::is_same_v<T, IdentifierNode>) {
			return true;
		} else if constexpr (std::is_same_v<T, UnaryOperatorNode>) {
			return true;
		}
		return false;
	},
					  expr);
}

// In sema-normalized bodies, identifier-based same-type constructor selection
// must not silently fall back to symbol-table recovery when sema-owned
// overload-argument typing is missing. Other expression shapes remain
// compatibility paths for now.
bool shouldPropagateMissingSemaOverloadArgType(const ASTNode& arg) {
	if (!arg.is<ExpressionNode>()) {
		return false;
	}

	const ExpressionNode& expr = arg.as<ExpressionNode>();
	return std::holds_alternative<IdentifierNode>(expr);
}

std::string_view describeOverloadArgExprShape(const ASTNode& arg) {
	if (!arg.is<ExpressionNode>()) {
		return "non-expression";
	}

	const ExpressionNode& expr = arg.as<ExpressionNode>();
	return std::visit([](const auto& inner) -> std::string_view {
		using T = std::decay_t<decltype(inner)>;
		if constexpr (std::is_same_v<T, IdentifierNode>) {
			return "IdentifierNode";
		} else if constexpr (std::is_same_v<T, MemberAccessNode>) {
			return "MemberAccessNode";
		} else if constexpr (std::is_same_v<T, BinaryOperatorNode>) {
			return "BinaryOperatorNode";
		} else if constexpr (std::is_same_v<T, UnaryOperatorNode>) {
			return "UnaryOperatorNode";
		} else if constexpr (std::is_same_v<T, StaticCastNode>) {
			return "StaticCastNode";
		} else if constexpr (std::is_same_v<T, ConstCastNode>) {
			return "ConstCastNode";
		} else if constexpr (std::is_same_v<T, ReinterpretCastNode>) {
			return "ReinterpretCastNode";
		} else if constexpr (std::is_same_v<T, DynamicCastNode>) {
			return "DynamicCastNode";
		} else if constexpr (std::is_same_v<T, ConstructorCallNode>) {
			return "ConstructorCallNode";
		} else if constexpr (std::is_same_v<T, InitializerListConstructionNode>) {
			return "InitializerListConstructionNode";
		} else if constexpr (std::is_same_v<T, CallExprNode>) {
			return "CallExprNode";
		} else if constexpr (std::is_same_v<T, NumericLiteralNode>) {
			return "NumericLiteralNode";
		} else if constexpr (std::is_same_v<T, BoolLiteralNode>) {
			return "BoolLiteralNode";
		} else if constexpr (std::is_same_v<T, StringLiteralNode>) {
			return "StringLiteralNode";
		}
		return "other-expression";
	},
					  expr);
}

} // namespace

const ConstructorDeclarationNode* AstToIr::selectPublishedOrClassSameTypeConstructor(const ASTNode& init_expr,
	const TypeSpecifierNode& target_type, const StructTypeInfo& struct_info, bool prefer_move, const Token& token,
	SemanticConstructorSelectionDetails& selection_details) {
	if (target_type.category() != TypeCategory::Struct || target_type.is_reference() ||
		target_type.is_rvalue_reference() || target_type.runtime_pointer_depth() != 0) {
		return nullptr;
	}
	CVQualifier source_cv = CVQualifier::None;
	if (std::optional<TypeSpecifierNode> source_type = sema_.getOverloadResolutionArgType(init_expr);
		source_type.has_value()) {
		source_cv = source_type->cv_qualifier();
	}
	// One selector for both forms: the published fact carries its own details,
	// and the class-level view ranks the same candidate set with the source's
	// real cv-qualification instead of assuming a mutable referent.
	return sema_.selectSameTypeConstructorForInitializer(init_expr, struct_info, prefer_move ? ValueCategory::XValue : ValueCategory::LValue,
		source_cv, token, selection_details);
}

std::optional<TypeSpecifierNode> AstToIr::buildCodegenOverloadResolutionArgType(const ASTNode& arg) const {
	const bool has_exact_sema_type_slot = [&]() {
		if (!arg.is<ExpressionNode>()) {
			return false;
		}
		auto slot = sema_.getSlot(static_cast<const void*>(&arg.as<ExpressionNode>()));
		return slot.has_value() && slot->has_type();
	}();

	if (auto sema_overload_arg_type = sema_.parserSemanticServices().getOverloadResolutionArgType(arg);
		sema_overload_arg_type.has_value()) {
		return sema_overload_arg_type;
	}
	if (sema_normalized_current_function_ &&
		has_exact_sema_type_slot &&
		!allowsLegacyOverloadArgFallbackInNormalizedBody(arg)) {
		throw InternalError(std::string(StringBuilder()
			.append("Missing sema-owned overload-resolution argument type in sema-normalized body for ")
			.append(describeOverloadArgExprShape(arg))
			.commit()));
	}
	if (sema_normalized_current_function_ &&
		!has_exact_sema_type_slot &&
		!isCodegenSynthesizedOverloadArg(arg) &&
		!allowsLegacyOverloadArgFallbackInNormalizedBody(arg)) {
		throw InternalError(std::string(StringBuilder()
			.append("Missing sema-owned overload-resolution argument type and exact sema slot in sema-normalized body for ")
			.append(describeOverloadArgExprShape(arg))
			.commit()));
	}
	// Sema owns overload-argument typing. If sema has no type here, propagate
	// "unknown" and let callers follow their existing non-overload paths;
	// do not reconstruct argument types in codegen.
	return std::nullopt;
}

std::optional<TypeSpecifierNode> AstToIr::tryBuildCodegenOverloadResolutionArgType(const ASTNode& arg) const {
	// Centralized policy wrapper:
	// - propagate InternalError for normalized identifier paths where sema metadata
	//   is required;
	// - otherwise return unknown and let existing non-normalized/non-identifier
	//   compatibility fallbacks continue.
	try {
		return buildCodegenOverloadResolutionArgType(arg);
	} catch (const InternalError&) {
		if (sema_normalized_current_function_ &&
			shouldPropagateMissingSemaOverloadArgType(arg)) {
			throw;
		}
		return std::nullopt;
	}
}

bool AstToIr::isSameStructTypeForInitialization(TypeIndex lhs_type_index, TypeIndex rhs_type_index) const {
	if (!lhs_type_index.is_valid() || !rhs_type_index.is_valid()) {
		return false;
	}
	if (lhs_type_index == rhs_type_index) {
		return true;
	}
	const StructTypeInfo* lhs_struct_info = tryGetStructTypeInfo(lhs_type_index);
	const StructTypeInfo* rhs_struct_info = tryGetStructTypeInfo(rhs_type_index);
	if (lhs_struct_info && rhs_struct_info && isSameClassOrInstantiation(lhs_struct_info, rhs_struct_info)) {
		return true;
	}
	return sema_.isLogicallySameStructType(lhs_type_index, rhs_type_index);
}

std::optional<bool> AstToIr::getSameTypeConstructorPreference(const ASTNode& init_node, const TypeSpecifierNode& target_type) const {
	if (target_type.category() != TypeCategory::Struct || !target_type.type_index().is_valid()) {
		return std::nullopt;
	}
	const auto sameTypePreference = [&](const ConstructorDeclarationNode* selected) -> std::optional<bool> {
		if (selected == nullptr || selected->parameter_nodes().empty() || !selected->parameter_nodes()[0].is<DeclarationNode>()) {
			return std::nullopt;
		}
		const TypeSpecifierNode& param_type = selected->parameter_nodes()[0].as<DeclarationNode>().type_specifier_node();
		if ((!param_type.is_reference() && !param_type.is_rvalue_reference()) ||
			!isSameStructTypeForInitialization(param_type.type_index(), target_type.type_index())) {
			return std::nullopt;
		}
		return param_type.is_rvalue_reference();
	};
	// Sema's ExprId-keyed selection fact is the authority when published. The
	// remaining decision only needs the published source category; callers rank
	// the same candidate set once through selectPublishedOrClassSameTypeConstructor.
	if (auto published = sameTypePreference(sema_.getPublishedInitializerConstructor(init_node)); published.has_value()) {
		return published;
	}
	if (!init_node.is<ExpressionNode>()) {
		return std::nullopt;
	}
	const TypeSpecifierQueryResult init_query = sema_.parserSemanticServices().getExpressionTypeQuery(init_node);
	if (!init_query.hasValue() || init_query.type->category() != TypeCategory::Struct ||
		!isSameStructTypeForInitialization(init_query.type->type_index(), target_type.type_index())) {
		return std::nullopt;
	}
	// Sema's published source category is the authority for copy-vs-move. Do not
	// recover it from a TypeSpecifierNode reference marker; the caller ranks the
	// same candidate set once through selectPublishedOrClassSameTypeConstructor.
	return sema_.expressionSourceValueCategory(init_node) == ValueCategory::XValue;
}

const ConstructorDeclarationNode* AstToIr::getPublishedSameTypeConstructor(const ASTNode& init_node, const TypeSpecifierNode& target_type) const {
	if (!init_node.is<ExpressionNode>() || target_type.category() != TypeCategory::Struct ||
		target_type.is_reference() || target_type.is_rvalue_reference() || target_type.runtime_pointer_depth() != 0) {
		return nullptr;
	}
	const ConstructorDeclarationNode* selected = sema_.getPublishedInitializerConstructor(init_node);
	if (selected == nullptr) {
		return nullptr;
	}
	const ConstructorDeclarationNode& ctor = *selected;
	const auto& params = ctor.parameter_nodes();
	if (params.empty() || !params[0].is<DeclarationNode>()) {
		return nullptr;
	}
	const TypeSpecifierNode& param_type = params[0].as<DeclarationNode>().type_specifier_node();
	if ((!param_type.is_reference() && !param_type.is_rvalue_reference()) ||
		!isSameStructTypeForInitialization(param_type.type_index(), target_type.type_index())) {
		return nullptr;
	}
	return &ctor;
}

bool AstToIr::isSameTypeXValueSource(const ASTNode& init_node, const ExprResult& init_operands, const TypeSpecifierNode& target_type) const {
	if (auto same_type_ctor_preference = getSameTypeConstructorPreference(init_node, target_type); same_type_ctor_preference.has_value()) {
		return *same_type_ctor_preference;
	}

	return init_operands.category() == TypeCategory::Struct &&
		   target_type.category() == TypeCategory::Struct &&
		   init_operands.type_index.is_valid() &&
		   isSameStructTypeForInitialization(init_operands.type_index, target_type.type_index()) &&
		   isExprResultXValue(init_operands);
}

std::optional<AstToIr::NRVOCandidateKey> AstToIr::tryNRVOCandidateKey(const DeclarationNode& declaration) const {
	const Token& token = declaration.identifier_token();
	if (token.line() == 0) {
		return std::nullopt;
	}
	return NRVOCandidateKey{token.file_index(), token.line(), token.column()};
}

namespace {

struct NrvoScanItem {
	ASTNode node;
	size_t enclosing_block;
};

static constexpr size_t kNoEnclosingBlock = ~size_t{0};

bool nrvoTokenPrecedes(const Token& lhs, const Token& rhs) {
	if (lhs.file_index() != rhs.file_index()) {
		return lhs.file_index() < rhs.file_index();
	}
	if (lhs.line() != rhs.line()) {
		return lhs.line() < rhs.line();
	}
	return lhs.column() < rhs.column();
}

bool nrvoIsSeparateFunctionBody(const ASTNode& node) {
	return node.is<LambdaExpressionNode>() || node.is<StructDeclarationNode>() ||
		   node.is<FunctionDeclarationNode>() || node.is<ConstructorDeclarationNode>() ||
		   node.is<DestructorDeclarationNode>();
}

void appendNrvoScanChildren(const ASTNode& node, size_t enclosing_block, std::vector<NrvoScanItem>& worklist) {
	auto push = [&worklist, enclosing_block](const ASTNode& child) {
		if (child.has_value()) {
			worklist.push_back({child, enclosing_block});
		}
	};
	if (node.is<ExpressionNode>()) {
		std::visit([&](const auto& expression) {
			push(ASTNode(&expression));
		}, node.as<ExpressionNode>());
		return;
	}
	ExpressionStructure::visitExpressionChildren(node, [&](ExpressionStructure::ExpressionChildRole, const ASTNode& child) {
		push(child);
	});
	if (node.is<BlockNode>()) {
		for (const auto& statement : node.as<BlockNode>().get_statements()) {
			push(statement);
		}
	} else if (node.is<ReturnStatementNode>()) {
		if (const auto& expression = node.as<ReturnStatementNode>().expression(); expression.has_value()) {
			push(*expression);
		}
	} else if (node.is<IfStatementNode>()) {
		const auto& stmt = node.as<IfStatementNode>();
		if (stmt.has_init()) {
			push(*stmt.get_init_statement());
		}
		push(stmt.get_condition());
		push(stmt.get_then_statement());
		if (stmt.has_else()) {
			push(*stmt.get_else_statement());
		}
	} else if (node.is<ForStatementNode>()) {
		const auto& stmt = node.as<ForStatementNode>();
		if (stmt.has_init()) {
			push(*stmt.get_init_statement());
		}
		if (stmt.has_condition()) {
			push(*stmt.get_condition());
		}
		if (stmt.has_update()) {
			push(*stmt.get_update_expression());
		}
		push(stmt.get_body_statement());
	} else if (node.is<WhileStatementNode>()) {
		push(node.as<WhileStatementNode>().get_condition());
		push(node.as<WhileStatementNode>().get_body_statement());
	} else if (node.is<DoWhileStatementNode>()) {
		push(node.as<DoWhileStatementNode>().get_body_statement());
		push(node.as<DoWhileStatementNode>().get_condition());
	} else if (node.is<RangedForStatementNode>()) {
		const auto& stmt = node.as<RangedForStatementNode>();
		if (stmt.has_init_statement()) {
			push(*stmt.get_init_statement());
		}
		push(stmt.get_loop_variable_decl());
		push(stmt.get_range_expression());
		push(stmt.get_body_statement());
	} else if (node.is<SwitchStatementNode>()) {
		push(node.as<SwitchStatementNode>().get_condition());
		push(node.as<SwitchStatementNode>().get_body());
	} else if (node.is<CaseLabelNode>()) {
		const auto& label = node.as<CaseLabelNode>();
		push(label.get_case_value());
		if (label.has_statement()) {
			push(*label.get_statement());
		}
	} else if (node.is<DefaultLabelNode>()) {
		const auto& label = node.as<DefaultLabelNode>();
		if (label.has_statement()) {
			push(*label.get_statement());
		}
	} else if (node.is<ThrowStatementNode>()) {
		const auto& stmt = node.as<ThrowStatementNode>();
		if (!stmt.is_rethrow() && stmt.expression().has_value()) {
			push(*stmt.expression());
		}
	} else if (node.is<CatchClauseNode>()) {
		const auto& clause = node.as<CatchClauseNode>();
		if (clause.exception_declaration().has_value()) {
			push(*clause.exception_declaration());
		}
		push(clause.body());
	} else if (node.is<TryStatementNode>()) {
		const auto& stmt = node.as<TryStatementNode>();
		push(stmt.try_block());
		for (const auto& clause : stmt.catch_clauses()) {
			push(clause);
		}
	} else if (node.is<SehTryExceptStatementNode>()) {
		const auto& stmt = node.as<SehTryExceptStatementNode>();
		push(stmt.try_block());
		push(stmt.except_clause());
	} else if (node.is<SehTryFinallyStatementNode>()) {
		const auto& stmt = node.as<SehTryFinallyStatementNode>();
		push(stmt.try_block());
		push(stmt.finally_clause());
	} else if (node.is<SehExceptClauseNode>()) {
		push(node.as<SehExceptClauseNode>().body());
	} else if (node.is<SehFinallyClauseNode>()) {
		push(node.as<SehFinallyClauseNode>().body());
	} else if (node.is<VariableDeclarationNode>()) {
		const auto& variable = node.as<VariableDeclarationNode>();
		if (variable.initializer().has_value()) {
			push(*variable.initializer());
		}
	} else if (node.is<InitializerListNode>()) {
		for (const auto& initializer : node.as<InitializerListNode>().initializers()) {
			push(initializer);
		}
	}
}

StringHandle nrvoReturnIdentifier(const ReturnStatementNode& statement) {
	if (!statement.expression().has_value() || !statement.expression()->is<ExpressionNode>()) {
		return {};
	}
	const auto* identifier = std::get_if<IdentifierNode>(&statement.expression()->as<ExpressionNode>());
	return identifier != nullptr ? identifier->nameHandle() : StringHandle{};
}

bool nrvoBlockContains(size_t candidate_block, size_t return_block, const std::vector<size_t>& block_parents) {
	for (size_t block = return_block; block != kNoEnclosingBlock; block = block_parents[block]) {
		if (block == candidate_block) {
			return true;
		}
	}
	return false;
}

} // namespace

void AstToIr::prepareNRVOCandidates(const ASTNode& body, const TypeSpecifierNode& return_type) {
	pending_nrvo_candidate_.reset();
	nrvo_candidate_declarations_.reset();
	if (!current_function_has_hidden_return_param_ || return_type.category() != TypeCategory::Struct ||
		return_type.is_reference() || return_type.is_rvalue_reference() || !body.is<BlockNode>()) {
		return;
	}
	const TypeInfo* return_type_info = tryGetTypeInfo(return_type.type_index());
	const StructTypeInfo* return_struct_info = return_type_info != nullptr ? return_type_info->getStructInfo() : nullptr;
	if (return_struct_info == nullptr || !return_struct_info->hasUserDefinedConstructor() ||
		return_struct_info->sizeInBits().value < 64) {
		return;
	}

	auto isCandidateDeclaration = [this, &return_type](const VariableDeclarationNode& variable) {
		const StorageClass storage = variable.storage_class();
		if (storage == StorageClass::Static || storage == StorageClass::Extern || variable.is_thread_local() ||
			variable.is_constexpr() || variable.is_constinit()) {
			return false;
		}
		const TypeSpecifierNode& local_type = variable.declaration().type_specifier_node();
		if (local_type.is_reference() || local_type.is_rvalue_reference() || local_type.category() != TypeCategory::Struct ||
			!isSameStructTypeForInitialization(local_type.type_index(), return_type.type_index())) {
			return false;
		}
		if (const std::optional<ASTNode>& initializer = variable.initializer(); initializer.has_value()) {
			return initializer->is<InitializerListNode>() ||
				   (initializer->is<ExpressionNode>() &&
					std::holds_alternative<ConstructorCallNode>(initializer->as<ExpressionNode>()));
		}
		return true;
	};

	const VariableDeclarationNode* candidate = nullptr;
	Token candidate_token;
	size_t candidate_block = kNoEnclosingBlock;
	// The worklist is heap-backed because pushing all statements of a block gives
	// unbounded fan-out; the scan itself is iterative, so this frame does not
	// compound with logical nesting. One capacity is reused for both passes;
	// block_parents is a dense id-to-parent table that grows with block count.
	std::vector<size_t> block_parents{kNoEnclosingBlock};
	std::vector<NrvoScanItem> worklist;
	auto scanFunctionBody = [&](bool record_blocks, auto&& visit) {
		worklist.clear();
		worklist.push_back({body, kNoEnclosingBlock});
		size_t block_cursor = 1;
		while (!worklist.empty()) {
			const NrvoScanItem item = worklist.back();
			worklist.pop_back();
			const ASTNode& node = item.node;
			if (nrvoIsSeparateFunctionBody(node)) {
				continue;
			}
			size_t child_block = item.enclosing_block;
			if (node.is<BlockNode>()) {
				child_block = block_cursor++;
				if (record_blocks) {
					block_parents.push_back(item.enclosing_block);
				}
			}
			visit(item);
			appendNrvoScanChildren(node, child_block, worklist);
		}
	};

	bool multiple_candidates = false;
	scanFunctionBody(true, [&](const NrvoScanItem& item) {
		if (multiple_candidates || !item.node.is<VariableDeclarationNode>()) {
			return;
		}
		const auto& variable = item.node.as<VariableDeclarationNode>();
		if (!isCandidateDeclaration(variable)) {
			return;
		}
		if (candidate != nullptr) {
			multiple_candidates = true;
			return;
		}
		candidate = &variable;
		candidate_token = variable.declaration().identifier_token();
		candidate_block = item.enclosing_block;
	});
	if (multiple_candidates || candidate == nullptr || candidate_token.line() == 0 || candidate_block == kNoEnclosingBlock) {
		return;
	}
	const StringHandle candidate_name = candidate->declaration().identifier_token().handle();
	size_t candidate_returns = 0;
	bool invalid_exit = false;
	scanFunctionBody(false, [&](const NrvoScanItem& item) {
		if (invalid_exit || !item.node.is<ReturnStatementNode>()) {
			return;
		}
		const auto& statement = item.node.as<ReturnStatementNode>();
		const Token& exit_token = statement.return_token();
		if (exit_token.line() == 0) {
			invalid_exit = true;
			return;
		}
		if (nrvoTokenPrecedes(exit_token, candidate_token)) {
			return;
		}
		const StringHandle identifier = nrvoReturnIdentifier(statement);
		if (!identifier.isValid() || identifier != candidate_name ||
			!nrvoBlockContains(candidate_block, item.enclosing_block, block_parents)) {
			invalid_exit = true;
			return;
		}
		++candidate_returns;
	});
	if (invalid_exit || candidate_returns == 0) {
		return;
	}
	pending_nrvo_candidate_ = tryNRVOCandidateKey(candidate->declaration());
}
static size_t publishedArrayRank(const TypeSpecifierNode& type_node) {
	if (!type_node.is_array()) {
		return 0;
	}
	std::vector<size_t> storage;
	return copyRequiredArrayExtents(requireFrontendContext().canonicalTypes(), type_node, storage).size();
}

StringHandle AstToIr::resolveStaticStorageSymbol(std::string_view name) {
	// A function target is stored under its mangled symbol; an object under its
	// (possibly namespace-mangled or static-member-qualified) variable name.
	std::optional<ASTNode> symbol = lookupSymbol(name);
	if (!symbol.has_value()) {
		symbol = gSymbolTable.lookup(name);
	}
	if (symbol.has_value() && symbol->is<FunctionDeclarationNode>()) {
		const FunctionDeclarationNode& function = symbol->as<FunctionDeclarationNode>();
		return StringTable::getOrInternStringHandle(
			function.has_mangled_name() ? function.mangled_name() : generateMangledNameForCall(function, StringHandle{}, {}));
	}
	const StringHandle simple_name_handle = StringTable::getOrInternStringHandle(name);
	auto it = global_variable_names_.find(simple_name_handle);
	return (it != global_variable_names_.end()) ? it->second : simple_name_handle;
}

std::optional<AstToIr::StaticStorageAddress> AstToIr::resolveStaticStorageAddress(const ASTNode& node, ConstExpr::EvaluationContext& evaluation_context) {
	if (!node.is<ExpressionNode>() || global_symbol_table_ == nullptr) {
		return std::nullopt;
	}
	// Namespace-scope initializers resolve simple names through the enclosing
	// namespace chain, not only the global scope.
	auto lookup_static_object_symbol = [&](StringHandle handle) -> std::optional<ASTNode> {
		if (!current_namespace_stack_.empty()) {
			const NamespaceHandle current_namespace = buildNamespaceHandleFromStrings(current_namespace_stack_);
			if (current_namespace.isValid()) {
				if (auto resolved = global_symbol_table_->lookup_in_namespace_chain(current_namespace, handle); resolved.has_value()) {
					return resolved->symbol;
				}
			}
		}
		return global_symbol_table_->lookup(handle);
	};
	const ExpressionNode& expr = node.as<ExpressionNode>();
	if (const auto* identifier = std::get_if<IdentifierNode>(&expr)) {
		const std::optional<ASTNode> symbol = lookup_static_object_symbol(identifier->nameHandle());
		if (!symbol.has_value() || !symbol->is<VariableDeclarationNode>()) {
			return std::nullopt;
		}
		const VariableDeclarationNode& declaration = symbol->as<VariableDeclarationNode>();
		const DeclarationNode& declaring_node = declaration.declaration();
		const TypeSpecifierNode& declared_type = declaring_node.type_specifier_node();
		if (declared_type.is_reference() || declared_type.is_rvalue_reference()) {
			// The name denotes the referenced object, not the reference slot, so
			// follow the stored alias rather than addressing the alias object.
			if (!declaration.initializer().has_value()) {
				return std::nullopt;
			}
			return resolveStaticStorageAddress(*declaration.initializer(), evaluation_context);
		}
		StaticStorageAddress result;
		result.symbol = declaring_node.has_mangled_name()
			? StringTable::getOrInternStringHandle(declaring_node.mangled_name())
			: resolveStaticStorageSymbol(identifier->name());
		result.is_array_object = sema_.declarationDenotesArrayObject(declaring_node);
		return result;
	}
	if (const auto* qualified = std::get_if<QualifiedIdentifierNode>(&expr)) {
		if (const std::optional<SemanticAnalysis::ResolvedQualifiedIdentifierInfo> resolved = sema_.getResolvedQualifiedIdentifier(qualified); resolved.has_value()) {
			if (resolved->kind != SemanticAnalysis::ResolvedQualifiedIdentifierInfo::Kind::Symbol &&
				resolved->kind != SemanticAnalysis::ResolvedQualifiedIdentifierInfo::Kind::StaticMember) {
				// Enum constants, member functions, and non-static data members
				// are values or member pointers here, not static object storage.
				return std::nullopt;
			}
			const TypeSpecifierNode& declared_type = resolved->type;
			if (declared_type.is_reference() || declared_type.is_rvalue_reference()) {
				const auto* variable = resolved->symbol.get_if<VariableDeclarationNode>();
				if (variable == nullptr || !variable->initializer().has_value()) {
					return std::nullopt;
				}
				return resolveStaticStorageAddress(*variable->initializer(), evaluation_context);
			}
			if (resolved->storage_name.isValid()) {
				StaticStorageAddress result;
				result.symbol = resolved->storage_name;
				result.is_array_object = sema_.typeDenotesArrayObject(declared_type) || declared_type.is_array();
				return result;
			}
		}
		std::optional<ASTNode> symbol = global_symbol_table_->lookup_qualified(qualified->namespace_handle(), qualified->nameHandle());
		if (!symbol.has_value()) {
			symbol = global_symbol_table_->lookup(qualified->full_name());
		}
		if (!symbol.has_value()) {
			symbol = lookup_static_object_symbol(qualified->nameHandle());
		}
		if (!symbol.has_value()) {
			return std::nullopt;
		}
		const DeclarationNode* declaration = get_decl_from_symbol(*symbol);
		if (declaration == nullptr) {
			return std::nullopt;
		}
		const TypeSpecifierNode& declared_type = declaration->type_specifier_node();
		if (declared_type.is_reference() || declared_type.is_rvalue_reference()) {
			const auto* variable = symbol->get_if<VariableDeclarationNode>();
			if (variable == nullptr || !variable->initializer().has_value()) {
				return std::nullopt;
			}
			return resolveStaticStorageAddress(*variable->initializer(), evaluation_context);
		}
		StaticStorageAddress result;
		result.symbol = declaration->has_mangled_name()
			? StringTable::getOrInternStringHandle(declaration->mangled_name())
			: resolveStaticStorageSymbol(qualified->full_name());
		result.is_array_object = sema_.declarationDenotesArrayObject(*declaration);
		return result;
	}
	if (const auto* member_access = std::get_if<MemberAccessNode>(&expr)) {
		if (member_access->is_arrow()) {
			return std::nullopt;
		}
		std::optional<StaticStorageAddress> base = resolveStaticStorageAddress(member_access->object(), evaluation_context);
		if (!base.has_value()) {
			return std::nullopt;
		}
		const std::optional<TypeSpecifierNode> base_type = ConstExpr::Evaluator::tryQueryExpressionType(member_access->object(), evaluation_context);
		if (!base_type.has_value() || !base_type->type_index().is_valid()) {
			return std::nullopt;
		}
		const auto resolved_member = FlashCpp::gLazyMemberResolver.resolve(base_type->type_index(), StringTable::getOrInternStringHandle(
			member_access->member_name()));
		if (!resolved_member) {
			return std::nullopt;
		}
		if (resolved_member.member->is_reference() || resolved_member.member->bitfield_width.has_value()) {
			// A reference member's slot stores an address; a bit-field has no
			// addressable storage. Neither can be named by this relocation.
			return std::nullopt;
		}
		const int64_t member_offset = static_cast<int64_t>(resolved_member.adjusted_offset);
		if (member_offset < 0 || base->byte_addend > std::numeric_limits<int64_t>::max() - member_offset) {
			throw InternalError("static member address offset is not representable");
		}
		base->byte_addend += member_offset;
		base->is_array_object = resolved_member.member->is_array;
		return base;
	}
	if (const auto* subscript = std::get_if<ArraySubscriptNode>(&expr)) {
		const TypeId base_type_id = sema_.getExpressionStructuralTypeId(subscript->array_expr());
		if (!base_type_id) {
			return std::nullopt;
		}
		CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
		const std::optional<CanonicalArrayDecayStep> step = canonicalArrayDecayStep(canonical_types, base_type_id);
		if (!step.has_value() || !step->operand_is_array) {
			// A pointer-valued base needs the pointer's current value, which is
			// not available while an object file's data section is being built.
			return std::nullopt;
		}
		std::optional<StaticStorageAddress> base = resolveStaticStorageAddress(subscript->array_expr(), evaluation_context);
		if (!base.has_value()) {
			return std::nullopt;
		}
		const ConstExpr::EvalResult index_result = ConstExpr::Evaluator::evaluate(subscript->index_expr(), evaluation_context);
		if (!index_result.success() || index_result.as_int() < 0) {
			return std::nullopt;
		}
		const int64_t element_index = index_result.as_int();
		const int64_t stride = step->element_size_bits / 8;
		if (stride <= 0 || element_index > std::numeric_limits<int64_t>::max() / stride) {
			throw InternalError("static array element offset is not representable");
		}
		const int64_t element_offset = element_index * stride;
		if (base->byte_addend > std::numeric_limits<int64_t>::max() - element_offset) {
			throw InternalError("static array element address offset is not representable");
		}
		base->byte_addend += element_offset;
		const TypeId element_type = shapeAfterTopCvAndReference(canonical_types, step->element_type);
		base->is_array_object = canonical_types.node(element_type).kind == CanonicalTypeKind::Array;
		return base;
	}
	if (const auto* unary = std::get_if<UnaryOperatorNode>(&expr)) {
		if (unary->op() == "&") {
			return resolveStaticStorageAddress(unary->get_operand(), evaluation_context);
		}
	}
	return std::nullopt;
}

void AstToIr::visitVariableDeclarationNode(const ASTNode& ast_node) {
	const VariableDeclarationNode& node = ast_node.as<VariableDeclarationNode>();
	const auto& decl = node.declaration();
	const auto& type_node = decl.type_specifier_node();
	// This slice migrates storage for an outer pointer object, reference, or a
	// member pointer (which lowers as a fixed-size scalar). An ordered array
	// object owns inline storage and its brace initializer is lowered below.
	// An ordered bare callable stays fail-closed.
	const size_t runtime_pointer_depth = type_node.runtime_pointer_depth();
	const bool is_member_pointer_object =
		type_node.is_member_function_pointer() ||
		type_node.is_member_object_pointer_type();
	// Defining an object of a polymorphic class ODR-uses the class. A namespace-
	// scope or static object is laid out with a vptr referring to the complete
	// object's vftable, so this TU must publish the vftable and the inline bodies
	// its slots name. Pointers and references do not define the class object.
	if (runtime_pointer_depth == 0 && !type_node.is_reference() && !type_node.is_rvalue_reference() &&
		type_node.category() == TypeCategory::Struct && type_node.type_index().is_valid()) {
		if (const TypeInfo* object_type_info = tryGetTypeInfo(type_node.type_index());
			object_type_info != nullptr && object_type_info->getStructInfo() != nullptr) {
			requestVtableSlotMemberBodies(*object_type_info->getStructInfo());
		}
	}
	// A projectable ordered spine lowers through the flat projection (its
	// pointer/array fields and cold signature carry the complete shape), so only
	// a non-projectable array/outer-callable object stays fail-closed here.
	const bool ordered_array_object =
		!type_node.is_reference() && !type_node.is_rvalue_reference() &&
		type_node.has_ordered_declarator() &&
		!type_node.ordered_declarator_has_legacy_projection() &&
		orderedDeclaratorIsArrayObject(type_node);
	if (type_node.has_ordered_declarator() &&
		!type_node.ordered_declarator_has_legacy_projection() &&
		runtime_pointer_depth == 0 && !type_node.is_reference() &&
		!is_member_pointer_object && !ordered_array_object) {
		throw InternalError(
			"interleaved declarator reached unmigrated array-object IR lowering");
	}
	size_t ordered_array_element_count = 0;
	int ordered_array_element_bits = 0;
	const bool has_ordered_array_storage =
		ordered_array_object &&
		tryGetOrderedArrayObjectStorage(
			type_node,
			ordered_array_element_count,
			ordered_array_element_bits);
	auto flushFullExpressionTemps = [this]() {
		emitAndClearFullExpressionTempDestructors();
	};
	struct FullExpressionTempFlushGuard {
		decltype(flushFullExpressionTemps)& flush;
		~FullExpressionTempFlushGuard() {
			flush();
		}
	} full_expression_temp_flush_guard{flushFullExpressionTemps};
	// Numeric identity of this declaration. Locals claim it below, after the
	// global/static path returns.
	LocalVarId local_var_id{};
	bool is_nrvo_candidate = false;
	bool track_construction = false;
	bool initialized_directly_in_destination = false;
	DestructorSkip destructor_skip = DestructorSkip::None;
	const StringHandle declared_spelling = decl.identifier_token().handle();
	// Records the declaration's identity rather than the spelling, because
	// unwinding resolves the variable through the function's frame table. The
	// id is assigned below (for locals) after this lambda is constructed, so it
	// must be captured by reference.
	auto register_destructor_if_needed = [this, &local_var_id, &destructor_skip](const TypeInfo* type_info) {
		if (!type_info || !type_info->getStructInfo() || !needsDestructorCleanup(*type_info->getStructInfo())) {
			return;
		}
		registerVariableWithDestructor(VariableKey{local_var_id}, type_info->name(), destructor_skip);
	};

		// Check if this is a global variable (declared at global scope)
	bool is_global = (symbol_table.get_current_scope_type() == ScopeType::Global);

		// Check if this is a static local variable
	bool is_static_local = (node.storage_class() == StorageClass::Static && !is_global);

	if (is_global || is_static_local) {
			// Handle global variable or static local variable
		const NamespaceHandle declaration_namespace = buildNamespaceHandleFromStrings(current_namespace_stack_);
		const bool is_anonymous_namespace = NameMangling::hasAnonymousNamespaceComponent(declaration_namespace);
		if (is_static_local) {
			if (!symbol_table.insert(decl.identifier_token().value(), ast_node)) {
				throw InternalError("Expected identifier to be unique");
			}
		}
			// For static locals, mangle the name to include the function name
			// Use StringBuilder to create a persistent string_view
			// (string_view in GlobalVariableDeclOp would dangle if we used local std::string)
		StringBuilder sb;
		if (decl.has_mangled_name()) {
			sb.append(decl.mangled_name());
		} else if (is_static_local) {
				// Use the mangled function name (per instantiation) to ensure uniqueness
				// across template instantiations (e.g. Box<int>::next vs Box<char>::next).
			StringHandle fn_name = current_function_mangled_name_.isValid()
									   ? current_function_mangled_name_
									   : current_function_name_;
			sb.append(fn_name).append(".");
			// Lambda specializations share one storage identity across operator()
			// and __invoke, so the source declaration distinguishes static locals
			// that reuse the same spelling in different scopes.
			if (StringTable::getStringView(fn_name).starts_with("__lambda_"sv)) {
				sb.append(static_cast<uint64_t>(decl.identifier_token().line()))
					.append("_")
					.append(static_cast<uint64_t>(decl.identifier_token().column()))
					.append(".");
			}
			sb.append(decl.identifier_token().value());
		} else {
				// For global variables, include namespace path for proper mangling
			if (!current_namespace_stack_.empty()) {

					// For variables in anonymous namespaces with Itanium mangling,
					// we need to generate a unique mangled name
				if (is_anonymous_namespace && NameMangling::g_mangling_style == NameMangling::ManglingStyle::Itanium) {
						// Generate proper Itanium mangling for anonymous namespace variable
					sb.append("_ZN");  // Start nested name
					for (const auto& ns : current_namespace_stack_) {
						if (ns.empty()) {
								// Anonymous namespace: use _GLOBAL__N_1
							sb.append("12_GLOBAL__N_1");
						} else {
							sb.append(std::to_string(ns.size())).append(ns);
						}
					}
						// Add variable name
					std::string_view var_id = decl.identifier_token().value();
					sb.append(std::to_string(var_id.size())).append(var_id);
					sb.append("E");	// End nested name
				} else {
						// For MSVC or named namespaces, use namespace::variable format
					for (const auto& ns : current_namespace_stack_) {
						sb.append(ns).append("::");
					}
					sb.append(decl.identifier_token().value());
				}
			} else {
				sb.append(decl.identifier_token().value());
			}
		}
		std::string_view var_name_view = sb.commit();
			// Phase 3: Intern the string using StringTable
			StringHandle var_name = StringTable::getOrInternStringHandle(var_name_view);
		if (is_global && decl.has_mangled_name()) {
			if (emitted_static_members_.contains(var_name)) {
				return;
			}
			emitted_static_members_.insert(var_name);
		}
		auto record_static_local = [&]() {
			StaticLocalInfo info;
			info.mangled_name = var_name;
			int size_bits = type_node.size_in_bits();
			// A pointer-to-array is one pointer whose flat projection may keep the
			// row's element size. Loads of this storage must still read the whole
			// pointer; the canonical pointer shape decides, not the flat width.
			// A member pointer is one 64-bit object too, even when its flat
			// projection keeps the pointee's 32-bit size.
			if (size_bits != POINTER_SIZE_BITS) {
				const TypeId canonical_type_id = sema_.canonicalStructuralTypeId(type_node);
				if (type_node.is_member_object_pointer_type() || type_node.is_member_function_pointer() || (canonical_type_id &&
					canonicalPointerShape(requireFrontendContext().canonicalTypes(), canonical_type_id).isPointer())) {
					size_bits = POINTER_SIZE_BITS;
				}
			}
			info.size_in_bits = SizeInBits{size_bits};
			TypeCategory semantic_type = resolve_type_alias(type_node.type_index());
			info.type_index = carriesSemanticTypeIndex(semantic_type)
				? type_node.type_index()
				: nativeTypeIndex(semantic_type);
			static_local_names_[decl.identifier_token().handle()] = info;
		};
		if (is_static_local && !emitted_static_locals_.insert(var_name).second) {
			record_static_local();
			return;
		}

			// Store mapping from simple name to mangled name for later lookups
			// This is needed for anonymous namespace variables
			// Phase 4: Using StringHandle for both key and value
		StringHandle simple_name_handle = decl.identifier_token().handle();
		if (var_name_view != decl.identifier_token().value()) {
			global_variable_names_[simple_name_handle] = var_name;
		}

			// Create GlobalVariableDeclOp
		GlobalVariableDeclOp op;
		op.type_index = type_node.type_index();
		op.binding = is_anonymous_namespace ? GlobalDataBinding::TranslationUnitLocal : GlobalDataBinding::External;
		// For pointers and references, size is sizeof(void*) regardless of base type.
		// An array object whose flat projection carries non-empty pointer levels
		// has a pointer/callable element (for example `int (*a[2])(int)`), so its
		// element still occupies one machine word even though the declared
		// entity's own outermost wrapper is the array (runtime_pointer_depth()==0).
		const bool has_pointer_element = type_node.is_array() && type_node.hasPointerElement();
		if (has_ordered_array_storage) {
			op.size_in_bits = SizeInBits{ordered_array_element_bits};
		} else if (runtime_pointer_depth > 0 || type_node.is_reference() || type_node.is_function_pointer() || has_pointer_element) {
			op.size_in_bits = SizeInBits{static_cast<int>(sizeof(void*)) * 8};
		} else {
			op.size_in_bits = SizeInBits{type_node.size_in_bits()};
		}
		op.var_name = var_name;	// Phase 3: Now using StringHandle
		op.element_count = has_ordered_array_storage ? ordered_array_element_count : 1;

			// Helper to append a value as raw bytes in little-endian format
		auto appendValueAsBytes = [](std::vector<char>& data, unsigned long long value, size_t byte_count) {
			for (size_t i = 0; i < byte_count; ++i) {
				data.push_back(static_cast<char>((value >> (i * 8)) & 0xFF));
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
		// One schema walk over a materialized aggregate EvalResult tree. Packing
		// bytes and collecting relocations differ only in the leaf action, so both
		// share this base/member/nested-record/array traversal and its absolute
		// offsets. Leaf callbacks also receive the leaf byte width because an array
		// element is narrower than its member.
		auto walkStructEvalResultLeaves = [&](auto& self, const StructTypeInfo& struct_info, const ConstExpr::EvalResult& eval_result,
											  size_t base_offset, size_t depth, bool fail_closed_on_depth_limit, auto& on_leaf) -> void {
			if (depth >= kPackStructMaxDepth) {
				if (fail_closed_on_depth_limit) {
					throw InternalError("static aggregate relocation walk exceeded its recursion limit");
				}
				FLASH_LOG(Codegen, Warning, "packStructEvalResultIntoInitData: recursion depth limit (",
						  kPackStructMaxDepth, ") exceeded, skipping deeper nesting");
				return;
			}
			for (size_t base_index = 0; base_index < struct_info.base_classes.size() && base_index < eval_result.object_base_values.size(); ++base_index) {
				const BaseClassSpecifier& base = struct_info.base_classes[base_index];
				const TypeInfo* base_type_info = resolveToConcreteStructTypeInfo(base.type_index);
				const StructTypeInfo* base_struct = base_type_info ? base_type_info->getStructInfo() : nullptr;
				if (base_struct != nullptr) {
					self(self, *base_struct, eval_result.object_base_values[base_index], base_offset + base.offset, depth + 1, fail_closed_on_depth_limit, on_leaf);
				}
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
					const size_t total_elements = structMemberArrayElementCount(member);
					if (total_elements == 0) {
						continue;
					}
					if (const TypeInfo* elem_type_info = resolveToConcreteStructTypeInfo(member.type_index)) {
						if (const StructTypeInfo* elem_struct = elem_type_info->getStructInfo()) {
							const size_t element_bytes = toSizeT(elem_struct->sizeInBytes());
							for (size_t elem_i = 0; elem_i < member_result.array_elements.size() && elem_i < total_elements; ++elem_i) {
								self(self, *elem_struct, member_result.array_elements[elem_i], abs_offset + elem_i * element_bytes, depth + 1, fail_closed_on_depth_limit, on_leaf);
							}
							continue;
						}
					}
					const size_t element_size = member.size / total_elements;
					if (!member_result.array_elements.empty()) {
						for (size_t elem_i = 0; elem_i < member_result.array_elements.size() && elem_i < total_elements; ++elem_i) {
							on_leaf(abs_offset + elem_i * element_size, member, element_size, member_result.array_elements[elem_i]);
						}
					} else {
						for (size_t elem_i = 0; elem_i < member_result.array_values.size() && elem_i < total_elements; ++elem_i) {
							const ConstExpr::EvalResult element_value = ConstExpr::EvalResult::from_int(member_result.array_values[elem_i]);
							on_leaf(abs_offset + elem_i * element_size, member, element_size, element_value);
						}
					}
					continue;
				}
				if (const TypeInfo* member_type_info = resolveToConcreteStructTypeInfo(member.type_index)) {
					if (const StructTypeInfo* nested_struct = member_type_info->getStructInfo();
						nested_struct && !member_result.object_member_bindings.empty()) {
						self(self, *nested_struct, member_result, abs_offset, depth + 1, fail_closed_on_depth_limit, on_leaf);
						continue;
					}
				}
				on_leaf(abs_offset, member, member.size, member_result);
			}
		};
		auto packStructEvalResultIntoInitData = [&](std::vector<char>& init_data, const StructTypeInfo& struct_info, const ConstExpr::EvalResult& eval_result,
													size_t base_offset) -> void {
			auto write_leaf = [&](size_t abs_offset, const StructMember& member, size_t leaf_size, const ConstExpr::EvalResult& leaf) {
				unsigned long long value = aggregateMemberLeafRawValue(member, leaf);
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
					writeRawValueAtOffset(init_data, abs_offset, leaf_size, value);
				}
			};
			walkStructEvalResultLeaves(walkStructEvalResultLeaves, struct_info, eval_result, base_offset, 0, false, write_leaf);
		};
		auto packArrayResultIntoInitData =
			[&](std::vector<char>& init_data, const ConstExpr::EvalResult& array_result, TypeCategory element_type, size_t total_elements, size_t element_size) {
				size_t element_index = 0;
				auto packLevel = [&](const auto& self, const ConstExpr::EvalResult& current) -> void {
					if (element_size == 0 || element_index >= total_elements) {
						return;
					}
					if (current.is_array) {
						if (!current.array_elements.empty()) {
							for (const auto& child : current.array_elements) {
								if (element_index >= total_elements) break;
								self(self, child);
							}
						} else {
							for (int64_t child_value : current.array_values) {
								if (element_index >= total_elements) break;
								writeRawValueAtOffset(
									init_data,
									element_index * element_size,
									element_size,
									evalResultMemberToRaw(ConstExpr::EvalResult::from_int(child_value), element_type));
								element_index++;
							}
						}
						return;
					}

					if (current.object_type_index.is_valid() && !current.object_member_bindings.empty()) {
						if (const TypeInfo* element_type_info = resolveToConcreteStructTypeInfo(current.object_type_index)) {
							if (const StructTypeInfo* element_struct = element_type_info->getStructInfo()) {
								packStructEvalResultIntoInitData(init_data, *element_struct, current, element_index * element_size);
								element_index++;
								return;
							}
						}
					}

					writeRawValueAtOffset(
						init_data,
						element_index * element_size,
						element_size,
						evalResultMemberToRaw(current, element_type));
					element_index++;
				};

				packLevel(packLevel, array_result);
			};
		auto resolveGlobalRelocTarget = [&](std::string_view name) -> StringHandle {
			return resolveStaticStorageSymbol(name);
		};
		// Resolve one aggregate-initializer element to a symbol whose absolute
		// address is stored. Accepts `&name`, a bare function name, `&name` for
		// an object, and `&arr[0]`. Function targets use the mangled symbol.
		auto resolveGlobalElementReloc = [&](const ASTNode& element) -> std::optional<StringHandle> {
			if (!element.is<ExpressionNode>())
				return std::nullopt;
			const ExpressionNode& expr = element.as<ExpressionNode>();
			const ASTNode* target = &element;
			if (std::holds_alternative<UnaryOperatorNode>(expr)) {
				const auto& unary = std::get<UnaryOperatorNode>(expr);
				if (unary.op() != "&" || !unary.get_operand().is<ExpressionNode>())
					return std::nullopt;
				target = &unary.get_operand();
			}
			if (!target->is<ExpressionNode>())
				return std::nullopt;
			const auto* identifier = std::get_if<IdentifierNode>(&target->as<ExpressionNode>());
			if (identifier == nullptr)
				return std::nullopt;
			return resolveGlobalRelocTarget(identifier->name());
		};
		// Byte offset of the addressed subobject inside the relocation target.
		// `pointer_offset` counts elements of the pointer's pointee type, so the
		// same pointer-arithmetic stride that scales `p + n` scales the addend.
		// The canonical pointee decides that stride: a pointer-to-array steps by
		// the complete array object, not by its flat scalar element.
		auto globalRelocAddend = [&](TypeIndex pointee_type, TypeId pointer_type, int pointer_depth, int64_t element_offset) -> int64_t {
			if (element_offset == 0) {
				return 0;
			}
			if (element_offset < 0) {
				throw InternalError("static pointer relocation has a negative element offset");
			}
			if (pointer_depth <= 0) {
				throw InternalError("static pointer relocation has no pointee type");
			}
			int64_t stride = 0;
			if (pointer_type) {
				const CanonicalPointerShape shape = canonicalPointerShape(requireFrontendContext().canonicalTypes(), pointer_type);
				if (shape.isPointer()) {
					const std::optional<CanonicalArrayDecayStep> step = canonicalArrayDecayStep(requireFrontendContext().canonicalTypes(), pointer_type);
					if (!step.has_value() || step->element_size_bits <= 0) {
						throw InternalError("static pointer relocation has no canonical pointee size");
					}
					stride = step->element_size_bits / 8;
				}
			}
			if (stride == 0) {
				stride = static_cast<int64_t>(getPointerElementSize(pointee_type, pointer_depth));
			}
			if (stride <= 0) {
				throw InternalError("static pointer relocation has no pointee size");
			}
			if (element_offset > std::numeric_limits<int64_t>::max() / stride) {
				throw InternalError("static pointer relocation addend is not representable");
			}
			return element_offset * stride;
		};
		// Collect one absolute relocation for every pointer-valued leaf of an
		// aggregate constant. The shared schema walk supplies the leaf site, so a
		// pointer member at a nonzero offset (and a nested one) stores the right
		// address; the addend is the subobject offset inside the target symbol.
		auto collectAggregateRelocations = [&](std::vector<DataRelocation>& relocations, std::vector<char>& init_data,
											   const StructTypeInfo& struct_info, const ConstExpr::EvalResult& eval_result, size_t base_offset) -> void {
			auto record_leaf = [&](size_t site, const StructMember& member, size_t, const ConstExpr::EvalResult& pointer_result) {
				const StringHandle origin = pointer_result.pointer_to_var.isValid() ? pointer_result.pointer_to_var : pointer_result.array_origin_var;
				if (!origin.isValid()) {
					return;
				}
				if (site > init_data.size() || init_data.size() - site < sizeof(void*)) {
					throw InternalError("static aggregate pointer relocation site is outside its object");
				}
				const int64_t addend = globalRelocAddend(member.type_index, member.canonical_type_id, member.pointer_depth, pointer_result.pointer_offset);
				writeRawValueAtOffset(init_data, site, sizeof(void*), static_cast<unsigned long long>(addend));
				relocations.push_back(DataRelocation{static_cast<uint32_t>(site), resolveGlobalRelocTarget(StringTable::getStringView(origin)), addend});
			};
			walkStructEvalResultLeaves(walkStructEvalResultLeaves, struct_info, eval_result, base_offset, 0, true, record_leaf);
		};
		// Collect the pointer leaves of a materialized array constant. The walk
		// mirrors packArrayResultIntoInitData so record elements land on the same
		// stride and element index as their packed bytes.
		auto collectArrayRelocations = [&](std::vector<DataRelocation>& relocations, std::vector<char>& init_data,
										   const ConstExpr::EvalResult& array_result, size_t element_size, size_t total_elements, size_t& element_index) -> void {
			auto visitLevel = [&](auto& recurse, const ConstExpr::EvalResult& current) -> void {
				if (element_size == 0 || element_index >= total_elements) {
					return;
				}
				if (current.is_array) {
					if (!current.array_elements.empty()) {
						for (const auto& child : current.array_elements) {
							if (element_index >= total_elements) {
								break;
							}
							recurse(recurse, child);
						}
					} else {
						element_index += current.array_values.size();
					}
					return;
				}
				if (current.object_type_index.is_valid() && !current.object_member_bindings.empty()) {
					if (const TypeInfo* element_type_info = resolveToConcreteStructTypeInfo(current.object_type_index)) {
						if (const StructTypeInfo* element_struct = element_type_info->getStructInfo()) {
							collectAggregateRelocations(relocations, init_data, *element_struct, current, element_index * element_size);
							element_index++;
							return;
						}
					}
				}
				element_index++;
			};
			visitLevel(visitLevel, array_result);
		};
		auto makeStaticStorageEvalContext = [&]() {
			ConstExpr::EvaluationContext ctx = makeEvalContext(is_static_local ? symbol_table : gSymbolTable);
			if (is_static_local && global_symbol_table_) {
				ctx.global_symbols = global_symbol_table_;
			}
			// A global/namespace-scope initializer is detached from any lexical
			// scope. It resolves unqualified names in its declaration namespace,
			// not in a function body or caller namespace that happens to be active.
			if (!current_namespace_stack_.empty()) {
				ctx.lookup_namespace = buildNamespaceHandleFromStrings(current_namespace_stack_);
			}
			ctx.force_global_lookup = !is_static_local;
			if (node.is_constexpr() || node.is_constinit()) {
				ctx.storage_duration = ConstExpr::StorageDuration::Global;
			} else {
					// C++20 dynamic initialization may evaluate non-constexpr initializers whose
					// bodies are available for non-constexpr static-storage variables.
				ctx.storage_duration = ConstExpr::StorageDuration::Static;
			}
			return ctx;
		};
		// An aggregate clause can name a subobject of a static array. Bare names
		// and function targets use the legacy symbol lookup; a subscripted row
		// needs the canonical stride from the static-storage address resolver.
		auto resolveGlobalElementAddress = [&](const ASTNode& element) -> std::optional<StaticStorageAddress> {
			if (const std::optional<StringHandle> direct = resolveGlobalElementReloc(element); direct.has_value()) {
				return StaticStorageAddress{*direct, 0, false};
			}
			ConstExpr::EvaluationContext ctx = makeStaticStorageEvalContext();
			return resolveStaticStorageAddress(element, ctx);
		};
		auto shouldRejectStaticStorageEvalFailure = [&](ConstExpr::EvalErrorType error_type) {
			return node.is_constinit() ||
				   (node.is_constexpr() && error_type == ConstExpr::EvalErrorType::NotConstantExpression);
		};
		auto staticStorageKeyword = [&]() -> const char* {
			return node.is_constinit() ? "constinit" : "constexpr";
		};
		auto makeStaticStorageEvaluationError = [&](const ConstExpr::EvalResult& eval_result) -> CompileError {
			const std::string message =
				std::string(staticStorageKeyword()) + " variable '" + std::string(decl.identifier_token().value()) +
				"' initializer is not a constant expression: " + eval_result.error_message;
			DiagnosticId diagnostic_id = node.is_constinit()
				? DiagnosticId::ConstinitInitializerNotConstant
				: eval_result.diagnostic_id;
			if (diagnostic_id != DiagnosticId::None) {
				return makeStructuredCompileError(
					context_->diagnostics(),
					diagnostic_id,
					DiagnosticSeverity::Error,
					SourceLocation::fromToken(decl.identifier_token()),
					message,
					{});
			}
			return CompileError(message);
		};

			// Helper to evaluate a constexpr and get the raw value
		auto evalToValue = [&](const ASTNode& expr, TypeCategory target_type) -> unsigned long long {
			auto ctx = makeStaticStorageEvalContext();
			auto eval_result = ConstExpr::Evaluator::evaluate(expr, ctx);

			if (!eval_result.success()) {
				if (shouldRejectStaticStorageEvalFailure(eval_result.error_type)) {
					throw makeStaticStorageEvaluationError(eval_result);
				}
					// For non-constexpr globals or remaining evaluator limitations (Other), warn and zero-initialize.
				FLASH_LOG(Codegen, Warning, "Non-constant initializer in global variable '",
						  decl.identifier_token().value(), "' at line ", decl.identifier_token().line());
				return 0;
			}

			if (target_type == TypeCategory::MemberObjectPointer) {
				return ConstExpr::memberObjectPointerObjectRepresentation(eval_result);
			}
			if (target_type == TypeCategory::Float) {
				float f = static_cast<float>(eval_result.as_double());
				uint32_t f_bits;
				std::memcpy(&f_bits, &f, sizeof(float));
				return f_bits;
			} else if (target_type == TypeCategory::Double || target_type == TypeCategory::LongDouble) {
				double d = eval_result.as_double();
				unsigned long long bits;
				std::memcpy(&bits, &d, sizeof(double));
				return bits;
			} else if (std::holds_alternative<double>(eval_result.value)) {
				return static_cast<unsigned long long>(eval_result.as_int());
			} else if (const auto* ull_val = std::get_if<unsigned long long>(&eval_result.value)) {
				return *ull_val;
			} else if (const auto* ll_val = std::get_if<long long>(&eval_result.value)) {
				return static_cast<unsigned long long>(*ll_val);
			} else if (const auto* b_val = std::get_if<bool>(&eval_result.value)) {
				return *b_val ? 1 : 0ULL;
			}
			return 0;
		};
		// Check if this is an array and get element count (product of all dimensions for multidimensional)
		if (decl.is_array_object() || type_node.is_array()) {
			noteCanonicalShapeImport(
				requireFrontendContext().canonicalTypes(), type_node, CanonicalShapeSite::IrGenerator_Stmt_Decl_ArrayExtent);
			bool used_published_extents = false;
			if (type_node.is_array()) {
				std::vector<size_t> extent_storage;
				const std::span<const size_t> published_extents = copyRequiredArrayExtents(
					requireFrontendContext().canonicalTypes(), type_node, extent_storage);
				bool known_bounds = !published_extents.empty();
				for (size_t extent : published_extents) {
					if (extent == 0) {
						known_bounds = false;
						break;
					}
				}
				if (known_bounds) {
					op.element_count = 1;
					for (size_t dim_size : published_extents) {
						op.element_count *= dim_size;
					}
					used_published_extents = true;
				}
			}
			if (!used_published_extents) {
				const auto& dims = decl.array_dimensions();
				if (!dims.empty()) {
						// Calculate total element count as product of all dimensions
					op.element_count = 1;
					for (const auto& dim_expr : dims) {
						ConstExpr::EvaluationContext ctx = makeEvalContext(gSymbolTable);
						auto eval_result = ConstExpr::Evaluator::evaluate(dim_expr, ctx);
						if (eval_result.success() && eval_result.as_int() > 0) {
							op.element_count *= static_cast<size_t>(eval_result.as_int());
						}
					}
				// Missing canonical shape: outermost array extent when the type is not an array object.
				} else if (type_node.array_size().has_value()) {
					op.element_count = *type_node.array_size();
				}
			}
		}

			// Check if initialized
		size_t element_size = op.size_in_bits.value / 8;
		if (node.initializer()) {
			const ASTNode& init_node = *node.initializer();
			auto initializerIsNullPointerConstant = [&]() {
				if (!init_node.is<ExpressionNode>()) {
					return false;
				}
				const ExpressionNode& expression = init_node.as<ExpressionNode>();
				if (const auto* literal = std::get_if<NumericLiteralNode>(&expression)) {
					if (literal->type() == TypeCategory::Nullptr) {
						return true;
					}
				}
				return isIntegerLiteralZeroNullPointerConstant(init_node);
			};

			if (const LambdaExpressionNode* lambda_ptr = extractLambdaFromInitializer(init_node)) {
				auto closure_type = deduceLambdaClosureType(ast_node, decl.identifier_token());
				if (closure_type.has_value() && lambda_ptr->captures().empty()) {
					collectLambdaForDeferredGeneration(*lambda_ptr);
					op.type_index = closure_type->type_index();
					op.size_in_bits = SizeInBits{closure_type->size_in_bits()};
					element_size = op.size_in_bits.value / 8;
					op.is_initialized = true;
					op.init_data.assign(element_size == 0 ? 1 : element_size, 0);
					ir_.addInstruction(IrInstruction(IrOpcode::GlobalVariableDecl, std::move(op), decl.identifier_token()));
					return;
				}
			}

				// Handle struct/array initialization with InitializerListNode
			if (init_node.is<InitializerListNode>()) {
				const InitializerListNode& init_list = init_node.as<InitializerListNode>();
				const auto& initializers = init_list.initializers();

				op.is_initialized = true;

					// Check if this is struct aggregate initialization (vs. array element initialization)
				if (has_ordered_array_storage) {
					// [dcl.init.aggr]: each clause initializes one outermost element.
					// Removing that array leaves the element type, so a pointer-to-array
					// element stays pointer-sized. A short list value-initializes the rest.
					if (initializers.size() > ordered_array_element_count) {
						throw makeStructuredCompileError(
							context_->diagnostics(),
							DiagnosticId::TooManyInitializers,
							DiagnosticSeverity::Error,
							SourceLocation::fromToken(decl.identifier_token()),
							"Too many initializers for array",
							{});
					}
					const size_t element_bytes = static_cast<size_t>(ordered_array_element_bits / 8);
					op.is_initialized = true;
					op.element_count = ordered_array_element_count;
					fillStaticStorageZeroRepresentation(op.init_data, type_node, ordered_array_element_count * element_bytes);
					std::vector<DataRelocation> element_relocations;
					element_relocations.reserve(initializers.size());
					bool ordered_element_is_member_object_pointer = false;
					if (const TypeId ordered_canonical = sema_.canonicalStructuralTypeId(type_node)) {
						const CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
						TypeId ordered_element = ordered_canonical;
						for (;;) {
							const TypeId unqualified = canonical_types.withoutTopLevelQualifiers(ordered_element);
							const CanonicalTypeNode element_node = canonical_types.node(unqualified);
							if (element_node.kind != CanonicalTypeKind::Array || !element_node.child) {
								break;
							}
							ordered_element = element_node.child;
						}
						ordered_element_is_member_object_pointer = isCanonicalMemberObjectPointerType(canonical_types, ordered_element);
					}
					const TypeCategory ordered_element_value_type =
						ordered_element_is_member_object_pointer ? TypeCategory::MemberObjectPointer : TypeCategory::UnsignedLongLong;
					for (size_t elem_i = 0; elem_i < initializers.size(); ++elem_i) {
						if (const std::optional<StaticStorageAddress> address = resolveGlobalElementAddress(initializers[elem_i]); address.has_value()) {
							writeRawValueAtOffset(op.init_data, elem_i * element_bytes, element_bytes, static_cast<unsigned long long>(address->byte_addend));
							element_relocations.push_back(DataRelocation{static_cast<uint32_t>(elem_i * element_bytes), address->symbol, address->byte_addend});
							continue;
						}
						const unsigned long long value = evalToValue(initializers[elem_i], ordered_element_value_type);
						writeRawValueAtOffset(op.init_data, elem_i * element_bytes, element_bytes, value);
					}
					op.data_relocations = std::move(element_relocations);
				} else if ((is_struct_type(type_node.category())) && !decl.is_array() && !type_node.is_array()) {
					const TypeInfo* type_info = tryGetTypeInfo(type_node.type_index());
					const StructTypeInfo* struct_info_ptr = type_info ? type_info->getStructInfo() : nullptr;
					if (struct_info_ptr) {
						auto constexpr_ctx = makeStaticStorageEvalContext();
						auto object_result = materializeStructInitializerForStaticStorage(
							*struct_info_ptr,
							type_node.type_index(),
							init_list,
							constexpr_ctx);
						if (object_result.success()) {
							fillStaticStorageZeroRepresentation(op.init_data, type_node, toSizeT(struct_info_ptr->sizeInBytes()));
							packStructEvalResultIntoInitData(op.init_data, *struct_info_ptr, object_result, 0);
							collectAggregateRelocations(op.data_relocations, op.init_data, *struct_info_ptr, object_result, 0);
						} else {
							if (shouldRejectStaticStorageEvalFailure(object_result.error_type)) {
								throw makeStaticStorageEvaluationError(object_result);
							}
							fillStaticStorageZeroRepresentation(op.init_data, type_node, toSizeT(struct_info_ptr->sizeInBytes()));
							fillAggregateInitData(op.init_data, *struct_info_ptr, init_list, evalToValue);
						}
					} else {
							// Fallback: array-like behavior
						op.element_count = initializers.size();
						for (const auto& elem_init : initializers) {
							unsigned long long value = evalToValue(elem_init, type_node.type());
							appendValueAsBytes(op.init_data, value, element_size);
						}
					}
				} else {
					// Array initialization: each element is a separate value.
					// An array whose element is a pointer or callable stores one absolute address
					// relocation per element instead of a raw scalar value.
					bool handled_as_pointer_array = false;
					if (type_node.is_array()) {
						// The scalar element shape comes from the canonical array spine, so a
						// two-dimensional array of pointers places its pointer leaves on the
						// element stride instead of treating a row as one element.
						CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
						std::vector<size_t> extent_storage;
						const std::span<const size_t> extents = copyRequiredArrayExtents(canonical_types, type_node, extent_storage);
						if (extents.empty()) {
							throw InternalError("static array initializer has no canonical array extents");
						}
						TypeId element = requireCanonicalShape(canonical_types, type_node);
						size_t scalar_count = 1;
						for (const size_t extent : extents) {
							if (extent == 0) {
								throw InternalError("static array initializer has an unknown canonical extent");
							}
							const std::optional<TypeId> child = canonicalArrayElement(canonical_types, element);
							if (!child.has_value() || !*child) {
								throw InternalError("static array initializer lost a canonical array element");
							}
							element = *child;
							scalar_count *= extent;
						}
						if (scalar_count != op.element_count) {
							throw InternalError("static array initializer element count disagrees with its canonical shape");
						}
						const CanonicalPointerShape element_pointer = canonicalPointerShape(canonical_types, element);
						if (element_pointer.isPointer() || element_pointer.pointee == CanonicalPointeeKind::MemberPointer) {
							op.is_initialized = true;
							fillStaticStorageZeroRepresentation(op.init_data, type_node, op.element_count * element_size);
							const TypeCategory element_value_type = element_pointer.pointee == CanonicalPointeeKind::MemberPointer
								? TypeCategory::MemberObjectPointer
								: TypeCategory::UnsignedLongLong;
							std::vector<DataRelocation> element_relocations;
							StaticArrayInitializerWalker(extents).walk(initializers, [&](const ASTNode& expression, size_t element_index) {
								const size_t offset = element_index * element_size;
								if (const std::optional<StaticStorageAddress> address = resolveGlobalElementAddress(expression); address.has_value()) {
									writeRawValueAtOffset(op.init_data, offset, element_size, static_cast<unsigned long long>(address->byte_addend));
									element_relocations.push_back(DataRelocation{static_cast<uint32_t>(offset), address->symbol, address->byte_addend});
									return;
								}
								writeRawValueAtOffset(op.init_data, offset, element_size, evalToValue(expression, element_value_type));
							});
							op.data_relocations = std::move(element_relocations);
							handled_as_pointer_array = true;
						}
					} else if (type_node.is_function_pointer()) {
						std::vector<DataRelocation> element_relocations;
						element_relocations.reserve(initializers.size());
						bool all_resolved = !initializers.empty();
						for (size_t elem_i = 0; elem_i < initializers.size() && all_resolved; ++elem_i) {
							std::optional<StringHandle> target = resolveGlobalElementReloc(initializers[elem_i]);
							if (!target.has_value()) {
								all_resolved = false;
								break;
							}
							element_relocations.push_back(DataRelocation{static_cast<uint32_t>(elem_i * element_size), *target, 0});
						}
						if (all_resolved) {
							op.is_initialized = true;
							op.init_data.assign(op.element_count * element_size, 0);
							op.data_relocations = std::move(element_relocations);
							handled_as_pointer_array = true;
						}
					}
					bool materialized_as_constexpr_array = handled_as_pointer_array;
					bool known_array_bounds = false;
					if (type_node.is_array()) {
						std::vector<size_t> extent_storage;
						const std::span<const size_t> published_extents = copyRequiredArrayExtents(
							requireFrontendContext().canonicalTypes(), type_node, extent_storage);
						known_array_bounds = !published_extents.empty();
						for (size_t extent : published_extents) {
							if (extent == 0) {
								known_array_bounds = false;
								break;
							}
						}
					}
					if (!handled_as_pointer_array && known_array_bounds) {
						auto constexpr_ctx = makeStaticStorageEvalContext();
						auto array_result = ConstExpr::Evaluator::materialize_array_value_with_spec(
							type_node,
							init_list,
							constexpr_ctx,
							nullptr);
						if (array_result.success()) {
							fillStaticStorageZeroRepresentation(op.init_data, type_node, op.element_count * element_size);
							packArrayResultIntoInitData(op.init_data, array_result, type_node.type(), op.element_count, element_size);
							size_t relocation_element_index = 0;
							collectArrayRelocations(op.data_relocations, op.init_data, array_result, element_size, op.element_count, relocation_element_index);
							materialized_as_constexpr_array = true;
						} else if (shouldRejectStaticStorageEvalFailure(array_result.error_type)) {
							throw makeStaticStorageEvaluationError(array_result);
						}
					}

					if (!materialized_as_constexpr_array) {
							// Check if this is an array of structs (elements may be InitializerListNodes)
						bool handled_as_struct_array = false;
						if ((is_struct_type(type_node.category()))) {
							const TypeInfo* type_info = tryGetTypeInfo(type_node.type_index());
							const StructTypeInfo* elem_struct = type_info ? type_info->getStructInfo() : nullptr;
							if (elem_struct) {
								// For unsized struct arrays (e.g. Point pts[] = {{1,2},{3,4},{5,6}}),
								// neither type_node.array_dimensions() nor decl.array_dimensions() are
								// populated, so op.element_count was never set above.  Infer it from
								// the initializer count — each top-level initializer is one struct element.
								if (op.element_count <= 1 && initializers.size() > 1) {
									op.element_count = initializers.size();
								}
								fillStaticStorageZeroRepresentation(op.init_data, type_node, op.element_count * toSizeT(elem_struct->sizeInBytes()));
								for (size_t elem_i = 0; elem_i < initializers.size(); ++elem_i) {
									const ASTNode& elem_init = initializers[elem_i];
									if (elem_init.is<InitializerListNode>()) {
										auto constexpr_ctx = makeStaticStorageEvalContext();
										auto element_result = materializeStructInitializerForStaticStorage(
											*elem_struct,
											type_node.type_index(),
											elem_init.as<InitializerListNode>(),
											constexpr_ctx);
										if (element_result.success()) {
											packStructEvalResultIntoInitData(op.init_data, *elem_struct, element_result, elem_i * toSizeT(elem_struct->sizeInBytes()));
											collectAggregateRelocations(op.data_relocations, op.init_data, *elem_struct, element_result, elem_i * toSizeT(elem_struct->sizeInBytes()));
										} else {
											if (shouldRejectStaticStorageEvalFailure(element_result.error_type)) {
												throw makeStaticStorageEvaluationError(element_result);
											}
											fillAggregateInitData(
												op.init_data,
												*elem_struct,
												elem_init.as<InitializerListNode>(),
												evalToValue,
												elem_i * toSizeT(elem_struct->sizeInBytes()));
										}
									} else {
										unsigned long long value = evalToValue(elem_init, type_node.type());
										size_t byte_off = elem_i * toSizeT(elem_struct->sizeInBytes());
										size_t write_bytes = (toSizeT(elem_struct->sizeInBytes()) < sizeof(unsigned long long)) ? toSizeT(elem_struct->sizeInBytes()) : sizeof(unsigned long long);
										for (size_t b = 0; b < write_bytes && (byte_off + b) < op.init_data.size(); ++b)
											op.init_data[byte_off + b] = static_cast<char>((value >> (b * 8)) & 0xFF);
									}
								}
								handled_as_struct_array = true;
							}
						}
						if (!handled_as_struct_array) {
							auto flattenAndAppend = [&](const auto& self, std::span<const ASTNode> elems) -> void {
								for (const auto& elem : elems) {
									if (elem.is<InitializerListNode>()) {
										self(self, elem.as<InitializerListNode>().initializers());
									} else {
										unsigned long long value = evalToValue(elem, type_node.type());
										appendValueAsBytes(op.init_data, value, element_size);
									}
								}
							};
							flattenAndAppend(flattenAndAppend, initializers);
						}
					}
				}
			} else if (init_node.is<ExpressionNode>() && std::holds_alternative<ConstructorCallNode>(init_node.as<ExpressionNode>()) && type_node.type_index().is_valid()) {
					// Struct-typed global variable initialized via constructor call (e.g., Ordering(-1))
				const auto& ctor_call = std::get<ConstructorCallNode>(init_node.as<ExpressionNode>());
				const TypeInfo& ti = getTypeInfo(type_node.type_index());
				const StructTypeInfo* si = ti.getStructInfo();
				bool ctor_evaluated = false;
				bool missing_ctor_for_nonaggregate = false;
				if (si) {
						// Try the constexpr evaluator first — handles all member types
						// (int, float, double, nested structs) correctly via packStructEvalResultIntoInitData.
					auto constexpr_ctx = makeStaticStorageEvalContext();
					auto constexpr_result = ConstExpr::Evaluator::evaluate(init_node, constexpr_ctx);
					if (constexpr_result.success() && !constexpr_result.object_member_bindings.empty()) {
						op.is_initialized = true;
						fillStaticStorageZeroRepresentation(op.init_data, type_node, toSizeT(si->sizeInBytes()));
						packStructEvalResultIntoInitData(op.init_data, *si, constexpr_result, 0);
						ctor_evaluated = true;
					}
				}
				if (!ctor_evaluated && si && !ctor_call.arguments().empty()) {
						// Fallback manual path: resolves the constructor and evaluates member initializers.
						// Used when the constexpr evaluator cannot fully evaluate (e.g., non-constexpr constructors
						// with compile-time-known arguments). Uses evalResultMemberToRaw for correct float/double handling.
					const ConstructorDeclarationNode* matching_ctor = ctor_call.resolved_constructor();
					if (matching_ctor) {
						FLASH_LOG_FORMAT(Codegen, Debug, "Using sema-resolved constructor for {}", StringTable::getStringView(si->name));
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
							auto resolution = resolve_constructor_overload(*si, arg_types, false);
							if (resolution.is_ambiguous) {
								throwAmbiguousConstructorCallDiagnostic(*context_);
							}
							matching_ctor = resolution.selected_overload;
						}
					}
					if (!matching_ctor) {
						FLASH_LOG_FORMAT(Codegen, Debug, "Falling back to arity-based constructor resolution for {}", StringTable::getStringView(si->name));
						auto arity_resolution = resolve_constructor_overload_arity(*si, ctor_call.arguments().size(), true);
						matching_ctor = arity_resolution.selected_overload;
					}
					if (!matching_ctor && si->hasUserDeclaredConstructor()) {
						missing_ctor_for_nonaggregate = true;
					}
					if (matching_ctor) {
						ConstExpr::EvaluationContext eval_ctx = makeEvalContext(gSymbolTable);
						std::unordered_map<std::string_view, ConstExpr::EvalResult> param_bindings;
						eval_ctx.local_bindings = &param_bindings;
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
							} else {
								args_ok = false;
								break;
							}
						}
						if (args_ok) {
							op.is_initialized = true;
							fillStaticStorageZeroRepresentation(op.init_data, type_node, toSizeT(si->sizeInBytes()));
							for (const auto& member : si->members) {
								unsigned long long member_val = aggregateMemberLeafRawValue(member, ConstExpr::EvalResult::from_int(0));
								for (const auto& mem_init : matching_ctor->member_initializers()) {
									if (mem_init.member_name == StringTable::getStringView(member.getName())) {
										auto eval_r = ConstExpr::Evaluator::evaluate(mem_init.initializer_expr, eval_ctx);
										if (eval_r.success())
											member_val = aggregateMemberLeafRawValue(member, eval_r);
										break;
									}
								}
								for (size_t bi = 0; bi < member.size && (member.offset + bi) < op.init_data.size(); ++bi) {
									op.init_data[member.offset + bi] = static_cast<char>((member_val >> (bi * 8)) & 0xFF);
								}
							}
							ctor_evaluated = true;
						}
					}
				}
				if (!ctor_evaluated) {
					if (missing_ctor_for_nonaggregate) {
						const std::string message = std::string(StringBuilder()
							.append("No matching constructor for '"sv)
							.append(StringTable::getStringView(si->name))
							.append("' with "sv)
						.append(std::to_string(ctor_call.arguments().size()))
							.append(" argument(s)"sv)
							.commit());
						throw makeStructuredCompileError(
							context_->diagnostics(),
							DiagnosticId::NoMatchingConstructor,
							DiagnosticSeverity::Error,
							SourceLocation::fromToken(decl.identifier_token()),
							message,
							{});
					}
						// Fallback: zero-initialize aggregate/default-construction cases that
						// do not have a missing user-declared constructor diagnostic above.
					op.is_initialized = true;
					fillStaticStorageZeroRepresentation(op.init_data, type_node, si ? toSizeT(si->sizeInBytes()) : element_size);
				}
			} else if (init_node.is<ExpressionNode>()) {
					// Single value initialization
				const ExpressionNode& init_expr = init_node.as<ExpressionNode>();
				bool handled_as_reloc = false;
					// Writes the outer global-init state (op/init_data/reloc_target/handled_as_reloc)
					// for relocatable pointer-style static initializers.
				auto initializeGlobalReloc = [&](std::string_view target_name, std::string_view debug_suffix = {}) {
					FLASH_LOG(Codegen, Debug, "Global pointer '", decl.identifier_token().value(),
							  "' initialized with &", target_name, debug_suffix);
					op.is_initialized = true;
					op.init_data.resize(element_size, 0);
					op.reloc_target = resolveGlobalRelocTarget(target_name);
					handled_as_reloc = true;
				};
				auto initializeGlobalAddressReloc = [&](const StaticStorageAddress& address) {
					if (element_size < sizeof(void*)) {
						throw InternalError("static address relocation slot is narrower than a pointer");
					}
					op.is_initialized = true;
					op.init_data.assign(element_size, 0);
					writeRawValueAtOffset(op.init_data, 0, sizeof(void*), static_cast<unsigned long long>(address.byte_addend));
					op.reloc_target = address.symbol;
					op.reloc_addend = address.byte_addend;
					handled_as_reloc = true;
				};
					// Handle address-of initializer: int* ptr = &x;  The resolver also
					// follows a reference target and adds a member or element offset.
				if (std::holds_alternative<UnaryOperatorNode>(init_expr)) {
					const auto& unary = std::get<UnaryOperatorNode>(init_expr);
					if (unary.op() == "&" && unary.get_operand().is<ExpressionNode>()) {
						auto address_ctx = makeStaticStorageEvalContext();
						const std::optional<StaticStorageAddress> addressed = resolveStaticStorageAddress(init_node, address_ctx);
						if (addressed.has_value()) {
							FLASH_LOG(Codegen, Debug, "Global pointer '", decl.identifier_token().value(), "' initialized with address of ",
									StringTable::getStringView(addressed->symbol));
							initializeGlobalAddressReloc(*addressed);
						} else if (const auto* inner_target_id = std::get_if<IdentifierNode>(&unary.get_operand().as<ExpressionNode>())) {
							// Function and other non-object address targets keep the
							// legacy symbol resolution.
							initializeGlobalReloc(inner_target_id->name());
						}
					}
					if (!handled_as_reloc && unary.op() == "&") {
						sema_.ensureMemberFunctionAddressMaterialized(unary);
						if (const FunctionDeclarationNode* addressed_function = unary.resolved_addressed_function()) {
							const std::optional<MemberFunctionPointerAddressPlan> member_pointer_plan =
								addressed_function->is_member_function()
									? sema_.getMemberFunctionPointerAddressPlan(unary)
									: std::nullopt;
							if (member_pointer_plan.has_value() && !member_pointer_plan->adjustment_resolved) {
								throw InternalError(std::string(StringBuilder()
									.append("Static member-function-pointer initializer for '")
									.append(decl.identifier_token().value())
									.append("' has no published base offset for its target owner")
									.commit()));
							}
							const bool needs_descriptor = member_pointer_plan.has_value() &&
								(member_pointer_plan->this_adjustment != 0 || member_pointer_plan->is_virtual);
							if (needs_descriptor) {
								const StringHandle descriptor = ensureMemberFunctionPointerDescriptor(
									*addressed_function,
									member_pointer_plan->this_adjustment,
									member_pointer_plan->is_virtual,
									member_pointer_plan->vtable_index);
								FLASH_LOG(Codegen, Debug, "Global member-function pointer '", decl.identifier_token().value(),
										  "' initialized with descriptor ", StringTable::getStringView(descriptor));
								op.is_initialized = true;
								op.init_data.assign(element_size, 0);
								// COFF reads the addend from the relocation site; ELF uses the
								// relocation record. Write both so the tag survives either format.
								if (op.init_data.size() >= sizeof(void*)) {
									const unsigned long long tag = kMemberFunctionPointerDescriptorTag;
									for (size_t byte = 0; byte < sizeof(void*); ++byte) {
										op.init_data[byte] = static_cast<char>((tag >> (byte * 8)) & 0xFF);
									}
								}
								op.reloc_target = descriptor;
								op.reloc_addend = static_cast<int64_t>(kMemberFunctionPointerDescriptorTag);
								handled_as_reloc = true;
							} else {
								requestInlineFunctionEmission(*addressed_function);
								const std::string_view mangled = addressed_function->has_mangled_name()
									? addressed_function->mangled_name()
									: generateMangledNameForCall(*addressed_function, StringHandle{}, {});
								initializeGlobalReloc(mangled, " (member function)");
							}
						}
					}
				}
					// A reference object's storage holds the referent's address, so a
					// namespace-scope reference initializer is a relocation, not a
					// value. Resolve the addressed subobject and reuse the byte-addend
					// relocation path; a form with no static storage fails closed
					// instead of storing a stale copy of the referred value.
				if (!handled_as_reloc && type_node.is_reference()) {
					auto failStaticReferenceInitializer = [&](std::string_view reason) -> void {
						const std::string message = std::string(StringBuilder()
							.append("static-storage reference initializer for '"sv)
							.append(decl.identifier_token().value())
							.append("' "sv)
							.append(reason)
							.commit());
						throw makeStructuredCompileError(context_->diagnostics(), DiagnosticId::StaticReferenceInitializerRequiresConstantAddress,
							DiagnosticSeverity::Error, SourceLocation::fromToken(decl.identifier_token()), message, {});
					};
					// A conversion function yields its result at run time, like any
					// other call. Its source expression can still be a prvalue, so check
					// the selected conversion before static address resolution or
					// constant materialization can accept it. A conversion whose result
					// is a reference (for example `int& r = A();`) would otherwise store
					// a zero-valued temporary instead of the referent.
					if (initializerSelectsConversionFunction(sema_, init_node)) {
						failStaticReferenceInitializer("binds a conversion-function result that is only available at run time"sv);
					}
					auto reference_ctx = makeStaticStorageEvalContext();
					const std::optional<StaticStorageAddress> address = resolveStaticStorageAddress(init_node, reference_ctx);
					StringHandle referent_symbol;
					int64_t referent_addend = 0;
					if (address.has_value()) {
						referent_symbol = address->symbol;
						referent_addend = address->byte_addend;
					} else {
						// Binding to a prvalue requires a static temporary object: the
						// reference stores that object's address, not the value copy.
						// A glvalue form with no resolvable storage would store a stale
						// value, so it fails closed instead.
						const ValueCategory value_category = sema_.expressionValueCategory(init_node);
						if (value_category == ValueCategory::LValue || value_category == ValueCategory::XValue) {
							failStaticReferenceInitializer("does not name a statically allocated object"sv);
						}
						const ConstExpr::EvalResult value = ConstExpr::Evaluator::evaluate(init_node, reference_ctx);
						const int referent_size_bits = requireConcreteAliasResolvedCodegenSizeBits(type_node, "reference temporary storage");
						if (!value.success() || value.is_array || !value.object_member_bindings.empty() || !value.callable_bindings.empty() || referent_size_bits <= 0) {
							failStaticReferenceInitializer("requires a temporary that is not a scalar constant"sv);
						}
						const size_t referent_size = static_cast<size_t>(referent_size_bits) / 8;
						StringBuilder temporary_name_builder;
						temporary_name_builder.append(".gref.").append(static_cast<uint64_t>(reference_temporary_counter_++));
						referent_symbol = StringTable::getOrInternStringHandle(temporary_name_builder.commit());
						GlobalVariableDeclOp temporary_op;
						temporary_op.type_index = type_node.type_index();
						temporary_op.binding = GlobalDataBinding::TranslationUnitLocal;
						temporary_op.size_in_bits = SizeInBits{referent_size_bits};
						temporary_op.var_name = referent_symbol;
						temporary_op.element_count = 1;
						temporary_op.is_initialized = true;
						temporary_op.init_data.assign(referent_size, 0);
						writeRawValueAtOffset(temporary_op.init_data, 0, referent_size, evalResultMemberToRaw(value, type_node.type()));
						ir_.addInstruction(IrInstruction(IrOpcode::GlobalVariableDecl, std::move(temporary_op), decl.identifier_token()));
					}
					FLASH_LOG(Codegen, Debug, "Global reference '", decl.identifier_token().value(), "' initialized with address of ",
							StringTable::getStringView(referent_symbol));
					initializeGlobalAddressReloc(StaticStorageAddress{referent_symbol, referent_addend, false});
				}
					// Handle function pointer initializer:
					//   int (*fp)(int, int) = add;          — from function name
					//   int (*fp2)(int, int) = fp;          — from another global function pointer
				if (!handled_as_reloc && type_node.is_function_pointer() && std::holds_alternative<IdentifierNode>(init_expr)) {
					const auto& target_id = std::get<IdentifierNode>(init_expr);
					const std::optional<ASTNode> func_symbol = lookupSymbol(target_id.name());
					StringHandle reloc;
					if (func_symbol.has_value() && func_symbol->is<FunctionDeclarationNode>()) {
							// Direct function name: int (*fp)(int,int) = add;
						const auto& func_decl = func_symbol->as<FunctionDeclarationNode>();
						reloc = StringTable::getOrInternStringHandle(generateMangledNameForCall(func_decl, StringHandle{}, {}));
						FLASH_LOG(Codegen, Debug, "Global function pointer '", decl.identifier_token().value(),
								  "' initialized with function '", target_id.name(), "' -> '", StringTable::getStringView(reloc), "'");
					} else {
							// Possibly another global function pointer variable: int (*fp2)(int,int) = fp1;
						auto it = global_func_ptr_reloc_map_.find(
							StringTable::getOrInternStringHandle(target_id.name()));
						if (it != global_func_ptr_reloc_map_.end()) {
							reloc = it->second;
							FLASH_LOG(Codegen, Debug, "Global function pointer '", decl.identifier_token().value(),
									  "' copy-initialized from '", target_id.name(), "' -> '", StringTable::getStringView(reloc), "'");
						}
					}
					if (reloc.isValid()) {
						op.is_initialized = true;
						op.init_data.resize(element_size, 0);
						op.reloc_target = reloc;
						global_func_ptr_reloc_map_[var_name] = reloc;
						handled_as_reloc = true;
					}
				}
				// Missing canonical shape: pointer presence.
				if (!handled_as_reloc && type_node.is_pointer() && std::holds_alternative<StringLiteralNode>(init_expr)) {
						// Global pointer initialized with a string literal: const char* s = "hello";
						// Emit the string bytes as a .rodata global (same copy-bytes path as any other global),
						// then use its name as reloc_target -- identical to the &var case.
					const auto& str_node = std::get<StringLiteralNode>(init_expr);
					std::string str_bytes = FlashCpp::decodeStringLiteralBytes(str_node.value());
					str_bytes += '\0';  // null terminator
						// Emit a synthetic .rodata global for the string content.
					StringBuilder str_name_builder;
					str_name_builder.append(".gstr.");
					str_name_builder.append(static_cast<uint64_t>(string_literal_counter_++));
					StringHandle str_sym = StringTable::getOrInternStringHandle(str_name_builder.commit());
					GlobalVariableDeclOp str_op;
					str_op.type_index = nativeTypeIndex(TypeCategory::Char);
					str_op.binding = GlobalDataBinding::TranslationUnitLocal;
					str_op.size_in_bits = SizeInBits{8};
					str_op.var_name = str_sym;
					str_op.element_count = str_bytes.size();
					str_op.is_initialized = true;
					str_op.is_rodata = true;
					str_op.init_data.assign(str_bytes.begin(), str_bytes.end());
					ir_.addInstruction(IrInstruction(IrOpcode::GlobalVariableDecl, std::move(str_op), decl.identifier_token()));
						// Pointer variable: zero init_data + reloc_target pointing to the string symbol.
					op.is_initialized = true;
					op.init_data.resize(element_size, 0);
					op.reloc_target = str_sym;
					handled_as_reloc = true;
				}
				if (!handled_as_reloc) {
					op.is_initialized = true;
					auto ctx = makeStaticStorageEvalContext();
					auto eval_result = ConstExpr::Evaluator::evaluate(init_node, ctx);
					// A detached pointer initializer that decays an array or takes a
					// variable's address carries a symbol plus offset. With no offset,
					// emit a relocation instead of writing the pointer payload (which
					// is not a runtime address).
					const StringHandle pointer_origin = eval_result.pointer_to_var.isValid()
						? eval_result.pointer_to_var
						: eval_result.array_origin_var;
					// Missing canonical shape: pointer presence.
					const int pointer_depth = static_cast<int>(type_node.runtime_pointer_depth());
					const bool initializer_is_object_pointer = type_node.is_pointer();
					const bool pointer_has_origin = eval_result.success() && initializer_is_object_pointer && pointer_origin.isValid();
					// A non-constexpr array object has no evaluated origin, but its
					// declaration still names static storage. Canonical array identity
					// decides that this initializer denotes the array object to decay,
					// not a scalar value to store.
					std::optional<StaticStorageAddress> resolved_array_decay;
					if (!pointer_has_origin && initializer_is_object_pointer) {
						std::optional<StaticStorageAddress> candidate = resolveStaticStorageAddress(init_node, ctx);
						if (candidate.has_value() && candidate->is_array_object) {
							resolved_array_decay = std::move(candidate);
						}
					}
					if (pointer_has_origin) {
						const int64_t addend = globalRelocAddend(type_node.type_index(), sema_.canonicalStructuralTypeId(type_node), pointer_depth, eval_result.pointer_offset);
						if (element_size < sizeof(void*)) {
							throw InternalError("static pointer relocation slot is narrower than a pointer");
						}
						initializeGlobalAddressReloc(StaticStorageAddress{resolveGlobalRelocTarget(StringTable::getStringView(pointer_origin)), addend, false});
					} else if (resolved_array_decay.has_value()) {
						initializeGlobalAddressReloc(*resolved_array_decay);
					} else if ((is_struct_type(type_node.category())) && eval_result.success() && type_node.type_index().is_valid()) {
						const TypeInfo* struct_type_info = resolveToConcreteStructTypeInfo(type_node.type_index());
						const StructTypeInfo* struct_info = struct_type_info ? struct_type_info->getStructInfo() : nullptr;
						if (struct_info && !eval_result.object_member_bindings.empty()) {
							fillStaticStorageZeroRepresentation(op.init_data, type_node, toSizeT(struct_info->sizeInBytes()));
							packStructEvalResultIntoInitData(op.init_data, *struct_info, eval_result, 0);
							collectAggregateRelocations(op.data_relocations, op.init_data, *struct_info, eval_result, 0);
						} else if (struct_info && !eval_result.callable_bindings.empty()) {
							ConstExpr::EvalResult synthetic_closure_result = ConstExpr::EvalResult::from_int(0LL);
							synthetic_closure_result.object_type_index = type_node.type_index();
							for (const auto& member : struct_info->members) {
								std::string_view member_name = StringTable::getStringView(member.getName());
								auto capture_it = eval_result.callable_bindings.find(member_name);
								if (capture_it != eval_result.callable_bindings.end()) {
									synthetic_closure_result.object_member_bindings[member_name] = capture_it->second;
								}
							}
							fillStaticStorageZeroRepresentation(op.init_data, type_node, toSizeT(struct_info->sizeInBytes()));
							packStructEvalResultIntoInitData(op.init_data, *struct_info, synthetic_closure_result, 0);
							collectAggregateRelocations(op.data_relocations, op.init_data, *struct_info, synthetic_closure_result, 0);
						} else {
							unsigned long long value = evalResultMemberToRaw(eval_result, type_node.type());
							appendValueAsBytes(op.init_data, value, element_size);
						}
					} else if (eval_result.success()) {
						// A data-member pointer is one 64-bit offset object. Its flat
						// projection names the pointee category, so evaluating the
						// pointee here would store a floating representation of the
						// offset instead of the offset itself.
						unsigned long long value = type_node.is_member_object_pointer_type()
							? evalResultScalarToRaw(eval_result)
							: evalResultMemberToRaw(eval_result, type_node.type());
						if (type_node.is_member_object_pointer_type() && initializerIsNullPointerConstant()) {
							value = kNullMemberObjectPointerRepresentation;
						}
						appendValueAsBytes(op.init_data, value, element_size);
				} else {
						// Evaluation failed: for constexpr variables this is an error;
						// for non-constexpr globals, warn and zero-initialize.
						if (shouldRejectStaticStorageEvalFailure(eval_result.error_type)) {
							throw makeStaticStorageEvaluationError(eval_result);
						}
						FLASH_LOG(Codegen, Warning, "Non-constant initializer in global variable '",
								  decl.identifier_token().value(), "' at line ", decl.identifier_token().line());
						appendValueAsBytes(op.init_data, 0ULL, element_size);
					}
				}
			} else {
				op.is_initialized = false;
			}
		} else {
				// No explicit initializer provided
				// Check if this is a struct with default member initializers
			if (type_node.type_index().is_valid()) {
					// This is a user-defined type (struct/class)
				const TypeInfo& type_info = getTypeInfo(type_node.type_index());
				const StructTypeInfo* struct_info = type_info.getStructInfo();
				std::vector<DataRelocation> vptr_relocations;
				// A default-constructed polymorphic object still needs every vptr
				// initialized even when it has only zero-initializable data members.
				// Materialize it in static storage with one relocation per polymorphic
				// base subobject.
				if (struct_info != nullptr && collectStaticVptrRelocations(*struct_info, vptr_relocations)) {
					op.is_initialized = true;
					fillStaticStorageZeroRepresentation(op.init_data, type_node, toSizeT(struct_info->sizeInBytes()));
					op.data_relocations = std::move(vptr_relocations);
				} else if (struct_info && !struct_info->members.empty()) {
						// Check if any members have default initializers
					bool has_default_inits = false;
					for (const auto& member : struct_info->members) {
						if (member.default_initializer.has_value()) {
							has_default_inits = true;
							break;
						}
					}

					if (has_default_inits) {
							// Build initial data from default member initializers
						op.is_initialized = true;
						fillStaticStorageZeroRepresentation(op.init_data, type_node, toSizeT(struct_info->sizeInBytes()));

						for (const auto& member : struct_info->members) {
							if (member.default_initializer.has_value()) {
									// Evaluate the default initializer
								const CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
								const bool member_is_member_object_pointer = member.canonical_type_id
									? isCanonicalMemberObjectPointerType(canonical_types, member.canonical_type_id)
									: member.memberType() == TypeCategory::MemberObjectPointer;
								const TypeCategory default_value_type = member_is_member_object_pointer
									? TypeCategory::MemberObjectPointer
									: member.memberType();
								unsigned long long value = evalToValue(*member.default_initializer, default_value_type);

								if (member.bitfield_width.has_value()) {
										// Bitfield: use bit-level OR to pack value into the storage unit
									size_t width = *member.bitfield_width;
									size_t bit_offset = member.bitfield_bit_offset;
									unsigned long long mask = (width < 64) ? ((1ULL << width) - 1) : ~0ULL;
									value &= mask;

										// Read existing bytes at this offset, OR in the bitfield value, write back
									unsigned long long existing = 0;
									size_t member_size = member.size;
									for (size_t i = 0; i < member_size && (member.offset + i) < op.init_data.size(); ++i) {
										existing |= (static_cast<unsigned long long>(static_cast<unsigned char>(op.init_data[member.offset + i])) << (i * 8));
									}
									existing |= (value << bit_offset);
									for (size_t i = 0; i < member_size && (member.offset + i) < op.init_data.size(); ++i) {
										op.init_data[member.offset + i] = static_cast<char>((existing >> (i * 8)) & 0xFF);
									}
								} else {
										// Regular member: write the value at the member's offset
									size_t member_size = member.size;
									for (size_t i = 0; i < member_size && (member.offset + i) < op.init_data.size(); ++i) {
										op.init_data[member.offset + i] = static_cast<char>((value >> (i * 8)) & 0xFF);
									}
								}
							}
						}
					} else {
						op.is_initialized = false;
					}
				} else {
					op.is_initialized = false;
				}
			} else {
				op.is_initialized = false;
			}
		}

		// A namespace-scope or static-storage data-member pointer with no
		// initializer is still null, which the target ABI represents with the
		// sentinel rather than an all-zero member offset.
		if (type_node.is_member_object_pointer_type() && !op.is_initialized && element_size > 0) {
			op.is_initialized = true;
			op.init_data.assign(element_size, 0);
			writeRawValueAtOffset(op.init_data, 0, element_size, kNullMemberObjectPointerRepresentation);
		}
		// C++20 [basic.link]: An extern declaration without an initializer is a
		// declaration, not a definition — it must not allocate storage.
		// __declspec(dllimport) always refers to an external symbol provided by a
		// DLL at runtime — it must never allocate local storage, regardless of
		// initializer presence (initializers on dllimport are semantically invalid).
		const bool is_extern_only_declaration = node.linkage() == Linkage::DllImport ||
			(node.storage_class() == StorageClass::Extern && !node.initializer());
		// A default-initialized static object is zero-initialized before any
		// dynamic initialization. If its layout contains data-member-pointer
		// subobjects, the all-zero .bss image is not that zero value: emit the
		// sentinel-bearing object representation instead.
		if (!op.is_initialized && !is_extern_only_declaration && op.element_count > 0) {
			const size_t total_bytes = (op.size_in_bits.value / 8) * op.element_count;
			const TypeId canonical_type_id = sema_.canonicalStructuralTypeId(type_node);
			if (staticStorageTypeHasMemberPointerLeaf(type_node.type_index(), canonical_type_id, total_bytes)) {
				fillStaticStorageZeroRepresentation(op.init_data, type_node.type_index(), canonical_type_id, total_bytes);
				op.is_initialized = true;
			}
		}
			// constexpr variables are compile-time constants and should go to .rodata (read-only data section).
			// constinit variables may be modified at runtime, so they stay in .data.
		if (node.is_constexpr() && op.is_initialized) {
			op.is_rodata = true;
		}
		op.selection = node.is_selectany() ? GlobalDataSelection::SelectAny : GlobalDataSelection::None;
			// A declaration with an __asm__ rename and no initializer is purely an
			// alias — it redirects references through the name mapping recorded above but
			// must not emit a second GlobalVariableDeclOp that would clash with the real
			// definition.  This covers both `extern int x __asm__("y");` (StorageClass::Extern)
			// and `extern "C" int x __asm__("y");` (Linkage::C with StorageClass::None).
		bool is_asm_alias_only = decl.has_mangled_name() &&
								 !node.initializer();
		if (is_extern_only_declaration) {
			op.is_extern_only = true;
		}
		if (!is_asm_alias_only) {
			ir_.addInstruction(IrInstruction(IrOpcode::GlobalVariableDecl, std::move(op), decl.identifier_token()));
		}
			// (The parser already added it to the symbol table)
		if (is_static_local) {
			record_static_local();
		}

		return;
	}

	// Globals and static locals have their own storage; only function locals
	// claim a numeric identity. This happens before the initializer is generated
	// so a self-reference in the initializer resolves to this declaration rather
	// than an outer one, per C++ [basic.scope.pdecl].
	local_var_id = localVarIdFor(ast_node, declared_spelling);
	if (!local_var_id) {
		local_var_id = declareLocalVarId(ast_node, declared_spelling);
	}
	if (isPendingNRVOCandidate(decl)) {
		nrvo_candidate_declarations_ = local_var_id;
		pending_nrvo_candidate_.reset();
	}
	is_nrvo_candidate = current_function_has_hidden_return_param_ && nrvo_candidate_declarations_.has_value() && local_var_id == *nrvo_candidate_declarations_;
	destructor_skip = is_nrvo_candidate ? DestructorSkip::OnSuccessfulReturn : DestructorSkip::None;

	auto startConstructionTracking = [&]() {
		if (track_construction) {
			return;
		}
		track_construction = true;
		LocalConstructionOp construction_op;
		construction_op.local_id = local_var_id;
		ir_.addInstruction(IrInstruction(IrOpcode::InitLocalConstruction, std::move(construction_op), decl.identifier_token()));
	};
	auto emitMarkConstructed = [&](const Token& token) {
		if (!track_construction) {
			return;
		}
		LocalConstructionOp constructed_op;
		constructed_op.local_id = local_var_id;
		ir_.addInstruction(IrInstruction(IrOpcode::MarkConstructed, std::move(constructed_op), token));
	};
	auto beginCallInitialization = [&](const ASTNode& init_node) -> std::optional<ResultDestination> {
		if (!init_node.is<ExpressionNode>() ||
			!std::holds_alternative<CallExprNode>(init_node.as<ExpressionNode>()) ||
			type_node.category() != TypeCategory::Struct || runtime_pointer_depth > 0 ||
			type_node.is_reference() || type_node.is_rvalue_reference()) {
			return std::nullopt;
		}
		const TypeInfo* type_info = tryGetTypeInfo(type_node.type_index());
		const StructTypeInfo* struct_info = type_info != nullptr ? type_info->getStructInfo() : nullptr;
		if (struct_info != nullptr && needsDestructorCleanup(*struct_info)) {
			startConstructionTracking();
		}
		return ResultDestination{
			ResultDestination::Kind::LocalObject,
			local_var_id,
			canonicalResultTypeId(type_node)};
	};
	auto noteDirectDestinationResult = [&](const ExprResult& result) {
		const auto* direct_local = std::get_if<LocalVarId>(&result.value);
		initialized_directly_in_destination = direct_local != nullptr && *direct_local == local_var_id;
	};

	if (node.initializer().has_value() &&
		node.initializer()->is<ExpressionNode>() &&
		std::holds_alternative<ConstructorCallNode>(node.initializer()->as<ExpressionNode>()) &&
		type_node.category() == TypeCategory::Struct && runtime_pointer_depth == 0 &&
		!type_node.is_reference() && !type_node.is_rvalue_reference()) {
		const TypeInfo* type_info = tryGetTypeInfo(type_node.type_index());
		if (type_info != nullptr && type_info->getStructInfo() != nullptr && needsDestructorCleanup(*type_info->getStructInfo())) {
			startConstructionTracking();
		}
	}

		// C++20 [basic.scope.pdecl]: register the variable in the local symbol table
		// before evaluating its initializer, so that sizeof(x) in "int x = sizeof(x)"
		// can look up x's type even when x is the variable being declared.
	bool symbol_registered = false;
	auto ensure_symbol_registered = [&]() {
		if (symbol_registered) {
			return;
		}
		if (!symbol_table.insert(decl.identifier_token().value(), ast_node)) {
			throw InternalError("Expected identifier to be unique");
		}
		symbol_registered = true;
	};
	ensure_symbol_registered();

		// Handle constexpr variables with function call initializers
		// For constexpr, we try to evaluate at compile-time
	if (node.is_constexpr() && node.initializer().has_value()) {
		const ASTNode& init_node = *node.initializer();

			// Check if initializer is a function call (including callable object invocation)
			// Lambda calls come through as member-style CallExprNode operator() calls
		bool is_function_call = false;
		if (init_node.is<ExpressionNode>()) {
			const ExpressionNode& expr = init_node.as<ExpressionNode>();
			is_function_call = CallInfo::tryFrom(expr).has_value();
		}

		if (is_function_call) {
				// Try to evaluate the function call at compile time
			ConstExpr::EvaluationContext ctx = makeEvalContext(symbol_table);
			if (global_symbol_table_) {
				ctx.global_symbols = global_symbol_table_;
			}
			auto eval_result = ConstExpr::Evaluator::evaluate(init_node, ctx);

			if (eval_result.success()) {
				ensure_symbol_registered();

					// Generate variable declaration with compile-time value
				VariableDeclOp decl_op;
				decl_op.type_index = type_node.type_index();
				decl_op.size_in_bits = SizeInBits{runtime_pointer_depth > 0 ? 64 : static_cast<int>(type_node.size_in_bits())};
				decl_op.var_name = declared_spelling;
				decl_op.local_id = local_var_id;
				decl_op.declared_name = decl.identifier_token().handle();
				decl_op.custom_alignment = static_cast<unsigned long long>(decl.custom_alignment());
				decl_op.ref_qualifier = ((type_node.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((type_node.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
				if (decl_op.is_reference()) {
					const int referenced_size_bits = runtime_pointer_depth > 0 || type_node.has_function_signature()
						? POINTER_SIZE_BITS
						: requireConcreteAliasResolvedTypeSizeBits(type_node, "local reference storage");
					decl_op.referenced_value_size_in_bits = SizeInBits{referenced_size_bits};
				}
				decl_op.pointer_depth = PointerDepth{static_cast<int>(runtime_pointer_depth)};
				decl_op.is_array = false;

					// Set the compile-time evaluated initializer
				if (const auto* b_val = std::get_if<bool>(&eval_result.value)) {
					decl_op.initializer = makeTypedValue(type_node.type(), decl_op.size_in_bits, static_cast<unsigned long long>(*b_val ? 1 : 0));
				} else if (const auto* ll_val = std::get_if<long long>(&eval_result.value)) {
					decl_op.initializer = makeTypedValue(type_node.type(), decl_op.size_in_bits, static_cast<unsigned long long>(*ll_val));
				} else if (const auto* ull_val = std::get_if<unsigned long long>(&eval_result.value)) {
					decl_op.initializer = makeTypedValue(type_node.type(), decl_op.size_in_bits, *ull_val);
				} else if (std::holds_alternative<double>(eval_result.value)) {
					double d = std::get<double>(eval_result.value);
					if (type_node.category() == TypeCategory::Float) {
						float f = static_cast<float>(d);
						uint32_t bits;
						std::memcpy(&bits, &f, sizeof(float));
						decl_op.initializer = makeTypedValue(TypeCategory::Float, SizeInBits{32}, static_cast<unsigned long long>(bits));
					} else {
						unsigned long long bits;
						std::memcpy(&bits, &d, sizeof(double));
						decl_op.initializer = makeTypedValue(TypeCategory::Double, SizeInBits{64}, bits);
					}
				}

				ir_.addInstruction(IrInstruction(IrOpcode::VariableDecl, std::move(decl_op), node.declaration().identifier_token()));
				return;	// Done - constexpr variable initialized at compile time
			}
				// If evaluation failed, fall through to runtime evaluation
				// This is allowed - the variable just won't be usable in other constexpr contexts
		}
	}

		// Handle local variable
		// Create variable declaration operands
		// Format: [type, size_in_bits, var_name, custom_alignment, is_ref, is_rvalue_ref, is_array, ...]
	std::vector<IrOperand> operands;
	std::optional<TypedValue> initializer_typed_value;
	std::optional<ExprResult> cached_copy_init_expr_result;
	auto appendExprResultToOperands = [&](const ExprResult& result) {
		ExprResult appended_result =
			materializeAddressResultForValueContext(
				result,
				type_node.type_index(),
				type_node.type(),
				type_node.sizeBits(),
				PointerDepth{static_cast<int>(runtime_pointer_depth)},
				type_node.reference_qualifier(),
				decl.identifier_token());
		initializer_typed_value = toTypedValue(appended_result);
		operands.reserve(operands.size() + 4);
		operands.emplace_back(appended_result.typeEnum());
		operands.emplace_back(appended_result.size_in_bits.value);
		operands.emplace_back(appended_result.value);
		operands.emplace_back(static_cast<int>(appended_result.storage));
	};
	auto visitVariableInitializer = [&](const ExpressionNode& initializer) {
		const bool binds_reference = type_node.is_reference() || type_node.is_rvalue_reference();
		// A reference to an array binds the array object itself. A pointer-valued
		// initializer (for example a pointer-to-array member) supplies that
		// object's address as its value; an lvalue-address evaluation would
		// instead yield the address of the pointer object.
		bool reference_binds_pointer_value = false;
		if (binds_reference && type_node.is_reference_to_array()) {
			const TypeId initializer_identity = sema_.getExpressionStructuralTypeId(ASTNode(&initializer));
			if (initializer_identity) {
				CanonicalTypeTable& canonical_types = requireFrontendContext().canonicalTypes();
				const TypeId unqualified = canonical_types.withoutTopLevelQualifiers(canonicalTypeWithoutReference(canonical_types, initializer_identity));
				reference_binds_pointer_value = canonical_types.node(unqualified).kind == CanonicalTypeKind::Pointer;
			}
		}
		ExprResult result = visitExpressionNode(initializer, (binds_reference && !reference_binds_pointer_value) ? ExpressionContext::LValueAddress
			: ExpressionContext::Load);
		if (reference_binds_pointer_value) {
			TempVar address_temp = var_counter.next();
			AssignmentOp copy_pointer;
			copy_pointer.result = address_temp;
			copy_pointer.lhs = makeTypedValue(TypeCategory::UnsignedLongLong, SizeInBits{POINTER_SIZE_BITS}, address_temp);
			copy_pointer.rhs = makeTypedValue(result.category(), SizeInBits{POINTER_SIZE_BITS}, toIrValue(result.value));
			copy_pointer.dereference_rhs_references = false;
			ir_.addInstruction(IrInstruction(IrOpcode::Assignment, std::move(copy_pointer), decl.identifier_token()));
			result = makeExprResult(result.type_index, SizeInBits{POINTER_SIZE_BITS}, IrOperand{address_temp}, PointerDepth{1}, ValueStorage::ContainsAddress);
		}
		if (type_node.is_member_object_pointer_type() && isNullPointerConstantExpr(result, ASTNode(&initializer))) {
			result = generateTypeConversion(result, TypeCategory::Nullptr, TypeCategory::MemberObjectPointer, decl.identifier_token());
		}
		// A string literal is an array lvalue even though its lowered result does
		// not carry lvalue metadata, so a reference bound to one must still bind
		// the literal's address rather than the temporary's frame slot.
		const bool initializer_is_lvalue = sema_.expressionValueCategory(ASTNode(&initializer)) == ValueCategory::LValue;
		if (binds_reference &&
			(initializer_is_lvalue || std::holds_alternative<StringLiteralNode>(initializer)) &&
			!exprResultAlreadyHoldsRuntimeAddress(result)) {
			result = materializeAddressResult(
				initializer,
				std::move(result),
				decl.identifier_token());
		}
		return result;
	};
	auto getExactClassConversion = [&](const ASTNode& initializer, const TypeSpecifierNode& target_type) -> const ImplicitCastInfo* {
		if (!initializer.is<ExpressionNode>() || target_type.category() != TypeCategory::Struct || target_type.runtime_pointer_depth() != 0) {
			return nullptr;
		}
		const auto slot = sema_.getSlot(&initializer.as<ExpressionNode>());
		if (!slot.has_value() || !slot->has_cast()) {
			return nullptr;
		}
		const ImplicitCastInfo& cast_info = sema_.castInfoTable()[slot->cast_info_index.value - 1];
		if (cast_info.cast_kind != StandardConversionKind::UserDefined || cast_info.selected_conversion_function == nullptr ||
			cast_info.trailing_standard_conversion != StandardConversionKind::None) {
			return nullptr;
		}
		const CanonicalTypeId target_type_id = sema_.canonicalizeTypeForImplicitConversion(target_type);
		if (cast_info.target_type_id != target_type_id) {
			return nullptr;
		}
		const TypeSpecifierNode& return_type = cast_info.selected_conversion_function->decl_node().type_specifier_node();
		if (return_type.category() != TypeCategory::Struct || return_type.runtime_pointer_depth() != 0 ||
			return_type.is_reference() || return_type.is_rvalue_reference() ||
			sema_.canonicalizeTypeForImplicitConversion(return_type) != target_type_id) {
			return nullptr;
		}
		return &cast_info;
	};
	operands.emplace_back(type_node.type());
	// For pointers, allocate 64 bits (pointer size on x64), not the pointed-to type size.
	// An array object whose flat projection carries non-empty pointer levels has a
	// pointer/callable element even though the entity's outermost wrapper is the array.
	const bool has_pointer_element = type_node.is_array() && type_node.hasPointerElement();
	int size_in_bits = has_ordered_array_storage
		? ordered_array_element_bits
		: ((runtime_pointer_depth > 0 || has_pointer_element) ? 64 : static_cast<int>(type_node.size_in_bits()));
	const bool owns_inline_array_storage =
		decl.owns_inline_array_storage() || has_ordered_array_storage;
	if (!has_ordered_array_storage && !has_pointer_element && !type_node.is_reference() && runtime_pointer_depth == 0) {
		size_in_bits = requireConcreteAliasResolvedCodegenSizeBits(type_node, "local variable storage");
	}
	operands.emplace_back(size_in_bits);
	operands.emplace_back(local_var_id);
	operands.emplace_back(static_cast<unsigned long long>(decl.custom_alignment()));
	operands.emplace_back(type_node.is_reference());
	operands.emplace_back(type_node.is_rvalue_reference());
	operands.emplace_back(owns_inline_array_storage);	// Add is_array flag

	// For arrays, calculate total element count (product of all dimensions for multidimensional arrays)
	size_t array_count = has_ordered_array_storage ? ordered_array_element_count : 0;
	if (owns_inline_array_storage && !has_ordered_array_storage) {
		bool used_published_extents = false;
		if (type_node.is_array()) {
			std::vector<size_t> extent_storage;
			const std::span<const size_t> published_extents = copyRequiredArrayExtents(
				requireFrontendContext().canonicalTypes(), type_node, extent_storage);
			bool known_bounds = !published_extents.empty();
			for (size_t extent : published_extents) {
				if (extent == 0) {
					known_bounds = false;
					break;
				}
			}
			if (known_bounds) {
				array_count = 1;
				for (size_t dim_size : published_extents) {
					array_count *= dim_size;
				}
				used_published_extents = true;
			}
		}
		if (!used_published_extents) {
			const auto& dims = decl.array_dimensions();
			if (!dims.empty()) {
				// Calculate total element count as product of all dimensions
				array_count = 1;
				for (const auto& dim_expr : dims) {
					ConstExpr::EvaluationContext ctx = makeEvalContext(symbol_table);
					auto eval_result = ConstExpr::Evaluator::evaluate(dim_expr, ctx);

					if (eval_result.success()) {
						long long dim_size = eval_result.as_int();
						if (dim_size > 0) {
							array_count *= static_cast<size_t>(dim_size);
						} else {
							array_count = 0;
							break;
						}
					} else {
						array_count = 0;
						break;
					}
				}
			}
		}
	}

	if (array_count > 0) {
		// Add element type, size, and count as operands
		operands.emplace_back(type_node.type());	 // element type
		operands.emplace_back(size_in_bits);		 // element size
		operands.emplace_back(static_cast<unsigned long long>(array_count));
	} else if (decl.is_unsized_array() && node.initializer().has_value()) {
		// Unsized array - get size from initializer list
		const ASTNode& init_node = *node.initializer();
		if (init_node.is<InitializerListNode>()) {
			const InitializerListNode& init_list = init_node.as<InitializerListNode>();
			array_count = init_list.initializers().size();
			// Add the inferred size as an operand
			operands.emplace_back(type_node.type());	 // element type
			operands.emplace_back(size_in_bits);		 // element size
			operands.emplace_back(static_cast<unsigned long long>(array_count));
		}
	}

	// Add initializer if present (for non-arrays)
	if (node.initializer() && !owns_inline_array_storage) {
		const ASTNode& init_node = *node.initializer();

				// Check if this is a brace initializer (InitializerListNode)
		if (init_node.is<InitializerListNode>()) {
			const InitializerListNode& init_list = init_node.as<InitializerListNode>();

				// For scalar types with direct initialization like int v(10),
				// the InitializerListNode will have a single element. Handle this case.
			if (type_node.category() != TypeCategory::Struct && init_list.initializers().size() == 1) {
					// Direct initialization of scalar type: int v(10) or int v{10}
					// Extract the single initializer and treat it as a regular expression initializer
				const ASTNode& single_init = init_list.initializers()[0];

					// Visit the initializer expression to get its IR
				ExprResult init_operands = visitVariableInitializer(single_init.as<ExpressionNode>());

					// A class object direct-initializing a scalar invokes a conversion
					// operator ([dcl.init]); sema recorded the selection on the single
					// argument, so consume it rather than re-running lookup.
				bool conversion_applied = false;
				if (single_init.is<ExpressionNode>()) {
					const auto slot = sema_.getSlot(&single_init.as<ExpressionNode>());
					if (slot.has_value() && slot->has_cast()) {
						const ImplicitCastInfo& cast_info = sema_.castInfoTable()[slot->cast_info_index.value - 1];
						if (cast_info.cast_kind == StandardConversionKind::UserDefined &&
							cast_info.selected_conversion_function != nullptr) {
							const TypeIndex source_type_index = sema_.typeContext().get(cast_info.source_type_id).type_index;
							const TypeInfo* source_type_info = source_type_index.is_valid() ? tryGetTypeInfo(source_type_index) : nullptr;
							if (source_type_info != nullptr) {
								std::optional<ExprResult> converted = emitSemaSelectedConversionOperatorCall(
									init_operands, *source_type_info, cast_info, sema_.typeContext().get(cast_info.target_type_id).category(), decl.identifier_token(),
									(type_node.is_reference() || type_node.is_rvalue_reference()) ? ExpressionContext::LValueAddress : ExpressionContext::Load);
								if (converted.has_value()) {
									init_operands = *converted;
									conversion_applied = true;
								}
							}
						}
					}
				}
				// Fail closed: a class argument direct-initializing a scalar must be
				// lowered through the sema-selected conversion operator; storing the
				// object representation would silently miscompile.
				if (!conversion_applied && init_operands.category() == TypeCategory::Struct) {
					throw InternalError("sema must annotate a struct-to-scalar direct-initialization conversion");
				}

					// Append the initializer operands
				appendExprResultToOperands(init_operands);

				ensure_symbol_registered();

					// Generate VariableDecl with initializer
				VariableDeclOp decl_op;
				decl_op.type_index = type_node.type_index();
				decl_op.size_in_bits = SizeInBits{runtime_pointer_depth > 0 ? 64 : static_cast<int>(type_node.size_in_bits())};
				decl_op.var_name = declared_spelling;
				decl_op.local_id = local_var_id;
				decl_op.declared_name = decl.identifier_token().handle();
				decl_op.custom_alignment = static_cast<unsigned long long>(decl.custom_alignment());
				decl_op.ref_qualifier = ((type_node.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((type_node.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
				if (decl_op.is_reference()) {
					const int referenced_size_bits = runtime_pointer_depth > 0 || type_node.has_function_signature()
						? POINTER_SIZE_BITS
						: requireConcreteAliasResolvedTypeSizeBits(type_node, "local reference storage");
					decl_op.referenced_value_size_in_bits = SizeInBits{referenced_size_bits};
				}
				decl_op.pointer_depth = PointerDepth{static_cast<int>(runtime_pointer_depth)};
				decl_op.is_array = decl.owns_inline_array_storage();
				if (initializer_typed_value.has_value()) {
					decl_op.initializer = std::move(initializer_typed_value);
				}
				ir_.addInstruction(IrInstruction(IrOpcode::VariableDecl, std::move(decl_op), node.declaration().identifier_token()));
				return;	// Done with scalar direct initialization
			} else {
					// Handle brace initialization for structs or multi-element initializers

				ensure_symbol_registered();

					// Add the variable declaration without initializer
				VariableDeclOp decl_op;
				decl_op.type_index = type_node.type_index();
				decl_op.size_in_bits = SizeInBits{runtime_pointer_depth > 0 ? 64 : static_cast<int>(type_node.size_in_bits())};
				decl_op.var_name = declared_spelling;
				decl_op.local_id = local_var_id;
				decl_op.is_nrvo_candidate = is_nrvo_candidate;
				decl_op.declared_name = decl.identifier_token().handle();
				decl_op.custom_alignment = static_cast<unsigned long long>(decl.custom_alignment());
				decl_op.ref_qualifier = ((type_node.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((type_node.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
				if (decl_op.is_reference()) {
					const int referenced_size_bits = runtime_pointer_depth > 0 || type_node.has_function_signature()
						? POINTER_SIZE_BITS
						: requireConcreteAliasResolvedTypeSizeBits(type_node, "local reference storage");
					decl_op.referenced_value_size_in_bits = SizeInBits{referenced_size_bits};
				}
				decl_op.pointer_depth = PointerDepth{static_cast<int>(runtime_pointer_depth)};
				decl_op.is_array = decl.owns_inline_array_storage();
				if (type_node.is_member_object_pointer_type() && init_list.initializers().empty()) {
					decl_op.initializer = makeTypedValue(TypeCategory::MemberObjectPointer, SizeInBits{64}, kNullMemberObjectPointerRepresentation);
				}
				ir_.addInstruction(IrInstruction(IrOpcode::VariableDecl, std::move(decl_op), node.declaration().identifier_token()));

					// Check if this struct has a constructor
				if (type_node.category() == TypeCategory::Struct) {
					TypeIndex type_index = type_node.type_index();
					if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
						if (type_info->getStructInfo()) {
							const StructTypeInfo& struct_info = *type_info->getStructInfo();

								// Check if this is an abstract class (only for non-pointer types)
							// Missing canonical shape: pointer levels.
							if (struct_info.is_abstract && type_node.pointer_levels().empty()) {
								throw makeStructuredCompileError(
									context_->diagnostics(),
									DiagnosticId::AbstractClassInstantiation,
									DiagnosticSeverity::Error,
									SourceLocation::fromToken(type_node.token()),
									std::string("Cannot instantiate abstract class '") + std::string(StringTable::getStringView(type_info->name())) + "'",
									{});
							}

							if (needsDestructorCleanup(struct_info)) {
								startConstructionTracking();
							}

							const auto& initializers = init_list.initializers();
							bool uses_shared_aggregate_path = !struct_info.base_classes.empty();
							if (!uses_shared_aggregate_path) {
								for (const StructMember& member : struct_info.members) {
									if (const StructTypeInfo* member_struct_info = tryGetStructTypeInfo(member.type_index);
										member_struct_info != nullptr && member_struct_info->isAggregate() && !member.is_array &&
											member.pointer_depth == 0 && !member.is_reference()) {
										uses_shared_aggregate_path = true;
										break;
									}
								}
							}
							if (!init_list.is_paren_init() && struct_info.isAggregate() && uses_shared_aggregate_path) {
								const bool copies_same_type = initializers.size() == 1 && initializers.front().is<ExpressionNode>() &&
									getSameTypeConstructorPreference(initializers.front(), type_node).has_value();
								if (!copies_same_type) {
									generateNestedMemberStores(struct_info, init_list, std::variant<StringHandle, TempVar, LocalVarId>{local_var_id}, 0,
										decl.identifier_token());
									register_destructor_if_needed(type_info);
									emitMarkConstructed(decl.identifier_token());
									return;
								}
							}
							if (init_list.is_paren_init() && !init_list.resolved_constructor() && initializers.size() == 1 && initializers[0].is<ExpressionNode>()) {
								if (const ImplicitCastInfo* cast_info = getExactClassConversion(initializers[0], type_node)) {
									ExprResult source = visitVariableInitializer(initializers[0].as<ExpressionNode>());
									const TypeIndex source_type_index = sema_.typeContext().get(cast_info->source_type_id).type_index;
									const TypeInfo* source_type_info = source_type_index.is_valid() ? tryGetTypeInfo(source_type_index) : nullptr;
									if (source_type_info == nullptr) {
										throw InternalError("Sema-selected class conversion has no source TypeInfo");
									}
									if (!emitSemaSelectedConversionOperatorCall(source, *source_type_info, *cast_info, type_node.category(),
										decl.identifier_token(), local_var_id)) {
										throw InternalError("Sema-selected class conversion could not be emitted");
									}
									register_destructor_if_needed(type_info);
									emitMarkConstructed(decl.identifier_token());
									return;
								}
							}
							const bool default_constructor_is_deleted =
								struct_info.isDefaultConstructorDeleted() ||
								(struct_info.implicit_default_constructor.is_finalized &&
								 struct_info.implicit_default_constructor.is_deleted);
							bool aggregate_empty_init_can_use_direct_member_stores = !struct_info.is_union;
							for (const StructMember& member : struct_info.members) {
								if (member.is_reference() || member.is_array ||
									member.anonymous_union_group_index.has_value() ||
									(member.type_index.category() == TypeCategory::Struct &&
									 member.pointer_depth == 0)) {
									aggregate_empty_init_can_use_direct_member_stores = false;
									break;
								}
							}
							for (const BaseClassSpecifier& base_class : struct_info.base_classes) {
								const TypeInfo* base_type_info = tryGetTypeInfo(base_class.type_index);
								const StructTypeInfo* base_struct_info =
									base_type_info ? base_type_info->getStructInfo() : nullptr;
								if (!base_struct_info || base_struct_info->is_union ||
									!base_struct_info->members.empty() ||
									!base_struct_info->base_classes.empty() ||
									base_struct_info->has_vtable ||
									base_struct_info->hasDefaultMemberInitializers() ||
									base_struct_info->hasUserDeclaredConstructor() ||
									base_struct_info->isDefaultConstructorDeleted()) {
									aggregate_empty_init_can_use_direct_member_stores = false;
									break;
								}
							}
							const bool empty_aggregate_initialization =
								initializers.empty() && default_constructor_is_deleted &&
								struct_info.isAggregate() && aggregate_empty_init_can_use_direct_member_stores;
							if (initializers.empty() && default_constructor_is_deleted &&
								!empty_aggregate_initialization) {
								std::string_view error_msg = StringBuilder()
									.append("Cannot default-initialize struct ")
									.append(StringTable::getStringView(struct_info.name))
									.append(" - default constructor is deleted")
									.commit();
								throw makeStructuredCompileError(
									context_->diagnostics(),
									DiagnosticId::DeletedDefaultConstructorCall,
									DiagnosticSeverity::Error,
									SourceLocation::fromToken(decl.identifier_token()),
									error_msg,
									{});
							}

								// Check if this is a designated initializer list or aggregate initialization
								// Designated initializers always use direct member initialization
							bool use_direct_member_init =
								init_list.has_any_designated() || empty_aggregate_initialization;

								// Check if there's a constructor that matches the number of initializers
								// For aggregate initialization Point{1, 2}, we need a constructor with 2 parameters
								// If no matching constructor exists, use direct member initialization
								// Also consider constructors with default arguments
							bool has_matching_constructor = false;
							const ConstructorDeclarationNode* matching_ctor = nullptr;
							size_t num_initializers = initializers.size();
							bool missing_sema_resolved_ctor = false;

								// Sema may provide a non-AST implicit default constructor.
							if (!use_direct_member_init && num_initializers == 0 &&
								struct_info.implicit_default_constructor.requires_synthetic_ir &&
								!struct_info.implicit_default_constructor.is_deleted) {
								has_matching_constructor = true;
								matching_ctor = nullptr;
							}

							if (!has_matching_constructor && !use_direct_member_init && struct_info.hasAnyConstructor()) {
								// FIRST: Try to find copy constructor if we have exactly one initializer of the same struct type
								// This ensures copy constructors are preferred over converting constructors
								if (num_initializers == 1) {
									const ASTNode& init_expr = initializers[0];
									if (init_expr.is<ExpressionNode>()) {
										bool init_is_same_struct_type = false;
										bool prefer_move_ctor = false;
										if (auto same_type_ctor_preference = getSameTypeConstructorPreference(init_expr, type_node); same_type_ctor_preference.has_value()) {
											init_is_same_struct_type = true;
											prefer_move_ctor = *same_type_ctor_preference;
										} else {
											const auto& expr = init_expr.as<ExpressionNode>();
											if (std::holds_alternative<IdentifierNode>(expr)) {
												const auto& ident = std::get<IdentifierNode>(expr);
												std::optional<ASTNode> init_symbol = symbol_table.lookup(ident.name());
												if (init_symbol.has_value()) {
													if (const DeclarationNode* init_decl = get_decl_from_symbol(*init_symbol)) {
														const TypeSpecifierNode& init_type = init_decl->type_specifier_node();
														// Check if initializer is of the same struct type
														if (init_type.category() == TypeCategory::Struct &&
															isSameStructTypeForInitialization(init_type.type_index(), type_index)) {
															init_is_same_struct_type = true;
														}
													}
												}
											}
										}

										if (init_is_same_struct_type) {
											SemanticConstructorSelectionDetails selection_details;
											const ConstructorDeclarationNode* same_type_ctor = selectPublishedOrClassSameTypeConstructor(
												init_expr, type_node, struct_info, prefer_move_ctor, decl.identifier_token(), selection_details);
											if (same_type_ctor != nullptr) {
												sema_.diagnoseDeletedOrInaccessibleSameTypeConstructor(struct_info, *same_type_ctor, selection_details, decl.identifier_token());
												has_matching_constructor = true;
												matching_ctor = same_type_ctor;
												FLASH_LOG(Codegen, Debug, "Matched ", prefer_move_ctor ? "move" : "copy", " constructor for ", struct_info.name);
											}
										}
									}
								}

								const bool require_sema_resolved_ctor =
									sema_normalized_current_function_ &&
									type_info &&
									type_info->getStructInfo() &&
									type_info->getStructInfo()->hasUserDeclaredConstructor();

								// SECOND: If no copy constructor matched, prefer the sema annotation.
								// Only fall back to local type-based/arity-based resolution when sema
								// did not annotate the brace-init path.
								if (!has_matching_constructor) {
									if (const ConstructorDeclarationNode* resolved_ctor = init_list.resolved_constructor()) {
										if (resolvedConstructorMatchesTargetType(*resolved_ctor, type_index)) {
											has_matching_constructor = true;
											matching_ctor = resolved_ctor;
											FLASH_LOG_FORMAT(Codegen, Debug, "Using sema-resolved brace-init constructor for {}", StringTable::getStringView(struct_info.name));
										} else if (require_sema_resolved_ctor) {
											reportMismatchedSemaResolvedConstructor(type_info->name(), "brace initialization");
										}
									} else if (require_sema_resolved_ctor) {
										missing_sema_resolved_ctor = true;
									}
								}
								if (!has_matching_constructor) {
								// Try type-based constructor overload resolution first using the
								// sema-backed expression typing helper. Legacy lookup fallback
								// stays isolated behind buildCodegenOverloadResolutionArgType().
									{
										std::vector<TypeSpecifierNode> arg_types;
										bool all_arg_types_known = true;
										for (const auto& init_arg : initializers) {
											std::optional<TypeSpecifierNode> arg_type_opt =
												tryBuildCodegenOverloadResolutionArgType(init_arg);
											if (!arg_type_opt.has_value() &&
												missing_sema_resolved_ctor) {
												if (init_arg.is<ExpressionNode>()) {
													const auto& expr = init_arg.as<ExpressionNode>();
													if (std::holds_alternative<IdentifierNode>(expr)) {
														const auto& ident = std::get<IdentifierNode>(expr);
														std::optional<ASTNode> init_symbol = symbol_table.lookup(ident.name());
														if (!init_symbol.has_value()) {
															init_symbol = gSymbolTable.lookup(ident.name());
														}
														if (init_symbol.has_value()) {
															if (const DeclarationNode* init_decl = get_decl_from_symbol(*init_symbol)) {
																TypeSpecifierNode recovered_type =
																	init_decl->type_specifier_node();
																recovered_type.set_reference_qualifier(
																	ReferenceQualifier::LValueReference);
																arg_type_opt = recovered_type;
															}
														}
													}
												}
											}
											if (!arg_type_opt.has_value()) {
												all_arg_types_known = false;
												break;
											}
											arg_types.push_back(std::move(*arg_type_opt));
										}
										if (all_arg_types_known) {
										// skip_implicit=true: avoid false ambiguity when an explicit
										// copy/move ctor coexists with a compiler-generated implicit one
										// having the same signature.
											auto resolution = resolve_constructor_overload(struct_info, arg_types, true);
											bool template_ctor_ambiguous = false;
											resolution.selected_overload = parser_.templateEngine().materializeMatchingConstructorTemplate(
												struct_info.getName(),
												struct_info,
												arg_types,
												resolution.selected_overload,
												template_ctor_ambiguous, TemplateEngine::ConstructorArgumentValidation::Validate);
											if (template_ctor_ambiguous) {
												resolution.is_ambiguous = true;
											} else if (resolution.selected_overload != nullptr) {
												resolution.is_ambiguous = false;
											}
											if (resolution.is_ambiguous) {
												throwAmbiguousConstructorCallDiagnostic(*context_);
											}
											if (resolution.selected_overload != nullptr || resolution.has_match) {
												matching_ctor = resolution.selected_overload;
											}
											if (matching_ctor == nullptr && missing_sema_resolved_ctor) {
												const ConstructorDeclarationNode* unique_materialized_ctor = nullptr;
												for (const auto& ctor_member : struct_info.member_functions) {
													if (!ctor_member.is_constructor ||
														!ctor_member.function_decl.is<ConstructorDeclarationNode>()) {
														continue;
													}
													const auto& candidate_ctor =
														ctor_member.function_decl.as<ConstructorDeclarationNode>();
													if (candidate_ctor.has_template_parameters() ||
														!candidate_ctor.is_materialized() ||
														candidate_ctor.mangled_name().empty()) {
														continue;
													}
													size_t min_required = countMinRequiredArgs(candidate_ctor);
													if (arg_types.size() < min_required ||
														arg_types.size() > candidate_ctor.parameter_nodes().size()) {
														continue;
													}
													bool candidate_is_compatible = true;
													for (size_t arg_index = 0; arg_index < arg_types.size(); ++arg_index) {
														const DeclarationNode* param_decl =
															get_decl_from_symbol(candidate_ctor.parameter_nodes()[arg_index]);
														if (param_decl == nullptr) {
															candidate_is_compatible = false;
															break;
														}
														const auto& param_type =
															param_decl->type_specifier_node();
														if (!can_convert_type(arg_types[arg_index], param_type).is_valid) {
															candidate_is_compatible = false;
															break;
														}
													}
													if (!candidate_is_compatible) {
														continue;
													}
													if (unique_materialized_ctor != nullptr) {
														unique_materialized_ctor = nullptr;
														break;
													}
													unique_materialized_ctor = &candidate_ctor;
												}
												if (unique_materialized_ctor != nullptr) {
													matching_ctor = unique_materialized_ctor;
												}
											}
											has_matching_constructor = (matching_ctor != nullptr);
										}
									}
								}
								if (!has_matching_constructor && require_sema_resolved_ctor && missing_sema_resolved_ctor) {
									const ConstructorDeclarationNode* shape_compatible_ctor = nullptr;
									for (const auto& ctor_member : struct_info.member_functions) {
										if (!ctor_member.is_constructor ||
											!ctor_member.function_decl.is<ConstructorDeclarationNode>()) {
											continue;
										}
										const auto& candidate_ctor =
											ctor_member.function_decl.as<ConstructorDeclarationNode>();
										if (candidate_ctor.has_template_parameters() ||
											!candidate_ctor.is_materialized() ||
											candidate_ctor.mangled_name().empty() ||
											candidate_ctor.parameter_nodes().size() != initializers.size()) {
											continue;
										}

										bool candidate_is_shape_compatible = true;
										for (size_t arg_index = 0; arg_index < initializers.size(); ++arg_index) {
											const DeclarationNode* param_decl =
												get_decl_from_symbol(candidate_ctor.parameter_nodes()[arg_index]);
											if (param_decl == nullptr) {
												candidate_is_shape_compatible = false;
												break;
											}
											const auto& param_type =
												param_decl->type_specifier_node();
											const ASTNode& init_arg = initializers[arg_index];
											if (!init_arg.is<ExpressionNode>()) {
												continue;
											}
											const auto& expr = init_arg.as<ExpressionNode>();
											if (std::holds_alternative<NumericLiteralNode>(expr) ||
												std::holds_alternative<BoolLiteralNode>(expr)) {
												if (param_type.category() == TypeCategory::Struct &&
													!param_type.is_reference() &&
													!param_type.is_rvalue_reference() &&
									param_type.runtime_pointer_depth() == 0) {
													candidate_is_shape_compatible = false;
													break;
												}
											}
										}
										if (!candidate_is_shape_compatible) {
											continue;
										}
										if (shape_compatible_ctor != nullptr) {
											shape_compatible_ctor = nullptr;
											break;
										}
										shape_compatible_ctor = &candidate_ctor;
									}
									if (shape_compatible_ctor != nullptr) {
										has_matching_constructor = true;
										matching_ctor = shape_compatible_ctor;
									}
								}
								if (!has_matching_constructor && require_sema_resolved_ctor && missing_sema_resolved_ctor) {
									FLASH_LOG(
										Codegen,
										Error,
										"Missing sema-resolved brace-init ctor for var='",
										node.declaration().identifier_token().value(),
										"' target='",
										StringTable::getStringView(struct_info.name),
										"'");
									throw InternalError("Sema did not annotate brace-init constructor for normalized body");
								}
								if (!has_matching_constructor && !require_sema_resolved_ctor) {
									auto arity_resolution = resolve_constructor_overload_arity(struct_info, num_initializers, true);
									if (arity_resolution.has_match) {
										has_matching_constructor = true;
										matching_ctor = arity_resolution.selected_overload;
									}
								}
							}

							if (has_matching_constructor) {
								queueConstructorDefinition(*type_info, matching_ctor);

								// Generate constructor call with parameters from initializer list
								ConstructorCallOp ctor_op;
								ctor_op.object = local_var_id;
								ctor_op.use_return_slot = is_nrvo_candidate;
								ctor_op.resolved_constructor = matching_ctor;

								// Get constructor parameter types for reference handling
								std::span<const ASTNode> ctor_params = matching_ctor ? matching_ctor->parameter_nodes() : std::span<const ASTNode>{};

								// Add each initializer as a constructor parameter
								size_t arg_index = 0;
								for (const ASTNode& init_expr : initializers) {
									if (init_expr.is<ExpressionNode>()) {
										// Get the parameter type for this argument (if it exists)
										const TypeSpecifierNode* param_type = nullptr;
										if (arg_index < ctor_params.size() && ctor_params[arg_index].is<DeclarationNode>()) {
											param_type = &ctor_params[arg_index].as<DeclarationNode>().type_specifier_node();
										}

										const CallArgReferenceBindingInfo* sema_ref_binding = sema_.getCallRefBinding(&init_list, arg_index);
										ctor_op.arguments.push_back(buildSemaAwareConstructorArgument(init_expr, param_type, sema_ref_binding, decl.identifier_token()));
									} else {
										throw InternalError("Initializer must be an ExpressionNode");
									}
									arg_index++;
								}

								if (matching_ctor) {
									fillInConstructorDefaultArguments(ctor_op, *matching_ctor, ctor_op.arguments.size());
								}
								finalizeConstructorCallOp(ctor_op, struct_info, decl.identifier_token());

								ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), decl.identifier_token()));
							} else {
								// No constructor - use direct member initialization
								// But first check if default constructor is deleted
								if (num_initializers == 0 && default_constructor_is_deleted &&
									!empty_aggregate_initialization) {
									std::string_view error_msg = StringBuilder().append("Cannot default-initialize struct ").append(StringTable::getStringView(struct_info.name)).append(" - default constructor is deleted").commit();
									throw makeStructuredCompileError(
										context_->diagnostics(),
										DiagnosticId::DeletedDefaultConstructorCall,
										DiagnosticSeverity::Error,
										SourceLocation::fromToken(decl.identifier_token()),
										error_msg,
										{});
								}

								// Build a map of member names to initializer expressions
								std::unordered_map<StringHandle, const ASTNode*> member_values;
								size_t positional_index = 0;

								for (size_t i = 0; i < initializers.size(); ++i) {
									if (init_list.is_designated(i)) {
										// Designated initializer - use member name
										StringHandle member_name = init_list.member_name(i);
										member_values[member_name] = &initializers[i];
									} else {
										// Positional initializer - map to member by index
										if (positional_index < struct_info.members.size()) {
											StringHandle member_name = struct_info.members[positional_index].getName();
											member_values[member_name] = &initializers[i];
											positional_index++;
										}
									}
								}

								// Generate member stores for each struct member
								for (const StructMember& member : struct_info.members) {
									// Determine the initial value
									IrValue member_value;
									// Check if this member has an initializer
									StringHandle member_name_handle = member.getName();
									if (member_values.count(member_name_handle)) {
										const ASTNode& init_expr = *member_values[member_name_handle];

										// Check if this is a nested braced initializer (InitializerListNode)
										if (init_expr.is<InitializerListNode>()) {
											// Nested braced initializer - handle it recursively using the helper function
											const InitializerListNode& nested_init_list = init_expr.as<InitializerListNode>();

											if (tryEmitArrayMemberStores(member, nested_init_list, std::variant<StringHandle, TempVar, LocalVarId>{local_var_id}, 0, decl.identifier_token())) {
												continue;
											}

											// Get the type info for the nested member
											TypeIndex nested_member_type_index = member.type_index;
											if (const TypeInfo* nested_member_type_info = tryGetTypeInfo(nested_member_type_index)) {

												// If this is a struct type, use the recursive helper
												const StructTypeInfo* nested_struct_info = nested_member_type_info->getStructInfo();
												if (nested_struct_info && (!nested_struct_info->members.empty() || !nested_struct_info->base_classes.empty())) {
													generateNestedMemberStores(*nested_struct_info, nested_init_list, std::variant<StringHandle, TempVar, LocalVarId>{local_var_id},
														static_cast<int>(member.offset), decl.identifier_token());
													continue;  // Skip the outer member store
												}
											}
										}

										ExprResult init_operands;
										if (init_expr.is<ExpressionNode>()) {
											init_operands = visitExpressionNode(init_expr.as<ExpressionNode>());
											init_operands = convertAggregateMemberInitializer(member, init_operands, decl.identifier_token());
										} else {
											throw InternalError("Initializer must be an ExpressionNode or InitializerListNode");
										}

										if (const auto* temp_var = std::get_if<TempVar>(&init_operands.value)) {
											member_value = *temp_var;
										} else if (const auto* ull_val_ptr = std::get_if<unsigned long long>(&init_operands.value)) {
											member_value = *ull_val_ptr;
										} else if (const auto* d_val = std::get_if<double>(&init_operands.value)) {
											member_value = *d_val;
										} else if (const auto* local_id = std::get_if<LocalVarId>(&init_operands.value)) {
											const DeclarationNode* source_decl = declarationForVariableKey(VariableKey{*local_id});
											if (member.pointer_depth > 0 && source_decl &&
												(source_decl->is_array_object() || source_decl->type_specifier_node().is_array())) {
												member_value = emitArrayToPointerDecay(
													source_decl->type_specifier_node(),
													IrValue(*local_id),
													decl.identifier_token());
											} else if (source_decl &&
												(source_decl->is_array_object() || source_decl->type_specifier_node().is_array()) &&
												member.pointer_depth <= 0 && !member.is_reference() && !member.is_rvalue_reference()) {
												throw makeStructuredCompileError(
													context_->diagnostics(),
													DiagnosticId::ArrayToNonPointerMemberInitializer,
													DiagnosticSeverity::Error,
													SourceLocation::fromToken(decl.identifier_token()),
													std::string(StringBuilder()
														.append("Invalid initializer for non-pointer member '")
														.append(decl.identifier_token().value())
														.append("': cannot assign array to non-pointer type")
														.commit()),
													{});
											} else {
												member_value = *local_id;
											}
										} else if (const auto* string = std::get_if<StringHandle>(&init_operands.value)) {
											const DeclarationNode* source_decl = declarationForVariableKey(VariableKey{*string});
											if (member.pointer_depth > 0 && source_decl &&
												(source_decl->is_array_object() || source_decl->type_specifier_node().is_array())) {
												const TypeSpecifierNode& source_type = source_decl->type_specifier_node();
												member_value = emitArrayToPointerDecay(
													source_type,
													IrValue(*string),
													decl.identifier_token());
											} else if (source_decl &&
												(source_decl->is_array_object() || source_decl->type_specifier_node().is_array()) &&
													   member.pointer_depth <= 0 && !member.is_reference() && !member.is_rvalue_reference()) {
												throw makeStructuredCompileError(
													context_->diagnostics(),
													DiagnosticId::ArrayToNonPointerMemberInitializer,
													DiagnosticSeverity::Error,
													SourceLocation::fromToken(decl.identifier_token()),
													std::string(StringBuilder()
														.append("Invalid initializer for non-pointer member '")
														.append(decl.identifier_token().value())
														.append("': cannot assign array to non-pointer type")
														.commit()),
													{});
											} else {
												member_value = *string;
											}
										} else {
											member_value = 0ULL;	 // fallback
										}

									} else if (member.default_initializer.has_value() && member.default_initializer->is<ExpressionNode>() && member.pointer_depth == 0 &&
										!member.is_reference() && is_standard_arithmetic_type(member.memberType())) {
										ExprResult default_operands = visitExpressionNode(member.default_initializer->as<ExpressionNode>());
										default_operands = convertAggregateMemberInitializer(member, default_operands, decl.identifier_token());
										member_value = toIrValue(default_operands.value);
									} else {
										// Use default member initializer if available, otherwise zero-initialize
										if (member.default_initializer.has_value()) {
											ConstExpr::EvaluationContext ctx = makeEvalContext(gSymbolTable);
											auto eval_result = ConstExpr::Evaluator::evaluate(*member.default_initializer, ctx);
											if (eval_result.success()) {
												if (const auto* ull_val = std::get_if<unsigned long long>(&eval_result.value)) {
													member_value = *ull_val;
												} else if (const auto* ll_val = std::get_if<long long>(&eval_result.value)) {
													member_value = static_cast<unsigned long long>(*ll_val);
												} else if (const auto* b_val = std::get_if<bool>(&eval_result.value)) {
													member_value = *b_val ? 1ULL : 0ULL;
												} else if (const auto* d_val_ptr = std::get_if<double>(&eval_result.value)) {
													member_value = *d_val_ptr;
												} else {
													member_value = 0ULL;
												}
											} else {
												member_value = 0ULL;
											}
										} else {
											member_value = 0ULL;
										}
									}

									MemberStoreOp member_store;
									member_store.value.setType(member.type_index.category());
									member_store.value.size_in_bits = SizeInBits{static_cast<int>(member.size * 8)};
									member_store.value.value = member_value;
									member_store.object = local_var_id;
									member_store.member_name = member.getName();
									member_store.offset = static_cast<int>(member.offset);
									member_store.ref_qualifier = ((member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
									member_store.struct_type_info = nullptr;
									member_store.bitfield_width = member.bitfield_width;
									member_store.bitfield_bit_offset = member.bitfield_bit_offset;

									ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(member_store), decl.identifier_token()));
								}
							}

							// Register for destructor if needed
							if (needsDestructorCleanup(struct_info)) {
								registerVariableWithDestructor(VariableKey{local_var_id}, type_info->name(), destructor_skip);
							}
							emitMarkConstructed(decl.identifier_token());
						}
					}
				}  // end if (type_node.category() == TypeCategory::Struct)
			}  // end else (struct initialization)
			return; // Early return - we've already added the variable declaration
		} else if (init_node.is<LambdaExpressionNode>()) {
				// Lambda expression initializer (direct)
			const auto& lambda = init_node.as<LambdaExpressionNode>();
				// Pass the target variable name so captures are stored in the right variable
			std::string_view var_name = decl.identifier_token().value();
			generateLambdaExpressionIr(lambda, var_name, local_var_id);

				// Check if target type is a function pointer - if so, store __invoke address
			if (type_node.is_function_pointer() && lambda.captures().empty()) {
				TempVar func_addr_var = generateLambdaInvokeFunctionAddress(lambda);
				operands.emplace_back(TypeCategory::FunctionPointer);
				operands.emplace_back(64);
				operands.emplace_back(func_addr_var);
			}
				// Lambda expression already emitted VariableDecl, so return early
			ensure_symbol_registered();
			return;
		} else if (init_node.is<ExpressionNode>() &&
				   std::holds_alternative<LambdaExpressionNode>(init_node.as<ExpressionNode>())) {
				// Lambda expression wrapped in ExpressionNode
			const auto& lambda = std::get<LambdaExpressionNode>(init_node.as<ExpressionNode>());
				// Pass the target variable name so captures are stored in the right variable
			std::string_view var_name = decl.identifier_token().value();
			generateLambdaExpressionIr(lambda, var_name, local_var_id);

				// Check if target type is a function pointer - if so, store __invoke address
			if (type_node.is_function_pointer() && lambda.captures().empty()) {
				TempVar func_addr_var = generateLambdaInvokeFunctionAddress(lambda);
				operands.emplace_back(TypeCategory::FunctionPointer);
				operands.emplace_back(64);
				operands.emplace_back(func_addr_var);
			}
				// Lambda expression already emitted VariableDecl, so return early
			ensure_symbol_registered();
			return;
		} else {
				// Regular expression initializer
				// For struct types with copy constructors, check if it's an rvalue (function return)
				// before deciding whether to use constructor call or direct initialization
				// However, if the struct doesn't have a constructor, we need to evaluate the expression
				// IMPORTANT: Pointer types (Base* pb = &b) should process initializer normally
			bool is_struct_with_constructor = false;
			if (type_node.category() == TypeCategory::Struct &&
				runtime_pointer_depth == 0 &&
				!type_node.is_reference() &&
				!type_node.is_rvalue_reference()) {
				const TypeInfo* type_info = tryGetTypeInfo(type_node.type_index());
				if (type_info && type_info->getStructInfo() && type_info->getStructInfo()->hasAnyConstructor()) {
					is_struct_with_constructor = true;
				}
			}

			const bool is_initializer_list_construction_init =
				init_node.is<ExpressionNode>() &&
				std::holds_alternative<InitializerListConstructionNode>(init_node.as<ExpressionNode>());

				// References don't use copy constructors - they bind to the address of the initializer
			bool is_copy_init_for_struct = (type_node.category() == TypeCategory::Struct &&
											runtime_pointer_depth == 0 &&
											!type_node.is_reference() &&
											!type_node.is_rvalue_reference() &&
											node.initializer() &&
											init_node.is<ExpressionNode>() &&
											!is_initializer_list_construction_init &&
											!init_node.is<InitializerListNode>() &&
											is_struct_with_constructor);

			if (!is_copy_init_for_struct) {
					// Already registered via ensure_symbol_registered() above.

				const std::optional<ResultDestination> call_destination = beginCallInitialization(init_node);
				ExprResult init_operands = call_destination.has_value()
					? visitExpressionNodeWithDestination(init_node.as<ExpressionNode>(), ExpressionContext::Load, call_destination)
					: visitVariableInitializer(init_node.as<ExpressionNode>());
				noteDirectDestinationResult(init_operands);

					// C++20 [conv.array]: initializing a pointer from an array lvalue,
					// including a struct array member such as `int* p = s.values;`,
					// decays to the array's address. Member-access lowering already
					// computed that address into a temp; materialize it explicitly so
					// the pointer store copies the address instead of dereferencing it.
					// runtime_pointer_depth (not type_node.pointer_depth()) is the
					// authoritative "outermost object is a pointer" predicate for
					// ordered interleaved declarators, whose flat pointer levels are
					// not rebuilt.
				if (runtime_pointer_depth > 0 &&
					std::holds_alternative<TempVar>(init_operands.value)) {
					const void* init_key = static_cast<const void*>(&init_node.as<ExpressionNode>());
					const auto init_slot = sema_.getSlot(init_key);
					if (init_slot.has_value() && init_slot->has_cast()) {
						const ImplicitCastInfo& array_decay_cast =
							sema_.castInfoTable()[init_slot->cast_info_index.value - 1];
						if (array_decay_cast.cast_kind == StandardConversionKind::ArrayToPointer) {
							init_operands = materializeAddressResult(
								init_node.as<ExpressionNode>(),
								std::move(init_operands),
								decl.identifier_token());
							init_operands.size_in_bits = SizeInBits{POINTER_SIZE_BITS};
							init_operands.pointer_depth = PointerDepth{1};
							// [conv.array] produced a pointer value, so the later value-context
							// materializer must not load the array's first element.
							init_operands.storage = ValueStorage::ContainsData;
						}
					}
				}

					// Direct member-object-pointer conversions need the same
					// base-subobject adjustment as conversion-operator tails.
				if (init_node.is<ExpressionNode>()) {
					const void* pointer_init_key = static_cast<const void*>(&init_node.as<ExpressionNode>());
					const auto pointer_init_slot = sema_.getSlot(pointer_init_key);
					if (pointer_init_slot.has_value() && pointer_init_slot->has_cast()) {
						const ImplicitCastInfo& pointer_cast =
							sema_.castInfoTable()[pointer_init_slot->cast_info_index.value - 1];
						(void)tryAdjustMemberObjectPointerCast(pointer_cast, init_operands, decl.identifier_token());
					}
				}

					// C++20 [conv.bool]: the sema cast kind is authoritative, so
					// a struct-pointer initializer (Struct category, Struct IR
					// type, pointer depth 0, exactly like a struct object) is
					// zero-tested instead of being left to the struct
					// conversion-operator path. Struct objects with operator
					// bool annotate UserDefined and are not captured here.
				if (type_node.category() == TypeCategory::Bool &&
					init_node.is<ExpressionNode>()) {
					const void* bool_init_key = static_cast<const void*>(&init_node.as<ExpressionNode>());
					const auto bool_init_slot = sema_.getSlot(bool_init_key);
					if (bool_init_slot.has_value() && bool_init_slot->has_cast()) {
						const ImplicitCastInfo& bool_init_cast =
							sema_.castInfoTable()[bool_init_slot->cast_info_index.value - 1];
						if (bool_init_cast.cast_kind == StandardConversionKind::BooleanConversion) {
							if (sema_.isMemberObjectPointerType(bool_init_cast.source_type_id))
								init_operands.ir_type = IrType::MemberObjectPointer;
							init_operands = generateTypeConversion(
								init_operands,
								sema_.typeContext().get(bool_init_cast.source_type_id).category(),
								TypeCategory::Bool,
								bool_init_cast.cast_kind,
								decl.identifier_token());
						}
					}
				}

					// Check if we need implicit conversion via conversion operator
					// This handles cases like: int i = myStruct; where myStruct has operator int()
				{
					TypeCategory init_type = init_operands.typeEnum();
					TypeIndex init_type_index = init_operands.type_index;
					const TypeCategory init_cat = init_operands.category();

						// Check if source and target types differ and source is a struct
					bool need_conversion = (init_type != type_node.type()) ||
											   (init_cat == TypeCategory::Struct && init_type_index != type_node.type_index());

					if (need_conversion && init_cat == TypeCategory::Struct &&
						(type_node.is_reference() || type_node.is_rvalue_reference()) &&
						init_type_index.isStruct() && type_node.type_index().isStruct()) {
						const DerivedBaseConversionInfo base_conversion =
							classifyDerivedBaseConversion(init_type_index, type_node.type_index());
						if (base_conversion.kind == DerivedBaseConversionKind::Ambiguous)
							throw InternalError("Ambiguous derived-to-base reference binding");
						if (base_conversion.kind == DerivedBaseConversionKind::Inaccessible)
							throw InternalError("Cannot bind a reference to an inaccessible base class");
						if (base_conversion.kind == DerivedBaseConversionKind::UniquePublicNonVirtual ||
							base_conversion.kind == DerivedBaseConversionKind::PublicVirtual) {
							init_operands = adjustDerivedToBaseAddress(
								std::move(init_operands),
								init_type_index,
								type_node.type_index(),
								SizeInBits{static_cast<int>(type_node.size_in_bits())},
								decl.identifier_token());
						}
					}
					if (need_conversion && init_cat == TypeCategory::Struct) {
						if (auto decayed = tryDecayLambdaClosureToFunctionPointer(init_operands, type_node, decl.identifier_token())) {
							init_operands = *decayed;
						} else if (init_node.is<ExpressionNode>()) {
							// First check for a sema-annotated user-defined conversion.
							const void* key = &init_node.as<ExpressionNode>();
							const auto slot = sema_.getSlot(key);
							if (slot.has_value() && slot->has_cast()) {
								const ImplicitCastInfo& cast_info =
									sema_.castInfoTable()[slot->cast_info_index.value - 1];
								if (cast_info.cast_kind == StandardConversionKind::UserDefined) {
									if (cast_info.selected_conversion_function == nullptr)
										throw InternalError("Sema must select the conversion operator for variable initialization");
									const TypeIndex source_type_index = sema_.typeContext().get(cast_info.source_type_id).type_index;
									const TypeInfo* const source_type_info = tryGetTypeInfo(source_type_index);
									if (source_type_info == nullptr)
										throw InternalError("Selected variable-init conversion has no source class declaration");
									if (auto result = emitSemaSelectedConversionOperatorCall(
											init_operands, *source_type_info, cast_info, type_node.category(), decl.identifier_token(),
											(type_node.is_reference() || type_node.is_rvalue_reference()) ? ExpressionContext::LValueAddress : ExpressionContext::Load)) {
										init_operands = *result;
									} else {
										throw InternalError("Sema-selected conversion operator failed to lower a variable initializer");
									}
								}
							}
						}
					}

					// Pointer derived-to-base conversion in variable init: verify the
					// relationship before the backend emits an adjustment. Direct variable
					// initialization can bypass overload-resolution diagnostics.
					// Missing canonical shape: pointer presence.
					if (need_conversion && init_cat == TypeCategory::Struct &&
						runtime_pointer_depth > 0 && init_operands.pointer_depth.is_pointer() &&
						init_type_index.is_valid() && type_node.type_index().is_valid() &&
						init_type_index != type_node.type_index()) {
						const DerivedBaseConversionInfo base_conversion =
							classifyDerivedBaseConversion(init_type_index, type_node.type_index());
						if (base_conversion.kind == DerivedBaseConversionKind::Ambiguous)
							throw InternalError("Ambiguous derived-to-base pointer conversion");
						if (base_conversion.kind == DerivedBaseConversionKind::Inaccessible) {
							const TypeInfo* src_info = tryGetTypeInfo(init_type_index);
							const TypeInfo* tgt_info = tryGetTypeInfo(type_node.type_index());
							std::string src_name = src_info ? std::string(StringTable::getStringView(src_info->name())) : std::string("<unknown>");
							std::string tgt_name = tgt_info ? std::string(StringTable::getStringView(tgt_info->name())) : std::string("<unknown>");
							throw InternalError(
								"Cannot initialize '" + tgt_name + "*' with pointer to '" + src_name +
									"': '" + tgt_name + "' is an inaccessible base of '" + src_name + "' [conv.ptr]/3");
						}
					}
				}

					// Apply primitive-to-primitive conversion when the init type differs from the
					// declared type.  First check for a sema-pass annotation (prefers explicit cast
					// info); then fall back to can_convert_type for types the sema pass couldn't
					// infer (e.g., complex sub-expressions or function-call result values).
				{
					TypeCategory init_type = init_operands.typeEnum();
					const TypeCategory decl_type = type_node.type();
					TypeCategory init_cat = init_operands.category();
					const TypeCategory decl_cat = type_node.category();
						// Resolve enum to underlying type for conversion purposes.
						// Enum values share the same bit representation as their underlying
						// integer type, so we can treat them as their underlying type for
						// standard conversions (e.g., enum→double needs IntToFloat).
						// Also update init_operands.type so generateTypeConversion sees a
						// consistent fromType (avoiding Enum vs Int mismatch in the operands).
					if (init_cat == TypeCategory::Enum) {
						init_cat = resolveEnumUnderlyingTypeCategory(init_operands.type_index);
						init_type = init_cat;
							// Embed the resolved category into type_index (preserves gTypeInfo slot).
						init_operands.type_index = init_operands.type_index.withCategory(init_cat);
					}
					if (init_type != decl_type && init_cat != TypeCategory::Struct && decl_cat != TypeCategory::Struct && init_cat != TypeCategory::Enum && decl_cat != TypeCategory::Enum && init_cat != TypeCategory::Invalid && decl_cat != TypeCategory::Invalid && !isPlaceholderAutoType(init_cat) && !isPlaceholderAutoType(decl_cat) && runtime_pointer_depth == 0) {
						bool sema_applied = false;
						if (init_node.is<ExpressionNode>()) {
							const void* key = &init_node.as<ExpressionNode>();
							const auto slot = sema_.getSlot(key);
							if (slot.has_value() && slot->has_cast()) {
								const ImplicitCastInfo& cast_info =
									sema_.castInfoTable()[slot->cast_info_index.value - 1];
								TypeCategory from_t = sema_.typeContext().get(cast_info.source_type_id).category();
								const TypeCategory to_t = sema_.typeContext().get(cast_info.target_type_id).category();
								if (from_t != TypeCategory::Struct && to_t != TypeCategory::Struct) {
										// Sema may annotate as Type::Enum while codegen resolves enum
										// constants to their underlying type; use actual runtime type.
									if (from_t == TypeCategory::Enum && from_t != init_operands.typeEnum())
										from_t = init_operands.typeEnum();
									init_operands = generateTypeConversion(init_operands, from_t, to_t, decl.identifier_token());
									sema_applied = true;
								}
							}
						}
							// Phase 15: sema should annotate standard variable init conversions.
						if (!sema_applied) {
							const TypeConversionResult conv =
								can_convert_type(init_type, decl_type);
							if (conv.is_valid && conv.rank != ConversionRank::UserDefined) {
								if (sema_normalized_current_function_ &&
									is_standard_arithmetic_type(init_type) &&
									is_standard_arithmetic_type(decl_type))
									throw InternalError(std::string("Phase 15: sema missed variable init conversion for '") +
										std::string(decl.identifier_token().value()) + "' in '" +
										std::string(getCurrentFunctionName()) + "' (" +
										std::string(getTypeName(init_type)) + " -> " +
										std::string(getTypeName(decl_type)) + ")");
								init_operands = generateTypeConversion(init_operands, init_type, decl_type, decl.identifier_token());
							}
						}
					}
				}

				appendExprResultToOperands(init_operands);
			} else {
					// For struct with constructor, check if this is copy elision case first
					// C++17 mandates copy elision for: T x = T(args);
					// Check if the initializer is a ConstructorCallNode of the same type
				bool is_copy_elision_candidate = false;
				if (init_node.is<ExpressionNode>() && std::holds_alternative<ConstructorCallNode>(init_node.as<ExpressionNode>())) {
						// This is a constructor call in copy initialization context
						// Don't evaluate it as an expression - let it fall through to direct constructor handling below
					is_copy_elision_candidate = true;
				}

				if (!is_copy_elision_candidate) {
						// Evaluate the initializer to check if it's an rvalue
					const std::optional<ResultDestination> call_destination = beginCallInitialization(init_node);
					ExprResult init_operands = call_destination.has_value()
						? visitExpressionNodeWithDestination(init_node.as<ExpressionNode>(), ExpressionContext::Load, call_destination)
						: visitExpressionNode(init_node.as<ExpressionNode>());
					noteDirectDestinationResult(init_operands);
					cached_copy_init_expr_result = init_operands;
						// Check if this is an rvalue (TempVar) of the same struct type.
						// Only treat it as "direct initialization from rvalue" when it IS the same
						// struct type (e.g. a function returning T). For different-type TempVars
						// (e.g. string literals that become char* pointers), fall through to the
						// constructor call path so the correct converting constructor is invoked.
					bool is_rvalue = std::holds_alternative<TempVar>(init_operands.value);
					if (is_rvalue) {
						bool is_same_type_rvalue_init =
							isSameTypeXValueSource(init_node, init_operands, type_node);
						if (!is_same_type_rvalue_init && init_node.is<ExpressionNode>()) {
							const TypeSpecifierQueryResult init_type_query = sema_.parserSemanticServices().getExpressionTypeQuery(init_node);
							if (init_type_query.hasValue() && init_type_query.type->category() == TypeCategory::Struct &&
								isSameStructTypeForInitialization(init_type_query.type->type_index(), type_node.type_index()) &&
								sema_.expressionSourceValueCategory(init_node) != ValueCategory::LValue) {
								is_same_type_rvalue_init = true;
							}
						}
						if (is_same_type_rvalue_init) {
							const TypeInfo* target_type_info = tryGetTypeInfo(type_node.type_index());
							const StructTypeInfo* target_struct_info = target_type_info ? target_type_info->getStructInfo() : nullptr;
							if (target_struct_info) {
								SemanticConstructorSelectionDetails selection_details;
								if (const ConstructorDeclarationNode* selected = selectPublishedOrClassSameTypeConstructor(
									init_node, type_node, *target_struct_info, true, decl.identifier_token(), selection_details)) {
									sema_.diagnoseDeletedOrInaccessibleSameTypeConstructor(
										*target_struct_info, *selected, selection_details, decl.identifier_token());
								}
							}
							// A sema-published same-type constructor must run for an xvalue
							// initializer. Leave the local uninitialized here so the copy-init
							// constructor path below constructs it in place instead of copying
							// the source object representation.
							if (getPublishedSameTypeConstructor(init_node, type_node) == nullptr) {
								appendExprResultToOperands(init_operands);
							}
						}
						// For different-type rvalues (converting constructor needed), fall through
						// to the constructor call path below.
					}
						// For lvalues, skip adding to operands - will use constructor call below
				}
					// For copy elision candidates, skip adding to operands - will use constructor call below
			}
		}
	}

	ensure_symbol_registered();

	VariableDeclOp decl_op;
	decl_op.type_index = type_node.type_index();
	int object_size_bits = size_in_bits;
	if (has_ordered_array_storage) {
		object_size_bits = ordered_array_element_bits;
	} else if (runtime_pointer_depth > 0 || type_node.is_reference()) {
		object_size_bits = POINTER_SIZE_BITS;
	}
	decl_op.size_in_bits = SizeInBits{object_size_bits};
	decl_op.var_name = declared_spelling;
	decl_op.local_id = local_var_id;
	decl_op.is_nrvo_candidate = is_nrvo_candidate;
	decl_op.declared_name = decl.identifier_token().handle();
	decl_op.custom_alignment = static_cast<unsigned long long>(decl.custom_alignment());
	decl_op.ref_qualifier = ((type_node.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((type_node.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
	if (decl_op.is_reference()) {
		const int referenced_size_bits = runtime_pointer_depth > 0 || type_node.has_function_signature()
			? POINTER_SIZE_BITS
			: requireConcreteAliasResolvedTypeSizeBits(type_node, "local reference storage");
		decl_op.referenced_value_size_in_bits = SizeInBits{referenced_size_bits};
	}
	decl_op.pointer_depth = PointerDepth{static_cast<int>(runtime_pointer_depth)};
	decl_op.is_array = owns_inline_array_storage;
	if (owns_inline_array_storage && operands.size() >= 10) {
		decl_op.array_element_type_index = nativeTypeIndex(std::get<TypeCategory>(operands[7]));
		decl_op.array_element_size = std::get<int>(operands[8]);
		if (const auto* ull_val = std::get_if<unsigned long long>(&operands[9])) {
			decl_op.array_count = *ull_val;
		}
	}
	if (node.initializer() && !owns_inline_array_storage && operands.size() >= 11) {
			// For reference initialization, check if the initializer is an array element (arr[i])
			// If so, we need to emit an ArrayElementAddress instruction to compute the actual address
		if ((type_node.is_reference() || type_node.is_rvalue_reference()) &&
			std::holds_alternative<TempVar>(operands[9])) {
			TempVar init_temp = std::get<TempVar>(operands[9]);
			auto lvalue_info_opt = getTempVarLValueInfo(init_temp);

			if (lvalue_info_opt.has_value() &&
				lvalue_info_opt->kind == LValueInfo::Kind::ArrayElement &&
				lvalue_info_opt->array_index.has_value()) {
					// Need to compute the address of the array element
				const LValueInfo& lv_info = lvalue_info_opt.value();

					// Create a new temp var for the address result
				TempVar addr_temp = var_counter.next();

					// Extract element type/size once for both addr_op and metadata
				const TypeCategory elem_type = std::get<TypeCategory>(operands[7]);
				const int elem_size = std::get<int>(operands[8]);

					// Build ArrayElementAddressOp
				ArrayElementAddressOp addr_op;
				addr_op.result = addr_temp;
				addr_op.element_type_index = nativeTypeIndex(elem_type);
				addr_op.element_size_in_bits = elem_size;
				addr_op.array = lv_info.base;

					// Build TypedValue for index from metadata
				IrValue index_value = lv_info.array_index.value();
				addr_op.index = makeTypedValue(TypeCategory::Int, SizeInBits{32}, index_value);

				addr_op.base_holds_address = lv_info.base_holds_address;

					// Emit the instruction
				ir_.addInstruction(IrInstruction(IrOpcode::ArrayElementAddress, std::move(addr_op), decl.identifier_token()));

					// Mark addr_temp as holding a 64-bit address so IRConverter uses MOV (not LEA).
				setTempVarMetadata(addr_temp,
								   TempVarMetadata::makeAddressOnly(TypeIndex{0, elem_type}, SizeInBits{elem_size}, ValueCategory::LValue));

					// Use the address temp as the initializer instead of the original temp
				TypedValue tv;
				tv.setType(elem_type);
				tv.ir_type = toIrType(elem_type);
				tv.size_in_bits = SizeInBits{64};  // Address is 64-bit pointer
				tv.value = addr_temp;
				tv.storage = ValueStorage::ContainsAddress;
				decl_op.initializer = std::move(tv);
			} else {
					// Not an array element, use the value as-is
				TypedValue tv = initializer_typed_value.has_value()
									? std::move(*initializer_typed_value)
									: toTypedValue(std::span<const IrOperand>(&operands[7], 4));
				decl_op.initializer = std::move(tv);
			}
		} else {
				// Not a reference, or not a TempVar - use the value as-is
			TypedValue tv = initializer_typed_value.has_value()
								? std::move(*initializer_typed_value)
								: toTypedValue(std::span<const IrOperand>(&operands[7], 4));
			decl_op.initializer = std::move(tv);
		}
	}

	if (initialized_directly_in_destination) {
		decl_op.initializer.reset();
	}

		// Track whether the variable was already initialized with an rvalue (function return value)
		// Check if the VariableDecl has an initializer set BEFORE we move decl_op
	bool has_rvalue_initializer = decl_op.initializer.has_value();

	ir_.addInstruction(IrInstruction(IrOpcode::VariableDecl, std::move(decl_op), node.declaration().identifier_token()));

	if (initialized_directly_in_destination) {
		const TypeInfo* type_info = tryGetTypeInfo(type_node.type_index());
		register_destructor_if_needed(type_info);
		emitMarkConstructed(node.declaration().identifier_token());
		return;
	}

	// Handle array initialization with initializer list
	if (owns_inline_array_storage && node.initializer().has_value()) {
		const ASTNode& init_node = *node.initializer();
		if (init_node.is<ExpressionNode>() &&
			std::holds_alternative<StringLiteralNode>(init_node.as<ExpressionNode>()) &&
			type_node.category() == TypeCategory::Char &&
			runtime_pointer_depth == 0 &&
			publishedArrayRank(type_node) <= 1) {
			const auto& string_literal = std::get<StringLiteralNode>(init_node.as<ExpressionNode>());
			std::string literal_bytes = FlashCpp::decodeStringLiteralBytes(string_literal.value());
			const size_t required_elements = literal_bytes.size() + 1;
			if (array_count < required_elements) {
				throw makeStructuredCompileError(
					context_->diagnostics(),
					DiagnosticId::InitializerStringTooLongForArray,
					DiagnosticSeverity::Error,
					SourceLocation::fromToken(type_node.token()),
					"initializer-string for char array is too long",
					{});
			}

			const auto emitCharStore = [&](size_t index, char value) {
				ArrayStoreOp store_op;
				store_op.element_type_index = type_node.type_index();
				store_op.element_size_in_bits = size_in_bits;
				store_op.array = local_var_id;
				store_op.index = makeTypedValue(TypeCategory::Int, SizeInBits{32}, static_cast<unsigned long long>(index));
				store_op.value = makeTypedValue(TypeCategory::Char,
					SizeInBits{size_in_bits},
					static_cast<unsigned long long>(static_cast<unsigned char>(value)));
				store_op.member_offset = 0;
				store_op.base_holds_address = false;
				ir_.addInstruction(IrInstruction(IrOpcode::ArrayStore, std::move(store_op),
												 node.declaration().identifier_token()));
			};

			size_t store_index = 0;
			for (; store_index < literal_bytes.size(); ++store_index) {
				emitCharStore(store_index, literal_bytes[store_index]);
			}
			if (store_index < array_count) {
				emitCharStore(store_index++, '\0');
			}
			for (; store_index < array_count; ++store_index) {
				emitCharStore(store_index, '\0');
			}
		} else if (init_node.is<InitializerListNode>()) {
			const InitializerListNode& init_list = init_node.as<InitializerListNode>();
			const auto& initializers = init_list.initializers();
			auto resolveArrayElementSizeBits = [&]() -> int {
				TypeSpecifierNode element_type = type_node;
				element_type.set_array_dimensions({});
				element_type.set_unsized_outer_array_dimension(false);
				int bits = queryConcreteAliasResolvedTypeSizeBits(element_type).size_bits;
				if (bits > 0) {
					return bits;
				}
				return get_type_size_bits(type_node.category());
			};

				// For struct element types, look up the struct info once
			const StructTypeInfo* struct_info_ptr = nullptr;
			if (type_node.category() == TypeCategory::Struct) {
				if (const TypeInfo* type_info = tryGetTypeInfo(type_node.type_index())) {
					struct_info_ptr = type_info->getStructInfo();
				}
			}
			std::vector<size_t> extent_storage;
			const std::span<const size_t> published_extents = type_node.is_array()
				? copyRequiredArrayExtents(requireFrontendContext().canonicalTypes(), type_node, extent_storage)
				: std::span<const size_t>{};
			if (published_extents.size() > 1) {
				const int element_size_bits = resolveArrayElementSizeBits();
				if (element_size_bits <= 0 || (element_size_bits % 8) != 0) {
					throw InternalError("Failed to resolve local multidimensional array element size");
				}
				const size_t element_size_bytes = static_cast<size_t>(element_size_bits / 8);
				if (element_size_bytes > 0 && array_count > std::numeric_limits<size_t>::max() / element_size_bytes)
					throw InternalError("Local array initializer size overflow");
				const std::span<const size_t> type_array_dimensions = published_extents;
				const TypeId array_type_id = importCanonicalStructMemberType(
					requireFrontendContext().canonicalTypes(), type_node, true, false, type_array_dimensions);
				StructMember array_member(
					declared_spelling,
					type_node.type_index(),
					array_type_id,
					0,
					element_size_bytes * array_count,
					decl.custom_alignment(),
					AccessSpecifier::Public,
					std::nullopt,
					ReferenceQualifier::None,
					0,
					true,
					std::vector<size_t>(type_array_dimensions.begin(), type_array_dimensions.end()),
					false,
					static_cast<int>(runtime_pointer_depth),
					std::nullopt,
					type_node.top_level_cv_qualifier());
				if (tryEmitArrayMemberStores(array_member, init_list, std::variant<StringHandle, TempVar, LocalVarId>{local_var_id}, 0, node.declaration().identifier_token()))
					return;
			}
			int element_size_bytes = struct_info_ptr ? static_cast<int>(toSizeT(struct_info_ptr->sizeInBytes())) : (size_in_bits / 8);
			if (has_ordered_array_storage && initializers.size() > array_count) {
				throw makeStructuredCompileError(
					context_->diagnostics(),
					DiagnosticId::TooManyInitializers,
					DiagnosticSeverity::Error,
					SourceLocation::fromToken(decl.identifier_token()),
					"Too many initializers for array",
					{});
			}

				// Generate store for each element
			for (size_t i = 0; i < initializers.size(); i++) {
				const ASTNode& elem = initializers[i];

					// Struct element with nested brace initializer: use member stores
				if (elem.is<InitializerListNode>() && struct_info_ptr) {
					generateNestedMemberStores(
						*struct_info_ptr,
						elem.as<InitializerListNode>(),
						std::variant<StringHandle, TempVar, LocalVarId>{local_var_id},
						static_cast<int>(i * static_cast<size_t>(element_size_bytes)),
						node.declaration().identifier_token());
					continue;
				}

					// Evaluate the initializer expression
				ExprResult init_operands = visitExpressionNode(elem.as<ExpressionNode>());

					// Generate array element store: arr[i] = value
				ArrayStoreOp store_op;
				store_op.element_type_index = type_node.type_index();
				store_op.element_size_in_bits = size_in_bits;
				store_op.array = local_var_id;
				store_op.index = makeTypedValue(TypeCategory::Int, SizeInBits{32}, static_cast<unsigned long long>(i));
				store_op.value = toTypedValue(init_operands);
				store_op.member_offset = 0;
				store_op.base_holds_address = false;  // Local arrays are actual arrays, not pointers

				ir_.addInstruction(IrInstruction(IrOpcode::ArrayStore, std::move(store_op),
												 node.declaration().identifier_token()));
			}
			// [dcl.init.aggr]: clauses that were not supplied value-initialize the
			// remaining outermost elements. A pointer element becomes null.
			if (has_ordered_array_storage) {
				for (size_t i = initializers.size(); i < array_count; ++i) {
					ArrayStoreOp store_op;
					store_op.element_type_index = type_node.type_index();
					store_op.element_size_in_bits = size_in_bits;
					store_op.array = local_var_id;
					store_op.index = makeTypedValue(TypeCategory::Int, SizeInBits{32}, static_cast<unsigned long long>(i));
					store_op.value = makeTypedValue(TypeCategory::Nullptr, SizeInBits{size_in_bits}, 0ULL);
					store_op.member_offset = 0;
					store_op.base_holds_address = false;
					ir_.addInstruction(IrInstruction(IrOpcode::ArrayStore, std::move(store_op), node.declaration().identifier_token()));
				}
			}
		}
	}

		// If this is a struct type with a constructor, generate a constructor call
		// IMPORTANT: Only for non-pointer struct types. Pointers are just addresses, no constructor needed.
		// IMPORTANT: References also don't need constructor calls - they just bind to existing objects
	if (type_node.category() == TypeCategory::Struct && runtime_pointer_depth == 0 && !type_node.is_reference() && !type_node.is_rvalue_reference()) {
		TypeIndex type_index = type_node.type_index();
		if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {

				// Skip incomplete template instantiations
			if (type_info->is_incomplete_instantiation_) {
				FLASH_LOG(Codegen, Debug, "Skipping constructor call for '", StringTable::getStringView(type_info->name()), "' (incomplete instantiation)");
					// Don't generate constructor calls for incomplete template instantiations
					// Just treat them as plain data (no initialization)
					// The variable declaration was already emitted above
				return;
			}

			if (type_info->getStructInfo()) {
					// Check if this is an abstract class (only for non-pointer types)
				// Missing canonical shape: pointer levels.
				if (type_info->getStructInfo()->is_abstract && type_node.pointer_levels().empty()) {
					throw makeStructuredCompileError(
						context_->diagnostics(),
						DiagnosticId::AbstractClassInstantiation,
						DiagnosticSeverity::Error,
						SourceLocation::fromToken(type_node.token()),
						std::string("Cannot instantiate abstract class '") + std::string(StringTable::getStringView(type_info->name())) + "'",
						{});
				}

				if (needsDestructorCleanup(*type_info->getStructInfo())) {
					startConstructionTracking();
				}

				const auto& implicit_default_constructor =
					type_info->getStructInfo()->implicit_default_constructor;
				if (type_info->getStructInfo()->hasAnyConstructor() || implicit_default_constructor.exists) {
					FLASH_LOG(Codegen, Debug, "Struct ", type_info->name(), " has constructor or needs default constructor");
					// Check if we have a copy/move initializer like "Tiny t2 = t;"
					// Skip if the variable was already initialized with an rvalue (function return)
					bool has_copy_init = false;
					bool has_direct_ctor_call = false;
					// C++20 [dcl.init.list]/3 / [dcl.init.aggr]: a brace initializer is
					// aggregate initialization, not default construction. Array element
					// stores above already materialized provided clauses; do not re-run
					// the default constructor over those elements.
					bool has_brace_aggregate_init = false;
					const ConstructorCallNode* direct_ctor = nullptr;

					FLASH_LOG(Codegen, Debug, "has_rvalue_initializer=", has_rvalue_initializer, " node.initializer()=", (bool)node.initializer());
					if (node.initializer() && !has_rvalue_initializer) {
						const ASTNode& init_node = *node.initializer();
						if (init_node.is<InitializerListNode>()) {
							has_brace_aggregate_init = true;
						} else if (init_node.is<ExpressionNode>()) {
							const auto& expr = init_node.as<ExpressionNode>();
							FLASH_LOG(Codegen, Debug, "Checking initializer for ", decl.identifier_token().value());
							// Check if this is a direct constructor call (e.g., S s(x))
							if (const auto* constructor_call = std::get_if<ConstructorCallNode>(&expr)) {
								const TypeSpecifierNode& constructor_type = constructor_call->type_node();
								const bool constructs_target_type = constructor_type.category() == type_node.category() &&
									isSameStructTypeForInitialization(constructor_type.type_index(), type_node.type_index());
								if (constructs_target_type) {
									has_direct_ctor_call = true;
									direct_ctor = constructor_call;
									FLASH_LOG(Codegen, Debug, "Found ConstructorCallNode initializer");
								} else {
									has_copy_init = true;
								}
							} else {
								// For copy initialization like "AllSizes b = a;", we need to
								// generate a copy constructor call.
								has_copy_init = true;
							}
						}
					}

					const bool direct_aggregate_initializes_target = has_direct_ctor_call && direct_ctor && direct_ctor->aggregateInitializer() &&
						direct_ctor->type_node().category() == TypeCategory::Struct && type_node.category() == TypeCategory::Struct &&
						isSameStructTypeForInitialization(direct_ctor->type_node().type_index(), type_node.type_index());
					const ImplicitCastInfo* selected_class_conversion = has_copy_init && node.initializer()
						? getExactClassConversion(*node.initializer(), type_node) : nullptr;

					if (selected_class_conversion != nullptr) {
						const ASTNode& init_node = *node.initializer();
						ExprResult init_operands = cached_copy_init_expr_result.has_value()
							? *cached_copy_init_expr_result : visitExpressionNode(init_node.as<ExpressionNode>());
						const TypeIndex source_type_index = sema_.typeContext().get(selected_class_conversion->source_type_id).type_index;
						const TypeInfo* source_type_info = source_type_index.is_valid() ? tryGetTypeInfo(source_type_index) : nullptr;
						if (source_type_info == nullptr) {
							throw InternalError("Sema-selected class conversion has no source TypeInfo");
						}
						if (!emitSemaSelectedConversionOperatorCall(init_operands, *source_type_info, *selected_class_conversion,
							type_node.category(), decl.identifier_token(), local_var_id)) {
							throw InternalError("Sema-selected class conversion could not be emitted");
						}
						register_destructor_if_needed(type_info);
					} else if (direct_aggregate_initializes_target) {
						generateNestedMemberStores(*type_info->getStructInfo(), *direct_ctor->aggregateInitializer(),
							std::variant<StringHandle, TempVar, LocalVarId>{local_var_id}, 0, decl.identifier_token());
						register_destructor_if_needed(type_info);
					} else if (has_direct_ctor_call && direct_ctor) {
						// Direct constructor call like S s(x) - process its arguments directly
						FLASH_LOG(Codegen, Debug, "Processing direct constructor call for ", type_info->name());
						// Find the matching constructor to get parameter types for reference handling
						const ConstructorDeclarationNode* matching_ctor = nullptr;
						bool ctor_constructs_target_type = false;
						{
							const TypeSpecifierNode& ctor_type = direct_ctor->type_node();
							ctor_constructs_target_type =
								ctor_type.category() == type_node.category() &&
								isSameStructTypeForInitialization(ctor_type.type_index(), type_node.type_index());
						}
						const bool require_sema_resolved_ctor =
							sema_normalized_current_function_ &&
							ctor_constructs_target_type &&
							type_info->getStructInfo() &&
							type_info->getStructInfo()->hasUserDeclaredConstructor();
						if (const ConstructorDeclarationNode* resolved_ctor = direct_ctor->resolved_constructor()) {
							if (resolvedConstructorMatchesTargetType(*resolved_ctor, type_node.type_index())) {
								matching_ctor = resolved_ctor;
							} else if (require_sema_resolved_ctor) {
								reportMismatchedSemaResolvedConstructor(type_info->name(), "direct constructor call");
							}
						} else if (require_sema_resolved_ctor) {
							throw InternalError("Sema did not annotate constructor for normalized body");
						}
						size_t num_args = 0;
						direct_ctor->arguments().visit([&](ASTNode) { num_args++; });

						if (type_info->getStructInfo()) {
							if (require_sema_resolved_ctor && matching_ctor) {
								FLASH_LOG_FORMAT(Codegen, Debug, "Using sema-resolved constructor for {}", StringTable::getStringView(type_info->name()));
							}
							if (!matching_ctor) {
								// Special case: If we have exactly one argument of the same struct type, try copy constructor first
								// This ensures copy constructors are preferred over converting constructors
								// But only when the argument is actually of the same struct type
								if (!matching_ctor && num_args == 1) {
									// Check if the argument is an identifier of the same struct type
									ASTNode first_arg;
									direct_ctor->arguments().visit([&](ASTNode arg) {
										if (!first_arg.has_value())
											first_arg = arg;
									});

									bool arg_is_same_struct_type = false;
									bool prefer_move_ctor = false;
									if (first_arg.has_value() && first_arg.is<ExpressionNode>()) {
										if (auto same_type_ctor_preference = getSameTypeConstructorPreference(first_arg, type_node); same_type_ctor_preference.has_value()) {
											arg_is_same_struct_type = true;
											prefer_move_ctor = *same_type_ctor_preference;
										} else {
											const auto& expr = first_arg.as<ExpressionNode>();
											if (std::holds_alternative<IdentifierNode>(expr)) {
												const auto& ident = std::get<IdentifierNode>(expr);
												std::optional<ASTNode> arg_symbol = symbol_table.lookup(ident.name());
												if (arg_symbol.has_value()) {
													if (const DeclarationNode* arg_decl = get_decl_from_symbol(*arg_symbol)) {
														const TypeSpecifierNode& arg_type = arg_decl->type_specifier_node();
														// Check if argument is of the same struct type
														if (arg_type.category() == TypeCategory::Struct &&
															isSameStructTypeForInitialization(arg_type.type_index(), type_node.type_index())) {
															arg_is_same_struct_type = true;
														}
													}
												}
											}
										}
									}

									// Only select same-type special members if argument is of the same struct type
									if (arg_is_same_struct_type) {
										SemanticConstructorSelectionDetails selection_details;
										const ConstructorDeclarationNode* same_type_ctor = selectPublishedOrClassSameTypeConstructor(
											first_arg, type_node, *type_info->getStructInfo(), prefer_move_ctor, decl.identifier_token(), selection_details);
										if (same_type_ctor != nullptr) {
											sema_.diagnoseDeletedOrInaccessibleSameTypeConstructor(
												*type_info->getStructInfo(), *same_type_ctor, selection_details, decl.identifier_token());
											matching_ctor = same_type_ctor;
											FLASH_LOG(Codegen, Debug, "Matched ", prefer_move_ctor ? "move" : "copy", " constructor for ", type_info->name());
										}
									}
								}

								// If we didn't find a copy constructor, use general matching
								if (!matching_ctor) {
									std::vector<TypeSpecifierNode> arg_types;
									arg_types.reserve(num_args);
									direct_ctor->arguments().visit([&](ASTNode arg) {
										auto arg_type_opt = buildCodegenOverloadResolutionArgType(arg);
										if (!arg_type_opt.has_value()) {
											arg_types.clear();
											return;
										}
										arg_types.push_back(std::move(*arg_type_opt));
									});

									if (arg_types.size() == num_args) {
										auto resolution = resolve_constructor_overload(
										*type_info->getStructInfo(),
										arg_types,
										false,
										direct_ctor->arguments());
										if (resolution.is_ambiguous) {
											throwAmbiguousConstructorCallDiagnostic(*context_);
										}
										bool template_ctor_ambiguous = false;
										matching_ctor = parser_.templateEngine().materializeMatchingConstructorTemplate(
											type_info->name(),
											*type_info->getStructInfo(),
											arg_types,
											resolution.selected_overload,
											template_ctor_ambiguous, TemplateEngine::ConstructorArgumentValidation::Validate);
										if (template_ctor_ambiguous) {
											throwAmbiguousConstructorCallDiagnostic(*context_);
										}
										if (!matching_ctor) {
											matching_ctor = resolution.selected_overload;
										}
									} else if (!matching_ctor && !sema_normalized_current_function_) {
										FLASH_LOG_FORMAT(Codegen, Debug, "Falling back to arity-based constructor resolution for {}", StringTable::getStringView(type_info->name()));
										auto arity_resolution = resolve_constructor_overload_arity(*type_info->getStructInfo(), num_args, true);
										matching_ctor = arity_resolution.selected_overload;
									}
								}
							}
						}

						// C++20 aggregate parenthesized initialization (P0960):
						// If no matching constructor was found and the struct is an aggregate
						// (no user-defined constructors), generate direct member stores.
						bool used_aggregate_paren_init = false;
						if (!matching_ctor && type_info->getStructInfo() && num_args > 0 && !type_info->getStructInfo()->members.empty()) {
							bool is_aggregate = true;
							for (const auto& func : type_info->getStructInfo()->member_functions) {
								if (func.is_constructor && func.function_decl.is<ConstructorDeclarationNode>()) {
									if (!func.function_decl.as<ConstructorDeclarationNode>().is_implicit()) {
										is_aggregate = false;
										break;
									}
								}
							}

							if (is_aggregate && num_args <= type_info->getStructInfo()->members.size()) {
								FLASH_LOG(Codegen, Debug, "Using aggregate parenthesized init for ", type_info->name());
								used_aggregate_paren_init = true;
								const bool has_usable_default_constructor =
									(type_info->getStructInfo()->findDefaultConstructor() != nullptr &&
									 !type_info->getStructInfo()->isDefaultConstructorDeleted()) ||
									(implicit_default_constructor.exists &&
									 !implicit_default_constructor.is_deleted);
								if (has_usable_default_constructor) {
									ConstructorCallOp default_ctor_op;
									default_ctor_op.object = local_var_id;
									default_ctor_op.use_return_slot = is_nrvo_candidate;
									fillInDefaultConstructorArguments(default_ctor_op, *type_info->getStructInfo());
									finalizeConstructorCallOp(default_ctor_op, *type_info->getStructInfo(), decl.identifier_token());
									ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(default_ctor_op), decl.identifier_token()));
								}

								// Then emit member stores for each argument
								size_t member_idx = 0;
								direct_ctor->arguments().visit([&](ASTNode argument) {
									if (member_idx >= type_info->getStructInfo()->members.size()) {
										member_idx++;
										return;
									}
									const StructMember& member = type_info->getStructInfo()->members[member_idx];
									ExprResult arg_operands = visitExpressionNode(argument.as<ExpressionNode>());
									MemberStoreOp store_op;
									store_op.object = local_var_id;
									store_op.member_name = member.getName();
									store_op.offset = static_cast<int>(member.offset);
									store_op.value = toTypedValue(arg_operands);
									store_op.struct_type_info = nullptr;
									store_op.ref_qualifier = CVReferenceQualifier::None;
									store_op.is_pointer_to_member = false;
									ir_.addInstruction(IrInstruction(IrOpcode::MemberStore, std::move(store_op), decl.identifier_token()));
									member_idx++;
								});

								// Register for destructor if needed
								if (needsDestructorCleanup(*type_info->getStructInfo())) {
									registerVariableWithDestructor(VariableKey{local_var_id}, type_info->name(), destructor_skip);
								}
							}
						}

						if (!used_aggregate_paren_init) {
							const bool allowImplicitDefault =
								!matching_ctor &&
								num_args == 0 &&
								implicit_default_constructor.requires_synthetic_ir &&
								!implicit_default_constructor.is_deleted;
							if (!matching_ctor && !allowImplicitDefault) {
								reportNoMatchingConstructor(*context_, type_info->name(), "direct initialization", decl.identifier_token());
							}
							queueConstructorDefinition(*type_info, matching_ctor);

							// Create constructor call with the declared variable as the object
							ConstructorCallOp ctor_op;
							ctor_op.object = local_var_id;
							ctor_op.use_return_slot = is_nrvo_candidate;
							ctor_op.resolved_constructor = matching_ctor;

							// Get constructor parameter types for reference handling
							std::span<const ASTNode> ctor_params = matching_ctor ? matching_ctor->parameter_nodes() : std::span<const ASTNode>{};

							// Process constructor arguments with reference parameter handling
							size_t arg_index = 0;
							direct_ctor->arguments().visit([&](ASTNode argument) {
								// Get the parameter type for this argument (if it exists)
								const TypeSpecifierNode* param_type = nullptr;
								if (arg_index < ctor_params.size() && ctor_params[arg_index].is<DeclarationNode>()) {
									param_type = &ctor_params[arg_index].as<DeclarationNode>().type_specifier_node();
								}

								const CallArgReferenceBindingInfo* sema_ref_binding = sema_.getCallRefBinding(direct_ctor, arg_index);
								ctor_op.arguments.push_back(buildSemaAwareConstructorArgument(argument, param_type, sema_ref_binding, decl.identifier_token()));
								arg_index++;
							});

							if (matching_ctor) {
								fillInConstructorDefaultArguments(ctor_op, *matching_ctor, ctor_op.arguments.size());
							}
							finalizeConstructorCallOp(ctor_op, *type_info->getStructInfo(), decl.identifier_token());

							ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), decl.identifier_token()));

							// Register for destructor if needed
							register_destructor_if_needed(type_info);
						} // end of non-aggregate constructor call block
						} else if (has_copy_init) {
								// Generate copy constructor call or converting constructor call
							const ASTNode& init_node = *node.initializer();
							ExprResult init_operands = cached_copy_init_expr_result.has_value()
															  ? *cached_copy_init_expr_result
															  : visitExpressionNode(init_node.as<ExpressionNode>());
							const ConstructorDeclarationNode* sema_selected_converting_ctor = nullptr;
							const TypeSpecifierNode* sema_selected_param_type = nullptr;
							std::optional<int64_t> sema_source_base_class_offset;
							TypeCategory init_category_for_copy_init = init_operands.category();

							// Check if this is a converting constructor case (initializer type != target type)
						bool is_converting_ctor = false;
						{
							TypeCategory init_type = init_operands.typeEnum();
							TypeIndex init_type_index{};
							const TypeCategory init_cat = init_operands.category();
							init_category_for_copy_init = init_cat;
							if (init_operands.type_index.is_valid()) {
								init_type_index = init_operands.type_index;
							}

							bool same_type_copy_init_source = false;
							std::optional<DerivedBaseConversionInfo> derived_base_copy_init;
							if (init_cat == TypeCategory::Struct &&
								init_type_index.is_valid() &&
								type_node.type_index().is_valid() &&
								init_type_index != type_node.type_index()) {
								const DerivedBaseConversionInfo base_conversion =
									classifyDerivedBaseConversion(init_type_index, type_node.type_index());
								if (base_conversion.kind == DerivedBaseConversionKind::Ambiguous)
									throw InternalError("Ambiguous derived-to-base conversion");
								if (base_conversion.kind == DerivedBaseConversionKind::Inaccessible)
									throw InternalError("Cannot convert to an inaccessible base class");
								if (base_conversion.kind == DerivedBaseConversionKind::UniquePublicNonVirtual ||
									base_conversion.kind == DerivedBaseConversionKind::PublicVirtual)
									derived_base_copy_init = base_conversion;
							}
							if (auto same_type_ctor_preference = getSameTypeConstructorPreference(init_node, type_node);
								same_type_ctor_preference.has_value()) {
								same_type_copy_init_source = true;
							} else if (init_node.is<ExpressionNode>()) {
								const void* key = &init_node.as<ExpressionNode>();
								const auto slot = sema_.getSlot(key);
								if (slot.has_value() && slot->has_type()) {
									const CanonicalTypeDesc& init_desc =
										sema_.typeContext().get(slot->type_id);
									same_type_copy_init_source =
										isSameStructTypeForInitialization(init_desc.type_index, type_node.type_index());
								}
							}
							if (derived_base_copy_init.has_value())
								same_type_copy_init_source = false;

								// Check if types differ
							is_converting_ctor = !same_type_copy_init_source &&
												 ((init_cat != TypeCategory::Struct) ||
												  !isSameStructTypeForInitialization(init_type_index, type_node.type_index()));

							if (is_converting_ctor && init_node.is<ExpressionNode>()) {
								const void* key = &init_node.as<ExpressionNode>();
								const auto slot = sema_.getSlot(key);
								if (slot.has_value() && slot->has_cast()) {
									const ImplicitCastInfo& cast_info =
										sema_.castInfoTable()[slot->cast_info_index.value - 1];
									if ((cast_info.cast_kind == StandardConversionKind::UserDefined ||
										 cast_info.cast_kind == StandardConversionKind::DerivedToBase) &&
									cast_info.selected_constructor) {
									const CanonicalTypeDesc& target_desc =
										sema_.typeContext().get(cast_info.target_type_id);
									if (target_desc.category() == TypeCategory::Struct &&
										isSameStructTypeForInitialization(target_desc.type_index, type_node.type_index())) {
										const CanonicalTypeDesc& source_desc =
											sema_.typeContext().get(cast_info.source_type_id);
										if (source_desc.category() != TypeCategory::Invalid) {
											sema_selected_converting_ctor = cast_info.selected_constructor;
											if (cast_info.cast_kind == StandardConversionKind::DerivedToBase) {
												const DerivedBaseConversionInfo base_conversion =
													classifyDerivedBaseConversion(source_desc.type_index, target_desc.type_index);
												if (base_conversion.kind == DerivedBaseConversionKind::Ambiguous)
													throw InternalError("Ambiguous derived-to-base conversion");
												if (base_conversion.kind == DerivedBaseConversionKind::Inaccessible)
													throw InternalError("Cannot convert to an inaccessible base class");
												if (base_conversion.kind != DerivedBaseConversionKind::UniquePublicNonVirtual &&
													base_conversion.kind != DerivedBaseConversionKind::PublicVirtual)
													throw InternalError("Sema selected an unrelated derived-to-base constructor");
												if (base_conversion.kind == DerivedBaseConversionKind::UniquePublicNonVirtual) {
													const std::optional<int64_t> published_offset = tryFindPublishedDerivedBaseOffset(
														requireFrontendContext().canonicalTypes(), source_desc.type_index, target_desc.type_index);
													if (!published_offset.has_value()) {
														throw InternalError("Sema-selected derived-to-base initializer is missing its published offset");
													}
													sema_source_base_class_offset = *published_offset;
												}
											}
											const auto& ctor_params = sema_selected_converting_ctor->parameter_nodes();
												if (!ctor_params.empty() && ctor_params[0].is<DeclarationNode>()) {
													const ASTNode& param_type_node =
														ctor_params[0].as<DeclarationNode>().type_node();
													if (param_type_node.is<TypeSpecifierNode>()) {
														sema_selected_param_type =
															&param_type_node.as<TypeSpecifierNode>();
													}
												}
											}
										}
									}
								}
							}

								// For converting constructors in copy initialization, check if constructor is explicit
							if (!sema_selected_converting_ctor && type_info->getStructInfo()) {
									// Find converting constructors that take the initializer type as single parameter.
									// Scan all candidates: only error when every match is explicit.
								bool found_matching_ctor = false;
								bool found_non_explicit_ctor = false;
								for (const auto& func : type_info->getStructInfo()->member_functions) {
									if (func.is_constructor && func.function_decl.is<ConstructorDeclarationNode>()) {
										const auto& ctor_node = func.function_decl.as<ConstructorDeclarationNode>();
										const auto& params = ctor_node.parameter_nodes();

											// Check for single-parameter constructor (or multi-parameter with defaults)
										if (params.size() >= 1) {
												// Check if first parameter type matches initializer type
											if (params[0].is<DeclarationNode>()) {
												const auto& param_decl = params[0].as<DeclarationNode>();
												const auto& param_type = param_decl.type_specifier_node();

													// Match if types are compatible (exact match or implicit conversion)
												bool param_matches = false;
												if (param_type.type() == init_type) {
													param_matches = true;
														// For class types, require exact type match, not just Type::Struct kind.
													if (isIrStructType(toIrType(init_type)) &&
														(!init_type_index.is_valid() || !param_type.type_index().is_valid() ||
														 !isSameStructTypeForInitialization(param_type.type_index(), init_type_index))) {
														param_matches = false;
													}
												} else if (!isIrStructType(toIrType(init_type)) &&
														   !isIrStructType(toIrType(param_type.type()))) {
													TypeConversionResult conv = can_convert_type(init_type, param_type.type());
													param_matches = conv.is_valid && conv.rank != ConversionRank::UserDefined;
												}

												if (param_matches) {
														// Check if remaining parameters have defaults
													bool all_have_defaults = true;
													for (size_t i = 1; i < params.size(); ++i) {
														if (!params[i].is<DeclarationNode>() ||
															!params[i].as<DeclarationNode>().has_default_value()) {
															all_have_defaults = false;
															break;
														}
													}

													if (all_have_defaults) {
														found_matching_ctor = true;
														if (!ctor_node.is_explicit()) {
															found_non_explicit_ctor = true;
															break; // Optimization: a valid non-explicit ctor is found.
														}
													}
												}
											}
										}
									}
								}

									// Emit error only when every matching converting constructor is explicit.
								if (found_matching_ctor && !found_non_explicit_ctor) {
									const bool suppress_explicit_ctor_error =
										is_integer_type(init_type) && type_info->getStructInfo() &&
										toSizeT(type_info->getStructInfo()->sizeInBytes()) == 1 &&
										isExactComparisonCategoryType(type_info->type_index_);
									if (!suppress_explicit_ctor_error) {
										// Sema owns this rejection
										// (ExplicitConstructorCopyInitialization); codegen must not
										// reach an all-explicit converting-constructor set.
										throw InternalError(
											"Sema must reject copy initialization through an explicit constructor");
									}
								}
							}

							if (!sema_selected_converting_ctor && type_info->getStructInfo()) {
								ConversionRank best_rank = ConversionRank::NoMatch;
								bool best_is_ambiguous = false;
								for (const auto& func : type_info->getStructInfo()->member_functions) {
									if (!func.is_constructor || !func.function_decl.is<ConstructorDeclarationNode>()) {
										continue;
									}
									const auto& ctor_node = func.function_decl.as<ConstructorDeclarationNode>();
									if (ctor_node.is_explicit()) {
										continue;
									}
									const auto& params = ctor_node.parameter_nodes();
									if (params.empty() || !params[0].is<DeclarationNode>()) {
										continue;
									}
									bool all_have_defaults = true;
									for (size_t i = 1; i < params.size(); ++i) {
										if (!params[i].is<DeclarationNode>() ||
											!params[i].as<DeclarationNode>().has_default_value()) {
											all_have_defaults = false;
											break;
										}
									}
									if (!all_have_defaults) {
										continue;
									}
									const TypeSpecifierNode& param_type =
										params[0].as<DeclarationNode>().type_specifier_node();
									TypeSpecifierNode param_value_type = param_type;
									param_value_type.set_reference_qualifier(ReferenceQualifier::None);

									TypeConversionResult conv = TypeConversionResult::no_match();
									if (param_value_type.type() == init_type) {
										conv = TypeConversionResult::exact_match();
										if (isIrStructType(toIrType(init_type)) &&
											(!init_type_index.is_valid() || !param_value_type.type_index().is_valid() ||
											 !isSameStructTypeForInitialization(param_value_type.type_index(), init_type_index))) {
											conv = TypeConversionResult::no_match();
										}
									} else if (!isIrStructType(toIrType(init_type)) &&
											   !isIrStructType(toIrType(param_value_type.type()))) {
										conv = can_convert_type(init_type, param_value_type.type());
									}
									if (!conv.is_valid || conv.rank == ConversionRank::UserDefined) {
										continue;
									}
									if (static_cast<int>(conv.rank) < static_cast<int>(best_rank)) {
										sema_selected_converting_ctor = &ctor_node;
										sema_selected_param_type = &param_type;
										best_rank = conv.rank;
										best_is_ambiguous = false;
									} else if (conv.rank == best_rank) {
										best_is_ambiguous = true;
									}
								}
								if (best_is_ambiguous) {
									sema_selected_converting_ctor = nullptr;
									sema_selected_param_type = nullptr;
								}
							}

							if (!is_converting_ctor && !sema_selected_converting_ctor) {
								if (const ConstructorDeclarationNode* published_ctor = getPublishedSameTypeConstructor(init_node, type_node);
									published_ctor != nullptr) {
									sema_selected_converting_ctor = published_ctor;
									const auto& ctor_params = published_ctor->parameter_nodes();
									if (!ctor_params.empty() && ctor_params[0].is<DeclarationNode>()) {
										const ASTNode& param_type_node = ctor_params[0].as<DeclarationNode>().type_node();
										if (param_type_node.is<TypeSpecifierNode>()) {
											sema_selected_param_type = &param_type_node.as<TypeSpecifierNode>();
										}
									}
								}
							}

							if (is_converting_ctor && !sema_selected_converting_ctor && type_info->getStructInfo()) {
								if (auto init_arg_type_opt = tryBuildCodegenOverloadResolutionArgType(init_node)) {
									std::vector<TypeSpecifierNode> arg_types;
									arg_types.push_back(*init_arg_type_opt);
									auto resolution = resolve_constructor_overload(*type_info->getStructInfo(), arg_types, true);
									// Keep going when overload resolution is ambiguous here: copy-init fallback
									// still gets a second chance via arity-based selection below, which mirrors
									// existing behavior for template-heavy library constructors.
									if (!resolution.is_ambiguous &&
										resolution.selected_overload &&
										!resolution.selected_overload->is_explicit()) {
										sema_selected_converting_ctor = resolution.selected_overload;
									}
								}
								if (!sema_selected_converting_ctor) {
									auto arity_resolution = resolve_constructor_overload_arity(*type_info->getStructInfo(), 1, true);
									if (!arity_resolution.is_ambiguous &&
										arity_resolution.selected_overload &&
										!arity_resolution.selected_overload->is_explicit()) {
										sema_selected_converting_ctor = arity_resolution.selected_overload;
									}
								}
								if (sema_selected_converting_ctor) {
									const auto& ctor_params = sema_selected_converting_ctor->parameter_nodes();
									if (!ctor_params.empty() && ctor_params[0].is<DeclarationNode>()) {
										const ASTNode& param_type_node =
											ctor_params[0].as<DeclarationNode>().type_node();
										if (param_type_node.is<TypeSpecifierNode>()) {
											sema_selected_param_type =
												&param_type_node.as<TypeSpecifierNode>();
										}
									}
								}
							}
						}

						const ConstructorDeclarationNode* selected_ctor = sema_selected_converting_ctor;
						ConstructorCallOp ctor_op;
						ctor_op.object = local_var_id;
						ctor_op.use_return_slot = is_nrvo_candidate;

						// Add initializer as constructor parameter
						{
							if (sema_source_base_class_offset.has_value()) {
								if (*sema_source_base_class_offset < std::numeric_limits<int>::min() ||
									*sema_source_base_class_offset > std::numeric_limits<int>::max()) {
									throw InternalError("Derived-to-base constructor argument offset exceeds IR range");
								}
								ctor_op.source_base_class_offset = static_cast<int>(*sema_source_base_class_offset);
							}

							TypedValue init_arg;

							const TypeSpecifierNode* param_type = sema_selected_param_type;

							if (param_type) {
								const CallArgReferenceBindingInfo* sema_ref_binding =
									sema_.getCallRefBinding(&init_node.as<ExpressionNode>(), 0);
								init_arg = buildSemaAwareConstructorArgument(std::move(init_operands), init_node, param_type, sema_ref_binding, decl.identifier_token());
							} else {
								// Check if initializer is an identifier (variable)
								if (std::holds_alternative<IdentifierNode>(init_node.as<ExpressionNode>())) {
									const auto& identifier = std::get<IdentifierNode>(init_node.as<ExpressionNode>());
									std::optional<ASTNode> symbol = symbol_table.lookup(identifier.name());

									// Handle both DeclarationNode and VariableDeclarationNode
									const DeclarationNode* init_decl = nullptr;
									if (symbol.has_value() && symbol->is<DeclarationNode>()) {
										init_decl = &symbol->as<DeclarationNode>();
									} else if (symbol.has_value() && symbol->is<VariableDeclarationNode>()) {
										init_decl = &symbol->as<VariableDeclarationNode>().declaration();
									}

									if (init_decl) {
										const auto& init_type = init_decl->type_specifier_node();

										if (init_type.is_reference() || init_type.is_rvalue_reference()) {
											// Initializer is already a reference - just pass it through
											init_arg = toTypedValue(init_operands);
										} else {
											// Initializer is a value - take its address for copy constructor
											TempVar addr_var = var_counter.next();
											AddressOfOp addr_op;
											addr_op.result = addr_var;
											addr_op.operand.setType(init_type.category());
											addr_op.operand.ir_type = toIrType(init_type.type());
											addr_op.operand.size_in_bits = SizeInBits{init_type.size_in_bits()};
											addr_op.operand.pointer_depth = PointerDepth{};
											addr_op.operand.value = StringTable::getOrInternStringHandle(identifier.name());
											ir_.addInstruction(IrInstruction(IrOpcode::AddressOf, std::move(addr_op), Token()));

											// Create TypedValue with the address
											init_arg.setType(init_type.type());
											init_arg.ir_type = toIrType(init_type.type());
											init_arg.size_in_bits = SizeInBits{64};	// Pointer size
											init_arg.value = addr_var;
											init_arg.ref_qualifier = ReferenceQualifier::LValueReference;  // Mark as reference parameter
											init_arg.type_index = init_type.type_index();  // Preserve type_index for struct references
										}
									} else {
										// Symbol not found - use as-is
										init_arg = toTypedValue(init_operands);
									}
								} else {
									// Not an identifier (e.g., temporary, expression result) - use as-is
									init_arg = toTypedValue(init_operands);
								}
							} // end else (no ref-type mismatch)

							if (param_type) {
								// Missing canonical shape: pointer depth.
								init_arg.pointer_depth = PointerDepth{static_cast<int>(param_type->pointer_depth())};
								// Missing canonical shape: pointer presence and pointer levels.
								if (param_type->is_pointer() && !param_type->pointer_levels().empty()) {
									if (!init_arg.is_reference()) {
										init_arg.cv_qualifier = param_type->cv_qualifier();
									}
								}
								if (param_type->is_reference() || param_type->is_rvalue_reference()) {
									init_arg.cv_qualifier = param_type->cv_qualifier();
								}
								if (param_type->category() == TypeCategory::Struct && param_type->type_index().is_valid()) {
									init_arg.type_index = param_type->type_index();
								}
							}

							ctor_op.arguments.push_back(std::move(init_arg));
						}

						// For copy/move ctors with trailing defaults (e.g. Foo(const Foo&, int=0)),
						// fill in the default arguments so the backend sees the full parameter list.
						if (sema_selected_converting_ctor) {
							if (sema_selected_converting_ctor->parameter_nodes().size() > ctor_op.arguments.size()) {
								fillInConstructorDefaultArguments(
									ctor_op, *sema_selected_converting_ctor, ctor_op.arguments.size());
							}
						} else if (type_info->getStructInfo() &&
								   (!is_converting_ctor ||
									(is_converting_ctor &&
									 init_category_for_copy_init == TypeCategory::Struct &&
									 !sema_selected_converting_ctor &&
									 !type_info->getStructInfo()->hasUserDeclaredConstructor()))) {
							const bool prefer_move_ctor =
								isSameTypeXValueSource(init_node, init_operands, type_node);
							const bool is_prvalue_same_type_source = isExprResultPRValue(init_operands);
							SemanticConstructorSelectionDetails selection_details;
							const ConstructorDeclarationNode* same_type_ctor = selectPublishedOrClassSameTypeConstructor(
								init_node, type_node, *type_info->getStructInfo(), prefer_move_ctor, decl.identifier_token(), selection_details);
							if (!is_prvalue_same_type_source && same_type_ctor != nullptr) {
								sema_.diagnoseDeletedOrInaccessibleSameTypeConstructor(
									*type_info->getStructInfo(), *same_type_ctor, selection_details, decl.identifier_token());
							}
							if (same_type_ctor != nullptr) {
								const ConstructorDeclarationNode& matched_ctor = *same_type_ctor;
								selected_ctor = &matched_ctor;
								if (!matched_ctor.parameter_nodes().empty() &&
									matched_ctor.parameter_nodes()[0].is<DeclarationNode>()) {
									const DeclarationNode& param_decl =
										matched_ctor.parameter_nodes()[0].as<DeclarationNode>();
									const TypeSpecifierNode& param_type =
										param_decl.type_specifier_node();
									ctor_op.arguments.clear();
									TypedValue rebuilt_arg = buildConstructorArgumentValue(
										init_operands,
										init_node,
										&param_type,
										decl.identifier_token());
									if (param_type.category() == TypeCategory::Struct &&
										param_type.type_index().is_valid()) {
										rebuilt_arg.type_index = param_type.type_index();
									}
									ctor_op.arguments.push_back(std::move(rebuilt_arg));
								}
								if (matched_ctor.parameter_nodes().size() > ctor_op.arguments.size()) {
									fillInConstructorDefaultArguments(ctor_op, matched_ctor, ctor_op.arguments.size());
								}
							}
						}
						ctor_op.resolved_constructor = selected_ctor;
						if (selected_ctor) {
							queueConstructorDefinition(*type_info, selected_ctor);
						}
						if (is_converting_ctor && !selected_ctor) {
							reportNoMatchingConstructor(*context_, type_info->name(), "copy initialization", decl.identifier_token());
						}
						finalizeConstructorCallOp(ctor_op, *type_info->getStructInfo(), decl.identifier_token());

						ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), decl.identifier_token()));

						register_destructor_if_needed(type_info);
					} else if (!has_rvalue_initializer) {
						// No expression initializer - default-construct, unless brace
						// aggregate initialization already covered the object/elements.
						// Call default constructor if:
						// 1. It's user-defined (not implicit), OR
						// 2. The struct has default member initializers (implicit ctor needs to init them), OR
						// 3. The struct has a vtable (implicit ctor needs to init the vptr), OR
						// 4. The struct has base classes with constructors (implicit ctor needs to call base ctors)
						const StructMemberFunction* default_ctor = type_info->getStructInfo()->findDefaultConstructor();
						bool is_implicit_default_ctor = false;
						if (default_ctor && default_ctor->function_decl.is<ConstructorDeclarationNode>()) {
							const auto& ctor_node = default_ctor->function_decl.as<ConstructorDeclarationNode>();
							is_implicit_default_ctor = ctor_node.is_implicit();
						}

						// Check if any base class has constructors that need to be called
						bool has_base_with_constructors = false;
						for (const auto& base : type_info->getStructInfo()->base_classes) {
							if (const TypeInfo* base_type_info = tryGetTypeInfo(base.type_index)) {
								const StructTypeInfo* base_struct_info = base_type_info->getStructInfo();
								if (base_struct_info && base_struct_info->hasAnyConstructor()) {
									has_base_with_constructors = true;
									break;
								}
							}
						}

						if (type_info->getStructInfo()->isDefaultConstructorDeleted() ||
							implicit_default_constructor.is_deleted) {
							throw makeStructuredCompileError(
								context_->diagnostics(),
								DiagnosticId::DeletedDefaultConstructorCall,
								DiagnosticSeverity::Error,
								SourceLocation::fromToken(decl.identifier_token()),
								"Cannot use deleted default constructor",
								{});
						}

						const bool semantic_plan_requires_call =
							!implicit_default_constructor.complete_object_virtual_base_initializers.empty() ||
							!implicit_default_constructor.base_object_direct_base_initializers.empty() ||
							!implicit_default_constructor.member_initializers.empty();
						bool needs_default_ctor_call = !is_implicit_default_ctor ||
													   semantic_plan_requires_call ||
													   type_info->getStructInfo()->has_vtable ||
													   has_base_with_constructors;

						// Brace-initialized elements are already aggregate-initialized.
						// Only value-initialize trailing array elements that lack a clause
						// ([dcl.init.aggr]/5). Non-array brace-init returns earlier.
						size_t ctor_start_index = 0;
						if (has_brace_aggregate_init) {
							if (!decl.is_array_object()) {
								needs_default_ctor_call = false;
							} else {
								const size_t brace_count =
									node.initializer()->as<InitializerListNode>().initializers().size();
								ctor_start_index = brace_count;
								if (ctor_start_index >= array_count) {
									needs_default_ctor_call = false;
								}
							}
						}

						if (needs_default_ctor_call) {
							const ConstructorDeclarationNode* default_ctor_node = nullptr;
							if (default_ctor && default_ctor->function_decl.is<ConstructorDeclarationNode>()) {
								default_ctor_node = &default_ctor->function_decl.as<ConstructorDeclarationNode>();
							}
							queueConstructorDefinition(*type_info, default_ctor_node);
							// Check if this is an array - need to call constructor for each element
							if (decl.is_array()) {
								// For arrays, we need to call the constructor once for each element
								// Get array size
								size_t ctor_array_count = array_count > 0 ? array_count : 1;
								if (ctor_array_count <= 1) {
									// Missing canonical shape: declaration array bound expression.
									auto size_expr = decl.array_size();
									if (size_expr.has_value()) {
										// Evaluate the array size expression using ConstExprEvaluator
										ConstExpr::EvaluationContext array_ctx = makeEvalContext(symbol_table);
										auto eval_result = ConstExpr::Evaluator::evaluate(*size_expr, array_ctx);
										if (eval_result.success()) {
											ctor_array_count = static_cast<size_t>(eval_result.as_int());
										}
									}
								}

								// Generate constructor call for each not-yet-initialized element
								for (size_t i = ctor_start_index; i < ctor_array_count; i++) {
									ConstructorCallOp ctor_op;
									// For arrays, we need to specify the element to construct
									ctor_op.object = local_var_id;
									ctor_op.use_return_slot = is_nrvo_candidate;
									ctor_op.array_index = i;	 // Mark this as an array element constructor call

									if (default_ctor && default_ctor->function_decl.is<ConstructorDeclarationNode>()) {
										const auto& ctor_node = default_ctor->function_decl.as<ConstructorDeclarationNode>();
										fillInConstructorDefaultArguments(ctor_op, ctor_node, 0);
									}
									finalizeConstructorCallOp(ctor_op, *type_info->getStructInfo(), decl.identifier_token());

									ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), decl.identifier_token()));
								}
							} else {
								// Single object (non-array) - generate single constructor call
								ConstructorCallOp ctor_op;
								ctor_op.object = local_var_id;
								ctor_op.use_return_slot = is_nrvo_candidate;

								if (default_ctor && default_ctor->function_decl.is<ConstructorDeclarationNode>()) {
									const auto& ctor_node = default_ctor->function_decl.as<ConstructorDeclarationNode>();
									fillInConstructorDefaultArguments(ctor_op, ctor_node, 0);
								}
								finalizeConstructorCallOp(ctor_op, *type_info->getStructInfo(), decl.identifier_token());

								ir_.addInstruction(IrInstruction(IrOpcode::ConstructorCall, std::move(ctor_op), decl.identifier_token()));
							}
						}
					}
				}
			}

				// If this struct has a destructor, register it for automatic cleanup
			if (type_info->getStructInfo() && needsDestructorCleanup(*type_info->getStructInfo())) {
				registerVariableWithDestructor(VariableKey{local_var_id}, type_info->name(), destructor_skip);
			}
			emitMarkConstructed(node.declaration().identifier_token());
		}
	}
}

void AstToIr::visitStructuredBindingNode(const ASTNode& ast_node) {
	const StructuredBindingNode& node = ast_node.as<StructuredBindingNode>();

	FLASH_LOG(Codegen, Debug, "visitStructuredBindingNode: Processing structured binding with ",
			  node.identifiers().size(), " identifiers");

		// Step 1: Evaluate the initializer expression and get its type
	const ASTNode& initializer = node.initializer();
	if (!initializer.is<ExpressionNode>()) {
		FLASH_LOG(Codegen, Error, "Structured binding initializer is not an expression");
		return;
	}

	ExprResult init_operands = visitExpressionNode(initializer.as<ExpressionNode>());

		// Extract initializer type information
	TypeCategory init_type = init_operands.typeEnum();
	int init_size = init_operands.size_in_bits.value;
	TypeIndex init_type_index{};

		// Get type_index if available (4th element)
	if (init_operands.type_index.is_valid()) {
		init_type_index = init_operands.type_index;
	}

	FLASH_LOG(Codegen, Debug, "visitStructuredBindingNode: Initializer type=", (int)init_type,
			  " type_index=", init_type_index, " ref_qualifier=", (int)node.ref_qualifier());

		// Check if this is a reference binding (auto& or auto&&)
	bool is_reference_binding = node.is_lvalue_reference() || node.is_rvalue_reference();

	FLASH_LOG(Codegen, Debug, "visitStructuredBindingNode: is_reference_binding=", is_reference_binding,
			  " is_lvalue_ref=", node.is_lvalue_reference(), " is_rvalue_ref=", node.is_rvalue_reference());

		// Step 2: Determine if initializer is an array by checking the symbol table
	bool is_array = false;
	size_t array_size = 0;
	TypeCategory array_element_type = init_type;
	int array_element_size = init_size;

		// Check if initializer is an identifier (which could be an array variable)
	if (initializer.is<ExpressionNode>()) {
		const ExpressionNode& expr_node = initializer.as<ExpressionNode>();
		if (std::holds_alternative<IdentifierNode>(expr_node)) {
			const IdentifierNode& id_node = std::get<IdentifierNode>(expr_node);
			std::optional<ASTNode> symbol = symbol_table.lookup(id_node.name());

			if (symbol.has_value()) {
					// Check if it's a DeclarationNode with array information
				if (symbol->is<DeclarationNode>()) {
					const DeclarationNode& decl = symbol->as<DeclarationNode>();
					// Missing canonical shape: declaration array bound expression.
					if (decl.is_array() && decl.array_size().has_value()) {
							// Evaluate array size
						ConstExpr::EvaluationContext ctx = makeEvalContext(gSymbolTable);
						auto eval_result = ConstExpr::Evaluator::evaluate(*decl.array_size(), ctx);
						if (eval_result.success()) {
							is_array = true;
							array_size = static_cast<size_t>(eval_result.as_int());
								// Get element type and size from the type specifier
							const TypeSpecifierNode& type_spec = decl.type_specifier_node();
							array_element_type = type_spec.type();
							array_element_size = static_cast<int>(type_spec.size_in_bits());
							FLASH_LOG(Codegen, Debug, "visitStructuredBindingNode: Detected array with size ", array_size,
									  " element_type=", (int)array_element_type, " element_size=", array_element_size);
						}
					}
				}
					// Check if it's a VariableDeclarationNode with array information
				else if (symbol->is<VariableDeclarationNode>()) {
					const VariableDeclarationNode& var_decl = symbol->as<VariableDeclarationNode>();
					const DeclarationNode& decl = var_decl.declaration();
					// Missing canonical shape: declaration array bound expression.
					if (decl.is_array() && decl.array_size().has_value()) {
							// Evaluate array size
						ConstExpr::EvaluationContext ctx = makeEvalContext(gSymbolTable);
						auto eval_result = ConstExpr::Evaluator::evaluate(*decl.array_size(), ctx);
						if (eval_result.success()) {
							is_array = true;
							array_size = static_cast<size_t>(eval_result.as_int());
								// Get element type and size from the type specifier
							const TypeSpecifierNode& type_spec = decl.type_specifier_node();
							array_element_type = type_spec.type();
							array_element_size = static_cast<int>(type_spec.size_in_bits());
							FLASH_LOG(Codegen, Debug, "visitStructuredBindingNode: Detected array with size ", array_size,
									  " element_type=", (int)array_element_type, " element_size=", array_element_size);
						}
					}
				}
			}
		}
	}

		// Step 3: Create a hidden temporary variable to hold the initializer
		// Generate unique name for the hidden variable
	TempVar hidden_var = var_counter.next();
	StringBuilder sb;
	sb.append("__structured_binding_e_").append(static_cast<uint64_t>(hidden_var.var_number));
	std::string_view hidden_var_name = sb.commit();
	StringHandle hidden_var_handle = StringTable::createStringHandle(hidden_var_name);

		// Declare the hidden variable
	VariableDeclOp hidden_decl_op;
	hidden_decl_op.var_name = hidden_var_handle;

		// For arrays, we need to set up the array info properly
	if (is_array) {
		hidden_decl_op.type_index = nativeTypeIndex(array_element_type);
		hidden_decl_op.size_in_bits = SizeInBits{static_cast<int>(array_element_size)};
		hidden_decl_op.is_array = true;
		hidden_decl_op.array_element_type_index = nativeTypeIndex(array_element_type);
		hidden_decl_op.array_element_size = array_element_size;
		hidden_decl_op.array_count = array_size;
			// Don't set initializer here for arrays - we'll copy element by element
	} else if (is_reference_binding) {
			// For reference bindings (auto& [a,b] = x), the hidden variable is a reference
			// to the original object, not a copy
		hidden_decl_op.type_index = nativeTypeIndex(init_type);
		hidden_decl_op.size_in_bits = SizeInBits{64};  // Reference is always 64-bit pointer
		hidden_decl_op.ref_qualifier = node.is_rvalue_reference()
												 ? CVReferenceQualifier::RValueReference
												 : CVReferenceQualifier::LValueReference;
		if (init_size <= 0) {
			throw InternalError("Structured binding reference is missing its referenced value size");
		}
		hidden_decl_op.referenced_value_size_in_bits = SizeInBits{init_size};
		hidden_decl_op.pointer_depth = init_operands.pointer_depth;

			// Generate addressof for the initializer to get reference
		if (initializer.is<ExpressionNode>()) {
			const ExpressionNode& expr_node = initializer.as<ExpressionNode>();
			if (std::holds_alternative<IdentifierNode>(expr_node)) {
				const IdentifierNode& id_node = std::get<IdentifierNode>(expr_node);

					// Generate AddressOf for the identifier
				TempVar addr_temp = var_counter.next();
				AddressOfOp addr_op;
				addr_op.result = addr_temp;
				addr_op.operand.setType(init_type);
				addr_op.operand.ir_type = toIrType(init_type);
				addr_op.operand.size_in_bits = SizeInBits{static_cast<int>(init_size)};
				addr_op.operand.pointer_depth = PointerDepth{};
				addr_op.operand.value = toIrValue(resolvedVariableKey(id_node.name()));
				ir_.addInstruction(IrInstruction(IrOpcode::AddressOf, addr_op, Token()));

				hidden_decl_op.initializer = withStorage(makeTypedValue(init_type, SizeInBits{64}, addr_temp), ValueStorage::ContainsAddress);
			} else {
					// For other expressions, just use the value and hope for the best
				hidden_decl_op.initializer = toTypedValue(init_operands);
			}
		} else {
			hidden_decl_op.initializer = toTypedValue(init_operands);
		}
	} else {
		hidden_decl_op.type_index = nativeTypeIndex(init_type);
		hidden_decl_op.size_in_bits = SizeInBits{static_cast<int>(init_size)};
		hidden_decl_op.pointer_depth = init_operands.pointer_depth;
		hidden_decl_op.initializer = toTypedValue(init_operands);
	}

	ir_.addInstruction(IrInstruction(IrOpcode::VariableDecl, std::move(hidden_decl_op), Token()));

	FLASH_LOG(Codegen, Debug, "visitStructuredBindingNode: Created hidden variable ", hidden_var_name);

		// For arrays, copy elements from the source array to the hidden variable
	if (is_array && initializer.is<ExpressionNode>()) {
		const ExpressionNode& expr_node = initializer.as<ExpressionNode>();
		if (std::holds_alternative<IdentifierNode>(expr_node)) {
			const IdentifierNode& id_node = std::get<IdentifierNode>(expr_node);
			std::variant<StringHandle, TempVar, LocalVarId> source_array = toVariableBase(resolvedVariableKey(id_node.name()));

				// Copy each element
			for (size_t i = 0; i < array_size; ++i) {
					// Load element from source array
				TempVar element_temp = var_counter.next();
				ArrayAccessOp access_op;
				access_op.result = element_temp;
				access_op.array = source_array;
				access_op.index = makeTypedValue(TypeCategory::Int, SizeInBits{32}, static_cast<unsigned long long>(i));
				access_op.element_type_index = nativeTypeIndex(array_element_type);
				access_op.element_size_in_bits = array_element_size;
				access_op.base_holds_address = false;
				access_op.member_offset = 0;

				ir_.addInstruction(IrInstruction(IrOpcode::ArrayAccess, std::move(access_op), Token()));

					// Store element to hidden array
				ArrayStoreOp store_op;
				store_op.element_type_index = nativeTypeIndex(array_element_type);
				store_op.element_size_in_bits = array_element_size;
				store_op.array = hidden_var_handle;
				store_op.index = makeTypedValue(TypeCategory::Int, SizeInBits{32}, static_cast<unsigned long long>(i));
				store_op.value = makeTypedValue(array_element_type, SizeInBits{static_cast<int>(array_element_size)}, element_temp);
				store_op.member_offset = 0;
				store_op.base_holds_address = false;

				ir_.addInstruction(IrInstruction(IrOpcode::ArrayStore, std::move(store_op), Token()));
			}
		}
	}

		// Step 4: Determine decomposition strategy
	if (is_array) {
			// Array decomposition
		FLASH_LOG(Codegen, Debug, "visitStructuredBindingNode: Using array decomposition strategy");

			// Validate identifier count matches array size
		if (node.identifiers().size() != array_size) {
			throw makeStructuredCompileError(
				context_->diagnostics(),
				DiagnosticId::StructuredBindingMemberCountMismatch,
				DiagnosticSeverity::Error,
				SourceLocation::fromToken(node.bracket_token()),
				StringBuilder()
					.append("structured binding declares ")
					.append(static_cast<int64_t>(node.identifiers().size()))
					.append(" identifier(s) but the initializer has ")
					.append(static_cast<int64_t>(array_size))
					.append(" array element(s)")
					.commit(),
				{});
		}

			// Create bindings for each array element
		for (size_t i = 0; i < array_size; ++i) {
			StringHandle binding_id = node.identifiers()[i];
			std::string_view binding_name = StringTable::getStringView(binding_id);

			FLASH_LOG(Codegen, Debug, "visitStructuredBindingNode: Creating binding '", binding_name,
					  "' to array element [", i, "]");

				// Create a TypeSpecifierNode for this binding's type
			TypeSpecifierNode binding_type(array_element_type, TypeQualifier::None,
										   static_cast<unsigned char>(array_element_size), Token(), CVQualifier::None);

				// If this is a reference binding (auto& or auto&&), mark the type as a reference
			if (is_reference_binding) {
				if (node.is_lvalue_reference()) {
					binding_type.set_reference_qualifier(ReferenceQualifier::LValueReference);  // false = lvalue reference
				} else if (node.is_rvalue_reference()) {
						// For auto&&, bindings to array elements become lvalue references
					binding_type.set_reference_qualifier(ReferenceQualifier::LValueReference);  // false = lvalue reference
				}
			}

				// Create a synthetic declaration node for the binding
			Token binding_token(Token::Type::Identifier, binding_name, 0, 0, 0);
			ASTNode binding_decl_node = ASTNode::emplace_node<DeclarationNode>(
				ASTNode::emplace_node<TypeSpecifierNode>(binding_type),
				binding_token);
			LocalVarId binding_local_id = declareLocalVarId(binding_decl_node, binding_id);

			// Add to symbol table
			symbol_table.insert(binding_name, binding_decl_node);
			sema_.registerCodegenSynthesizedLocalType(binding_id, binding_type);

				// Generate IR for the binding
			if (is_reference_binding) {
					// For reference bindings, create a reference variable that points to the element
					// Compute address of array element: &(hidden_var[i])
				TempVar element_addr = var_counter.next();
				ArrayElementAddressOp addr_op;
				addr_op.result = element_addr;
				addr_op.array = hidden_var_handle;
				addr_op.index = makeTypedValue(TypeCategory::Int, SizeInBits{32}, static_cast<unsigned long long>(i));
				addr_op.element_type_index = nativeTypeIndex(array_element_type);
				addr_op.element_size_in_bits = array_element_size;
				addr_op.base_holds_address = false;

				ir_.addInstruction(IrInstruction(IrOpcode::ArrayElementAddress, std::move(addr_op), binding_token));

					// Mark element_addr as holding a 64-bit address so IRConverter uses MOV (not LEA).
				setTempVarMetadata(element_addr,
								   TempVarMetadata::makeAddressOnly(TypeIndex{0, array_element_type}, SizeInBits{array_element_size}, ValueCategory::LValue));

					// Declare the binding as a reference variable initialized with the address
				VariableDeclOp binding_var_decl;
				binding_var_decl.var_name = binding_id;
				binding_var_decl.local_id = binding_local_id;
				binding_var_decl.type_index = nativeTypeIndex(array_element_type);
				binding_var_decl.size_in_bits = SizeInBits{64};	// References are pointers (64-bit addresses)
				binding_var_decl.ref_qualifier = node.is_rvalue_reference()
												 ? CVReferenceQualifier::RValueReference
												 : CVReferenceQualifier::LValueReference;
				binding_var_decl.referenced_value_size_in_bits = SizeInBits{static_cast<int>(array_element_size)};
				binding_var_decl.initializer = withStorage(makeTypedValue(array_element_type, SizeInBits{64}, element_addr), ValueStorage::ContainsAddress);

				ir_.addInstruction(IrInstruction(IrOpcode::VariableDecl, std::move(binding_var_decl), binding_token));
			} else {
					// For value bindings, load the element value (existing behavior)
				TempVar element_val = var_counter.next();
				ArrayAccessOp load_op;
				load_op.result = element_val;
				load_op.array = hidden_var_handle;
				load_op.index = makeTypedValue(TypeCategory::Int, SizeInBits{32}, static_cast<unsigned long long>(i));
				load_op.element_type_index = nativeTypeIndex(array_element_type);
				load_op.element_size_in_bits = array_element_size;
				load_op.base_holds_address = false;	 // Local array
				load_op.member_offset = 0;

				ir_.addInstruction(IrInstruction(IrOpcode::ArrayAccess, std::move(load_op), binding_token));

					// Now, declare the binding variable with the element value as initializer
				VariableDeclOp binding_var_decl;
				binding_var_decl.var_name = binding_id;
				binding_var_decl.local_id = binding_local_id;
				binding_var_decl.type_index = nativeTypeIndex(array_element_type);
				binding_var_decl.size_in_bits = SizeInBits{static_cast<int>(array_element_size)};
				binding_var_decl.initializer = makeTypedValue(array_element_type, SizeInBits{static_cast<int>(array_element_size)}, element_val);

				ir_.addInstruction(IrInstruction(IrOpcode::VariableDecl, std::move(binding_var_decl), binding_token));
			}

			FLASH_LOG(Codegen, Debug, "visitStructuredBindingNode: Added binding '", binding_name, "' to symbol table");
		}

		FLASH_LOG(Codegen, Debug, "visitStructuredBindingNode: Successfully created ", array_size, " array bindings");
		return;	// Early return for array case

	} else if (init_type != TypeCategory::Struct) {
		FLASH_LOG(Codegen, Error, "Structured bindings currently only support struct and array types, got type=", (int)init_type);
		return;
	}

	// Step 5: Check for tuple-like decomposition (C++17 protocol)
	// If std::tuple_size<E> is specialized for the type, use tuple-like decomposition
	// Otherwise, fall back to aggregate (struct) decomposition
	const TypeInfo* type_info = tryGetTypeInfo(init_type_index);
	if (!type_info) {
		FLASH_LOG(Codegen, Error, "Invalid type index for structured binding: ", init_type_index.index());
		return;
	}

	const StructTypeInfo* struct_info = type_info->getStructInfo();

	if (!struct_info) {
		FLASH_LOG(Codegen, Error, "Type is not a struct for structured binding");
		return;
	}

	// Step 5a: Use sema-resolved tuple-like protocol plan when present.
	const SemanticAnalysis::StructuredBindingPlan* sema_binding_plan = nullptr;
	sema_binding_plan = sema_.getStructuredBindingPlan(&node);
	if (sema_binding_plan &&
		sema_binding_plan->decomposition_kind == SemanticAnalysis::StructuredBindingDecompositionKind::TupleLike) {
		size_t tuple_size_value = sema_binding_plan->tuple_elements.size();
		if (node.identifiers().size() != tuple_size_value) {
			FLASH_LOG(Codegen, Error, "Structured binding: sema tuple plan size mismatch for identifier count");
			return;
		}

		FLASH_LOG(Codegen, Debug, "visitStructuredBindingNode: Using sema tuple-like plan with ", tuple_size_value, " elements");

		for (size_t i = 0; i < tuple_size_value; ++i) {
			StringHandle binding_id = node.identifiers()[i];
			std::string_view binding_name = StringTable::getStringView(binding_id);
			const auto& current_binding = sema_binding_plan->tuple_elements[i];
			TypeSpecifierNode binding_type(
				current_binding.element_type,
				TypeQualifier::None,
				static_cast<unsigned char>(current_binding.element_size.value > 255 ? 255 : current_binding.element_size.value),
				Token(),
				CVQualifier::None);
			binding_type.set_type_index(current_binding.element_type_index);
			Token binding_token(Token::Type::Identifier, binding_name, 0, 0, 0);
			ASTNode binding_decl_node = ASTNode::emplace_node<DeclarationNode>(
				ASTNode::emplace_node<TypeSpecifierNode>(binding_type),
				binding_token);
			LocalVarId binding_local_id = declareLocalVarId(binding_decl_node, binding_id);

			TempVar result_temp = var_counter.next();
			CallOp call_op = createCallOp(
				result_temp,
				current_binding.get_mangled_name,
				current_binding.element_type_index,
				current_binding.element_size,
				false,
				false);

			TypedValue arg;
			arg.setType(init_type);
			arg.ir_type = toIrType(init_type);
			arg.size_in_bits = SizeInBits{static_cast<int>(init_size)};
			arg.value = hidden_var_handle;
			arg.type_index = TypeIndex{init_type_index};
			arg.ref_qualifier = ReferenceQualifier::LValueReference;
			call_op.args.push_back(arg);

			ir_.addInstruction(IrInstruction(IrOpcode::FunctionCall, std::move(call_op), binding_token));
			symbol_table.insert(binding_name, binding_decl_node);
			sema_.registerCodegenSynthesizedLocalType(binding_id, binding_type);

			VariableDeclOp binding_var_decl;
			binding_var_decl.var_name = binding_id;
			binding_var_decl.local_id = binding_local_id;
			binding_var_decl.type_index = current_binding.element_type_index;
			binding_var_decl.size_in_bits = current_binding.element_size;
			TypedValue init_val3;
			init_val3.setType(current_binding.element_type);
			init_val3.size_in_bits = current_binding.element_size;
			init_val3.value = result_temp;
			init_val3.type_index = current_binding.element_type_index;
			binding_var_decl.initializer = init_val3;

			ir_.addInstruction(IrInstruction(IrOpcode::VariableDecl, std::move(binding_var_decl), binding_token));

		}

		FLASH_LOG(Codegen, Debug, "visitStructuredBindingNode: Successfully created ", tuple_size_value, " bindings using sema tuple-like protocol");
		return;
	}

	// Step 6: Aggregate (struct) decomposition
	FLASH_LOG(Codegen, Debug, "visitStructuredBindingNode: Using aggregate decomposition");

	// Step 6a: Validate that we have the correct number of identifiers
	// Count non-static public members (all members in FlashCpp are non-static by default)
	size_t public_member_count = 0;
	for (const auto& member : struct_info->members) {
		if (member.access == AccessSpecifier::Public) {
			public_member_count++;
		}
	}

	// Sema already rejects an identifier/member count mismatch during aggregate
	// decomposition (StructuredBindingMemberCountMismatch), so codegen can rely on
	// the counts matching here.
	FLASH_LOG(Codegen, Debug, "visitStructuredBindingNode: Decomposing struct with ",
			  public_member_count, " public members");

		// Step 7: Create bindings for each identifier
		// For each binding, we create a variable that's initialized with a member access expression
	size_t binding_idx = 0;
	for (const auto& member : struct_info->members) {
		if (member.access != AccessSpecifier::Public) {
			continue;  // Skip non-public members
		}

		if (binding_idx >= node.identifiers().size()) {
			break;  // Safety check
		}

		StringHandle binding_id = node.identifiers()[binding_idx];
		std::string_view binding_name = StringTable::getStringView(binding_id);

		FLASH_LOG(Codegen, Debug, "visitStructuredBindingNode: Creating binding '", binding_name,
				  "' to member '", StringTable::getStringView(member.name), "'");

			// Create a TypeSpecifierNode for this binding's type
			// The binding has the same type as the struct member
			// For size_in_bits, clamp to 255 since TypeSpecifierNode uses unsigned char
			// For struct types, type_index is what matters, not size_in_bits
		size_t member_size_bits_full = member.size * 8;
		unsigned char member_size_bits = (member_size_bits_full > 255) ? 255 : static_cast<unsigned char>(member_size_bits_full);
		TypeSpecifierNode binding_type(member.memberType(), TypeQualifier::None, member_size_bits, Token(), CVQualifier::None);
		binding_type.set_type_index(member.type_index);

			// If this is a reference binding (auto& or auto&&), mark the type as a reference
		if (is_reference_binding) {
			if (node.is_lvalue_reference()) {
				binding_type.set_reference_qualifier(ReferenceQualifier::LValueReference);  // false = lvalue reference
			} else if (node.is_rvalue_reference()) {
					// For auto&&, the binding type depends on value category
					// Since we're binding to members of the hidden variable, they're lvalues
					// So auto&& bindings to struct members become lvalue references
				binding_type.set_reference_qualifier(ReferenceQualifier::LValueReference);  // false = lvalue reference
			}
		}

			// Create a synthetic declaration node for the binding
			// This allows the binding to be looked up in the symbol table
		Token binding_token(Token::Type::Identifier, binding_name, 0, 0, 0);
		ASTNode binding_decl_node = ASTNode::emplace_node<DeclarationNode>(
			ASTNode::emplace_node<TypeSpecifierNode>(binding_type),
			binding_token);
		LocalVarId binding_local_id = declareLocalVarId(binding_decl_node, binding_id);

		// Add to symbol table
		symbol_table.insert(binding_name, binding_decl_node);
		sema_.registerCodegenSynthesizedLocalType(binding_id, binding_type);

			// Generate IR for the binding
		if (is_reference_binding) {
				// For reference bindings, create a reference variable that points to the member
				// We need to get the address of the member, not load its value

				// Compute address of member: &(hidden_var.member)
			TempVar member_addr = var_counter.next();
			ComputeAddressOp addr_op;
			addr_op.result = member_addr;
			addr_op.base = hidden_var_handle;
			addr_op.base_storage = ValueStorage::ContainsAddress;
			addr_op.total_member_offset = static_cast<int>(member.offset);
			addr_op.result_type_index = member.type_index;
			addr_op.result_size_bits = SizeInBits{64};  // Address is 64-bit pointer

			ir_.addInstruction(IrInstruction(IrOpcode::ComputeAddress, std::move(addr_op), binding_token));

				// Mark member_addr as holding a 64-bit address so IRConverter uses MOV (not LEA).
			setTempVarMetadata(member_addr,
							   TempVarMetadata::makeAddressOnly(TypeIndex{0, member.type_index.category()}, SizeInBits{static_cast<int>(member.size * 8)}, ValueCategory::LValue));

				// Declare the binding as a reference variable initialized with the address
			VariableDeclOp binding_var_decl;
			binding_var_decl.var_name = binding_id;
			binding_var_decl.local_id = binding_local_id;
			binding_var_decl.type_index = member.type_index;
			binding_var_decl.size_in_bits = SizeInBits{64};	// References are pointers (64-bit addresses)
			binding_var_decl.ref_qualifier = node.is_rvalue_reference()
												 ? CVReferenceQualifier::RValueReference
												 : CVReferenceQualifier::LValueReference;
			binding_var_decl.referenced_value_size_in_bits = SizeInBits{static_cast<int>(member.size * 8)};
			binding_var_decl.pointer_depth = PointerDepth{static_cast<int>(member.pointer_depth)};
			TypedValue init_val;
			init_val.setType(member.memberType());
			init_val.size_in_bits = SizeInBits{64};
			init_val.value = member_addr;
			init_val.storage = ValueStorage::ContainsAddress;
			init_val.type_index = member.type_index;
			binding_var_decl.initializer = init_val;

			ir_.addInstruction(IrInstruction(IrOpcode::VariableDecl, std::move(binding_var_decl), binding_token));
		} else {
				// For value bindings, load the member value (existing behavior)
				// First, generate a member access to load the value
			TempVar member_val = var_counter.next();
			MemberLoadOp load_op;
			load_op.result.setType(member.type_index.category());
			load_op.result.ir_type = toIrType(member.memberType());
			load_op.result.size_in_bits = SizeInBits{static_cast<int>(member_size_bits)};
			load_op.result.value = member_val;
			load_op.result.type_index = member.type_index;
			load_op.object = hidden_var_handle;
			load_op.member_name = member.name;
			load_op.offset = static_cast<int>(member.offset);
			load_op.struct_type_info = type_info;
			load_op.ref_qualifier = ((member.is_rvalue_reference() ? CVReferenceQualifier::RValueReference : ((member.is_reference()) ? CVReferenceQualifier::LValueReference : CVReferenceQualifier::None)));
			load_op.is_pointer_to_member = false;

			ir_.addInstruction(IrInstruction(IrOpcode::MemberAccess, std::move(load_op), binding_token));

				// Now, declare the binding variable with the member value as initializer
			VariableDeclOp binding_var_decl;
			binding_var_decl.var_name = binding_id;
			binding_var_decl.local_id = binding_local_id;
			binding_var_decl.type_index = member.type_index;
			binding_var_decl.size_in_bits = SizeInBits{static_cast<int>(member_size_bits)};
			binding_var_decl.pointer_depth = PointerDepth{static_cast<int>(member.pointer_depth)};
			TypedValue init_val2;
			init_val2.setType(member.memberType());
			init_val2.size_in_bits = SizeInBits{static_cast<int>(member_size_bits)};
			init_val2.value = member_val;
			init_val2.type_index = member.type_index;
			binding_var_decl.initializer = init_val2;

			ir_.addInstruction(IrInstruction(IrOpcode::VariableDecl, std::move(binding_var_decl), binding_token));
		}

		FLASH_LOG(Codegen, Debug, "visitStructuredBindingNode: Added binding '", binding_name, "' to symbol table");

		binding_idx++;
	}

	FLASH_LOG(Codegen, Debug, "visitStructuredBindingNode: Successfully created ", binding_idx, " bindings");
}
