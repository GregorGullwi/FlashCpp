#include <bit>
#include <cstring>
#include <limits>
#include <ranges>
#include <unordered_set>
#include <vector>

#include "Parser.h"
#include "ConstExprEvaluator.h"
#include "ConstExprEvalHelpers.h"
#include "BuiltinListInitNarrowing.h"
#include "CallNodeHelpers.h"
#include "DeclarationBuilder.h"
#include "FrontendContext.h"
#include "Parser_FunctionTypeHelpers.h"
#include "SemanticAnalysis.h"
#include "StringLiteralTokenUtils.h"
#include "TemplateArgumentMaterialization.h"
#include "TypeTraitEvaluator.h"

namespace ConstExpr {

EvaluationContext::EvaluationContext(const SymbolTable& symbol_table, Parser& parser_owner)
	: symbols(&symbol_table), parser(parser_owner) {}

EvaluationContext::EvaluationContext(const SymbolTable& symbol_table, SemanticAnalysis& sema_owner)
	: EvaluationContext(symbol_table, sema_owner.parser()) {}

SemanticAnalysis& EvaluationContext::semanticAnalysis() const {
	return parser.semanticAnalysis();
}

void EvaluationContext::normalizePendingSemanticRoots() const {
	semanticAnalysis().parserSemanticServices().normalizePendingSemanticRoots();
}

namespace {
constexpr std::string_view kStatementExecutedWithoutReturn = "Statement executed (not a return)";
constexpr std::string_view kBreakExecuted = "Break executed";
constexpr std::string_view kContinueExecuted = "Continue executed";
constexpr std::string_view kFunctionDidNotReturnValue = "Constexpr function did not return a value";
constexpr std::string_view kReturnStatementNoExpression = "Constexpr function return statement has no expression";
constexpr std::string_view kLambdaDidNotReturnValue = "Constexpr lambda did not return a value";

std::optional<TypeSpecifierNode> tryGetConstexprBoundExpressionType(const ASTNode& expr_node, EvaluationContext& context);

bool isUsablePublishedConstantOperandType(const std::optional<TypeSpecifierNode>& type) {
	return type.has_value() && type->type() != TypeCategory::Invalid && !isPlaceholderAutoType(type->type());
}

// Constant-expression queries never walk parser syntax for a type. When sema
// has not published a result yet, publish its own inferred type in the pinned
// SemanticExprInfo arena and read that result back. Untypable shapes fail
// closed instead of inventing a type or falling back to the parser walk.
std::optional<TypeSpecifierNode> publishedConstantOperandType(const ASTNode& expr, EvaluationContext& context) {
	std::optional<TypeSpecifierNode> published = context.semanticAnalysis().parserSemanticServices().getForwardingDeductionType(expr);
	if (isUsablePublishedConstantOperandType(published)) {
		return published;
	}
	context.semanticAnalysis().publishConstantOperandType(expr);
	published = context.semanticAnalysis().parserSemanticServices().getForwardingDeductionType(expr);
	return isUsablePublishedConstantOperandType(published) ? published : std::nullopt;
}

std::optional<TypeSpecifierNode> publishedConstantOverloadArgType(const ASTNode& expr, EvaluationContext& context) {
	std::optional<TypeSpecifierNode> published = context.semanticAnalysis().getOverloadResolutionArgType(expr);
	if (isUsablePublishedConstantOperandType(published)) {
		return published;
	}
	context.semanticAnalysis().publishConstantOperandType(expr);
	published = context.semanticAnalysis().getOverloadResolutionArgType(expr);
	return isUsablePublishedConstantOperandType(published) ? published : std::nullopt;
}

// Structural values publish the identity of the objects their pointer members
// designate. The declaration's own scope is used when the parse recorded one; a
// declaration reached through instantiation may not carry it, which fails closed.
EntityId publishDeclarationIdentity(const DeclarationNode& declaration) {
	const ScopeId scope = declaration.has_lexical_scope_id() ? declaration.lexical_scope_id() : ScopeId{};
	return publishVariableDeclarationIdentity(requireFrontendContext().declarationBuilder(), gSymbolTable, declaration, scope, OwnerId{},
		NamespaceObjectForm::Unspecified);
}

bool isStatementExecutedWithoutReturn(const EvalResult& result) {
	return !result.success() && result.error_message == kStatementExecutedWithoutReturn;
}

bool isBreakExecuted(const EvalResult& result) {
	return !result.success() && result.error_message == kBreakExecuted;
}

bool isContinueExecuted(const EvalResult& result) {
	return !result.success() && result.error_message == kContinueExecuted;
}

bool should_preserve_exact_type(const TypeSpecifierNode& type_spec) {
	return !isPlaceholderAutoType(type_spec.category());
}

std::string_view getConstexprReferenceBindingTargetName(const ASTNode& expr) {
	if (const IdentifierNode* identifier = tryGetIdentifier(expr)) {
		return identifier->name();
	}

	if (expr.is<ExpressionNode>()) {
		const ExpressionNode& expression = expr.as<ExpressionNode>();
		if (const auto* member_access = std::get_if<MemberAccessNode>(&expression)) {
			return member_access->member_name();
		}
	}

	return {};
}

struct SimpleConstexprTypeHelperPattern {
	std::string_view helper_name;
	std::string_view wrapper_template_name;
	TypeTraitKind trait_kind;
};

// Drop namespace qualifiers so helper-pattern matching can key off the helper's
// actual function name regardless of where it is declared.
std::string_view getUnqualifiedFunctionName(std::string_view qualified_name) {
	size_t qualifier_pos = qualified_name.rfind("::");
	return qualifier_pos == std::string_view::npos
		? qualified_name
		: qualified_name.substr(qualifier_pos + 2);
}

// Evaluate simple constexpr helper-template patterns such as
// __is_complete_or_unbounded(__type_identity<T>{}) by matching the helper name,
// unwrapping the wrapper type, and delegating to the shared type-trait evaluator.
std::optional<EvalResult> tryEvaluateSimpleConstexprTypeHelperCall(
	const CallExprNode& call_expr,
	std::string_view func_name,
	std::string_view qualified_name) {
	static constexpr SimpleConstexprTypeHelperPattern kPatterns[] = {
		{"__is_complete_or_unbounded", "__type_identity", TypeTraitKind::IsCompleteOrUnbounded},
	};

	const std::string_view lookup_name = getUnqualifiedFunctionName(
		qualified_name.empty() ? func_name : qualified_name);
	const SimpleConstexprTypeHelperPattern* matched_pattern = nullptr;
	for (const auto& pattern : kPatterns) {
		if (lookup_name == pattern.helper_name) {
			matched_pattern = &pattern;
			break;
		}
	}
	if (matched_pattern == nullptr) {
		return std::nullopt;
	}
	if (call_expr.arguments().size() != 1) {
		return std::nullopt;
	}

	const ASTNode& arg = call_expr.arguments()[0];
	if (!arg.is<ExpressionNode>()) {
		return std::nullopt;
	}

	const ExpressionNode& expr = arg.as<ExpressionNode>();
	if (!std::holds_alternative<ConstructorCallNode>(expr)) {
		return std::nullopt;
	}

	const ConstructorCallNode& ctor = std::get<ConstructorCallNode>(expr);
	const InitializerListNode* aggregate_initializer = ctor.aggregateInitializer();
	if (aggregate_initializer != nullptr ? !aggregate_initializer->initializers().empty() : !ctor.arguments().empty()) {
		return std::nullopt;
	}
	std::optional<TypeSpecifierNode> checked_type = tryExtractFirstTemplateTypeArgument(
		ctor.type_node(),
		ctor.type_node().token(),
		matched_pattern->wrapper_template_name);
	if (!checked_type.has_value()) {
		return std::nullopt;
	}

	const StructTypeInfo* struct_info = nullptr;
	if (checked_type->type_index().is_valid() && is_struct_type(checked_type->type())) {
		struct_info = getTypeInfo(checked_type->type_index()).getStructInfo();
	}

	TypeTraitResult trait = evaluateTypeTrait(matched_pattern->trait_kind, *checked_type, struct_info);
	if (!trait.success) {
		return std::nullopt;
	}
	return EvalResult::from_bool(trait.value);
}


std::optional<size_t> tryGetConstexprTypeAlignment(const TypeSpecifierNode& type_spec) {
	TypeSpecifierNode aligned_type = type_spec;
	if (type_spec.is_array()) {
		aligned_type.set_array_dimensions({});
		aligned_type.set_size_in_bits(getTypeSpecSizeBits(aligned_type));
	}

	// C++20 [expr.alignof]: a pointer or reference object is always a 64-bit
	// aligned entity on x64, whatever its pointee.  The parser-set
	// size_in_bits() describes the base type before declarator postfixes were
	// applied, so it must not win over the pointer shape.
	if (aligned_type.runtime_pointer_depth() > 0 ||
		aligned_type.reference_qualifier() != ReferenceQualifier::None) {
		return 8;
	}

	if (aligned_type.category() == TypeCategory::Struct) {
		const TypeIndex type_index = aligned_type.type_index();
		if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
			if (const StructTypeInfo* struct_info = type_info->getStructInfo()) {
				return struct_info->alignment;
			}
		}
		return std::nullopt;
	}

	// Prefer getTypeSpecSizeBits over the parser-set size_in_bits(): composed
	// pointer aliases such as Owner* store the 64-bit pointer size on the spec,
	// and unary * peels pointer_levels without always refreshing that field.
	const int size_bits = getTypeSpecSizeBits(aligned_type);
	if (size_bits <= 0) {
		return std::nullopt;
	}

	const size_t size_in_bytes = static_cast<size_t>(size_bits) / 8;
	return calculate_alignment_from_size(size_in_bytes, aligned_type.category());
}

std::optional<TypeSpecifierNode> tryGetConstexprSubscriptResultType(const TypeSpecifierNode& base_type) {
	TypeSpecifierNode result_type = base_type;
	result_type.set_reference_qualifier(ReferenceQualifier::None);
	if (base_type.has_ordered_declarator()) {
		while (!result_type.declarator_components().empty() &&
			(result_type.declarator_components().front().kind ==
				DeclaratorComponentKind::LValueReference ||
				result_type.declarator_components().front().kind ==
				DeclaratorComponentKind::RValueReference)) {
			result_type.remove_outermost_ordered_declarator_component();
		}
		if (result_type.declarator_components().empty()) {
			return std::nullopt;
		}
		const DeclaratorComponentKind outer_kind =
			result_type.declarator_components().front().kind;
		if (outer_kind != DeclaratorComponentKind::Pointer &&
			outer_kind != DeclaratorComponentKind::Array &&
			outer_kind != DeclaratorComponentKind::UnknownBoundArray) {
			return std::nullopt;
		}
		result_type.remove_outermost_ordered_declarator_component();
		result_type.set_size_in_bits(getTypeSpecSizeBits(result_type));
		return result_type;
	}

	if (base_type.is_array()) {
		const auto& dimensions = base_type.array_dimensions();
		if (dimensions.empty()) {
			return std::nullopt;
		}
		if (dimensions.size() == 1) {
			result_type.set_array(false);
		} else {
			std::vector<size_t> remaining_dimensions(dimensions.begin() + 1, dimensions.end());
			result_type.set_array_dimensions(remaining_dimensions);
		}
		result_type.set_size_in_bits(getTypeSpecSizeBits(result_type));
		return result_type;
	}

	if (base_type.is_pointer()) {
		result_type.remove_pointer_level();
		result_type.set_size_in_bits(getTypeSpecSizeBits(result_type));
		return result_type;
	}

	return std::nullopt;
}

std::optional<StringHandle> tryResolveConstexprMemberPointerTargetName(const ASTNode& member_pointer_node, EvaluationContext& context) {
	if (!member_pointer_node.is<ExpressionNode>()) {
		return std::nullopt;
	}

	const ExpressionNode& member_pointer_expr = member_pointer_node.as<ExpressionNode>();
	if (const auto* qualified_id = std::get_if<QualifiedIdentifierNode>(&member_pointer_expr)) {
		if (auto member_target = tryResolveMemberPointerTarget(*qualified_id)) {
			return member_target->member_name;
		}
		return std::nullopt;
	}

	if (const auto* unary = std::get_if<UnaryOperatorNode>(&member_pointer_expr)) {
		if (unary->op() == "&") {
			return tryResolveConstexprMemberPointerTargetName(unary->get_operand(), context);
		}
		return std::nullopt;
	}

	if (const auto* identifier = std::get_if<IdentifierNode>(&member_pointer_expr)) {
		if (context.local_bindings) {
			auto local_it = context.local_bindings->find(identifier->name());
			if (local_it != context.local_bindings->end() && local_it->second.member_pointer_member.isValid()) {
				return local_it->second.member_pointer_member;
			}
		}

		auto tryResolveFromSymbols =
			[&](const SymbolTable* symbols) -> std::optional<StringHandle> {
			if (!symbols) {
				return std::nullopt;
			}

			auto symbol = symbols->lookup(identifier->name());
			if (!symbol.has_value() || !symbol->is<VariableDeclarationNode>()) {
				return std::nullopt;
			}

			const auto& var_decl = symbol->as<VariableDeclarationNode>();
			if (!var_decl.initializer().has_value()) {
				return std::nullopt;
			}

			return tryResolveConstexprMemberPointerTargetName(*var_decl.initializer(), context);
		};

		if (auto member_name = tryResolveFromSymbols(context.symbols); member_name.has_value()) {
			return member_name;
		}
		return tryResolveFromSymbols(context.global_symbols);
	}

	return std::nullopt;
}

std::optional<TypeSpecifierNode> tryGetConstexprPointerToMemberAccessType(
	const PointerToMemberAccessNode& member_access,
	EvaluationContext& context) {
	auto object_type_opt = tryGetConstexprBoundExpressionType(member_access.object(), context);
	if (!object_type_opt.has_value()) {
		object_type_opt = Evaluator::tryQueryExpressionType(member_access.object(), context);
	}
	if (!object_type_opt.has_value()) {
		return std::nullopt;
	}

	TypeSpecifierNode object_type = *object_type_opt;
	if (member_access.is_arrow()) {
		if (object_type.pointer_levels().empty()) {
			return std::nullopt;
		}
		object_type.remove_pointer_level();
	}

	if (!is_struct_type(object_type.category())) {
		return std::nullopt;
	}

	TypeIndex struct_type_index = object_type.type_index();
	if (!struct_type_index.is_valid()) {
		return std::nullopt;
	}

	auto member_name = tryResolveConstexprMemberPointerTargetName(member_access.member_pointer(), context);
	if (!member_name.has_value()) {
		return std::nullopt;
	}

	auto member_result = FlashCpp::gLazyMemberResolver.resolve(struct_type_index, *member_name);
	if (!member_result) {
		return std::nullopt;
	}

	TypeSpecifierNode member_type(
		member_result.member->memberType(),
		TypeQualifier::None,
		member_result.member->size * 8,
		Token{},
		CVQualifier::None);
	member_type.set_type_index(member_result.member->type_index);
	if (member_result.member->pointee_array_declarator) {
		// C++20 [dcl.ptr]/1: the bounds belong to the pointee; the member
		// object is a scalar pointer.
		member_type.set_pointee_array_declarator(true);
		if (!member_result.member->array_dimensions.empty()) {
			member_type.set_pointee_array_dimensions(member_result.member->array_dimensions);
		}
	} else if (member_result.member->is_array) {
		member_type.set_array_dimensions(member_result.member->array_dimensions);
	}
	if (member_result.member->pointer_depth > 0) {
		member_type.add_pointer_levels(member_result.member->pointer_depth);
	}
	if (member_result.member->reference_qualifier != ReferenceQualifier::None) {
		member_type.set_reference_qualifier(member_result.member->reference_qualifier);
	}
	return member_type;
}

// Try to infer an expression type from active constexpr local bindings before
// falling back to the parser's broader expression-type machinery. This keeps
// sizeof/alignof working inside bound constexpr function evaluation where the
// parser may not be able to resolve local variables from the current scope.
std::optional<TypeSpecifierNode> tryGetConstexprBoundExpressionType(const ASTNode& expr_node, EvaluationContext& context) {
	if (!expr_node.is<ExpressionNode>()) {
		return std::nullopt;
	}

	const ExpressionNode& expr = expr_node.as<ExpressionNode>();
	auto tryParserFallbackForType = [&](std::optional<TypeSpecifierNode> type_opt, const ASTNode& fallback_expr) {
		if (!type_opt.has_value()) {
			type_opt = Evaluator::tryQueryExpressionType(fallback_expr, context);
		}
		return type_opt;
	};
	auto tryGetTypeWithFallback = [&](const ASTNode& source_expr) {
		return tryParserFallbackForType(
			tryGetConstexprBoundExpressionType(source_expr, context),
			source_expr);
	};

	if (std::holds_alternative<IdentifierNode>(expr)) {
		const IdentifierNode& identifier = std::get<IdentifierNode>(expr);
		if (context.local_bindings) {
			auto binding_it = context.local_bindings->find(identifier.name());
			if (binding_it != context.local_bindings->end() && binding_it->second.exact_type.has_value()) {
				return binding_it->second.exact_type;
			}
		}
		if (context.symbols) {
			std::optional<ASTNode> symbol = context.symbols->lookup(identifier.name());
			if (!symbol.has_value() && context.global_symbols) {
				symbol = context.global_symbols->lookup(identifier.name());
			}
			if (symbol.has_value()) {
				if (const DeclarationNode* declaration = get_decl_from_symbol(*symbol)) {
					const ASTNode& type_node = declaration->type_node();
					if (type_node.is<TypeSpecifierNode>() &&
						type_node.as<TypeSpecifierNode>().has_ordered_declarator()) {
						return type_node.as<TypeSpecifierNode>();
					}
				}
			}
		}
		return tryParserFallbackForType(std::nullopt, expr_node);
	}

	if (std::holds_alternative<BinaryOperatorNode>(expr)) {
		// Sema owns binary result types: comma is the RHS type and assignment is
		// the LHS type, neither of which can be derived from the operand common
		// type. Only parser-only shapes without a validated published result use
		// the walk below.
		const std::optional<CanonicalTypeId> published_type_id = context.semanticAnalysis().getPublishedExpressionTypeId(expr_node);
		if (published_type_id.has_value()) {
			return materializeCanonicalTypeSpecifier(context.semanticAnalysis().typeContext().get(*published_type_id));
		}
		const auto& binary = std::get<BinaryOperatorNode>(expr);
		TokenKind op_kind = binary.get_token().kind();
		if (op_kind == tok::Equal || op_kind == tok::NotEqual ||
			op_kind == tok::Less || op_kind == tok::Greater ||
			op_kind == tok::LessEq || op_kind == tok::GreaterEq ||
			op_kind == tok::LogicalAnd || op_kind == tok::LogicalOr) {
			return TypeSpecifierNode(TypeCategory::Bool, TypeQualifier::None, 8, Token{}, CVQualifier::None);
		}

		auto lhs_type_opt = tryGetTypeWithFallback(binary.get_lhs());
		auto rhs_type_opt = tryGetTypeWithFallback(binary.get_rhs());
		if (lhs_type_opt.has_value() && rhs_type_opt.has_value() && lhs_type_opt->type() == rhs_type_opt->type()) {
			return *lhs_type_opt;
		}
		if (lhs_type_opt.has_value()) {
			return *lhs_type_opt;
		}
		return std::nullopt;
	}

	if (std::holds_alternative<UnaryOperatorNode>(expr)) {
		const auto& unary = std::get<UnaryOperatorNode>(expr);
		auto operand_type_opt = tryGetConstexprBoundExpressionType(unary.get_operand(), context);
		if (!operand_type_opt.has_value()) {
			return std::nullopt;
		}

		TypeSpecifierNode operand_type = *operand_type_opt;
		if (unary.op() == "*") {
			if (operand_type.has_ordered_declarator()) {
				const std::span<const DeclaratorComponent> components =
					operand_type.declarator_components();
				if (components.empty() ||
					components.front().kind != DeclaratorComponentKind::Pointer) {
					return std::nullopt;
				}
				operand_type.remove_outermost_ordered_declarator_component();
				if (const int pointee_size_bits = getTypeSpecSizeBits(operand_type);
					pointee_size_bits > 0) {
					operand_type.set_size_in_bits(pointee_size_bits);
				}
				return operand_type;
			}
			// C++20 [dcl.ptr]/1: when the pointer declarator binds array
			// suffixes inside the pointer (T (*p)[N]), the dereference yields
			// the complete array object, so the bounds become ordinary array
			// dimensions on the result ([expr.unary.op]/1).
			const bool deref_yields_array_object =
				operand_type.has_pointee_array_declarator() &&
				!operand_type.array_dimensions().empty();
			if (operand_type.pointer_levels().size() > 0) {
				operand_type.remove_pointer_level();
			}
			if (deref_yields_array_object) {
				const std::vector<size_t> pointee_dims(
					operand_type.array_dimensions().begin(),
					operand_type.array_dimensions().end());
				operand_type.set_array_dimensions(pointee_dims);
				operand_type.set_pointee_array_declarator(false);
			}
			if (const int pointee_size_bits = getTypeSpecSizeBits(operand_type);
				pointee_size_bits > 0) {
				operand_type.set_size_in_bits(pointee_size_bits);
			}
			return operand_type;
		}
		if (unary.op() == "&") {
			if (operand_type.has_ordered_declarator()) {
				operand_type.prepend_ordered_declarator_component(
					DeclaratorComponent::pointer(CVQualifier::None));
				return operand_type;
			}
			operand_type.add_pointer_level();
			return operand_type;
		}
		return operand_type;
	}

	if (std::holds_alternative<MemberAccessNode>(expr)) {
		const auto& member_access = std::get<MemberAccessNode>(expr);
		auto object_type_opt = tryGetTypeWithFallback(member_access.object());
		if (!object_type_opt.has_value() || !is_struct_type(object_type_opt->category())) {
			return std::nullopt;
		}

		TypeIndex struct_type_index = object_type_opt->type_index();
		if (!struct_type_index.is_valid()) {
			return std::nullopt;
		}

		auto member_result = FlashCpp::gLazyMemberResolver.resolve(
			struct_type_index,
			StringTable::getOrInternStringHandle(std::string(member_access.member_name())));
		if (!member_result) {
			return std::nullopt;
		}
		// Canonical member identity is authoritative, including interleaved
		// pointer/array declarators whose flat projection cannot describe the
		// element shape. Legacy members without a published TypeId keep the
		// flat reconstruction below.
		if (member_result.member->canonical_type_id) {
			return typeSpecifierFromStructMemberProjection(*member_result.member);
		}

		TypeSpecifierNode member_type(
			member_result.member->memberType(),
			TypeQualifier::None,
			member_result.member->size * 8,
			Token{},
			CVQualifier::None);
		member_type.set_type_index(member_result.member->type_index);
		if (member_result.member->pointee_array_declarator) {
			// C++20 [dcl.ptr]/1: the bounds belong to the pointee; the member
			// object is a scalar pointer.
			member_type.set_pointee_array_declarator(true);
			if (!member_result.member->array_dimensions.empty()) {
				member_type.set_pointee_array_dimensions(member_result.member->array_dimensions);
			}
		} else if (member_result.member->is_array) {
			member_type.set_array_dimensions(member_result.member->array_dimensions);
		}
		if (member_result.member->pointer_depth > 0) {
			member_type.add_pointer_levels(member_result.member->pointer_depth);
		}
		if (member_result.member->reference_qualifier != ReferenceQualifier::None) {
			member_type.set_reference_qualifier(member_result.member->reference_qualifier);
		}
		return member_type;
	}

	if (std::holds_alternative<PointerToMemberAccessNode>(expr)) {
		return tryGetConstexprPointerToMemberAccessType(
			std::get<PointerToMemberAccessNode>(expr),
			context);
	}

	if (std::holds_alternative<ArraySubscriptNode>(expr)) {
		const auto& array_subscript = std::get<ArraySubscriptNode>(expr);
		auto base_type_opt = tryGetTypeWithFallback(array_subscript.array_expr());
		if (!base_type_opt.has_value()) {
			return std::nullopt;
		}
		return tryGetConstexprSubscriptResultType(*base_type_opt);
	}

	if (std::holds_alternative<TernaryOperatorNode>(expr)) {
		const auto& ternary = std::get<TernaryOperatorNode>(expr);
		auto true_type_opt = tryGetConstexprBoundExpressionType(ternary.true_expr(), context);
		auto false_type_opt = tryGetConstexprBoundExpressionType(ternary.false_expr(), context);
		if (true_type_opt.has_value() && false_type_opt.has_value() && true_type_opt->type() == false_type_opt->type()) {
			return *true_type_opt;
		}
		return std::nullopt;
	}

	if (std::holds_alternative<StaticCastNode>(expr)) {
		const auto& cast = std::get<StaticCastNode>(expr);
		return cast.target_type();
	}

	return std::nullopt;
}

std::optional<TypeSpecifierNode> tryGetConstexprExpressionTypeForTypeTraits(const ASTNode& expr_node, EvaluationContext& context) {
	if (auto expr_type_opt = tryGetConstexprBoundExpressionType(expr_node, context); expr_type_opt.has_value()) {
		return expr_type_opt;
	}
	return Evaluator::tryQueryExpressionType(expr_node, context);
}

void maybe_set_exact_type(EvalResult& result, const TypeSpecifierNode& type_spec) {
	if (should_preserve_exact_type(type_spec)) {
		result.set_exact_type(type_spec);
	}
}

void maybe_set_exact_type_from_declaration(EvalResult& result, const DeclarationNode& decl) {
	if (decl.is_array()) {
		return;
	}

	maybe_set_exact_type(result, decl.type_specifier_node());
}

void maybe_set_exact_type_from_initializer(EvalResult& result, const ASTNode& initializer, EvaluationContext& context) {
	auto init_type = Evaluator::tryQueryExpressionType(initializer, context);
	if (init_type.has_value()) {
		maybe_set_exact_type(result, *init_type);
	}
}

void maybe_set_binding_result_exact_type(EvalResult& result, const DeclarationNode& decl, const ASTNode* initializer, EvaluationContext& context) {
	{
		const auto& type_spec = decl.type_specifier_node();
		if (should_preserve_exact_type(type_spec)) {
			result.set_exact_type(type_spec);
			return;
		}
	}

	if (initializer) {
		maybe_set_exact_type_from_initializer(result, *initializer, context);
	}
}

// Apply the target unsigned type's modulo-2^N truncation when constexpr evaluation
// stores or binds a scalar value into a known unsigned destination type. This keeps
// compile-time results aligned with runtime initialization/codegen behavior.
void apply_uint_init_narrowing(EvalResult& result) {
	if (!result.exact_type.has_value() ||
		result.is_array ||
		result.object_type_index.is_valid() ||
		result.pointer_to_var.isValid() ||
		std::holds_alternative<double>(result.value)) {
		return;
	}

	const TypeSpecifierNode type_spec = *result.exact_type;
	if (!isUnsignedIntegralType(type_spec.category())) {
		return;
	}

	const int size_bits = getTypeSpecSizeBits(type_spec);
	if (size_bits <= 0 || size_bits >= 64) {
		return;
	}

	const unsigned long long mask = (1ULL << size_bits) - 1ULL;
	result = EvalResult::from_uint(result.as_uint_raw() & mask);
	result.set_exact_type(type_spec);
}

std::optional<EvalResult> try_decay_array_initializer_to_pointer(const EvalResult& init_result, const ASTNode& init_expr,
	const TypeSpecifierNode& decl_type_spec, std::string_view var_name) {
	if (decl_type_spec.runtime_pointer_depth() == 0 || !init_result.is_array) {
		return std::nullopt;
	}

	StringHandle origin = init_result.array_origin_var;
	if (!origin.isValid()) {
		const std::string_view origin_name = getIdentifierNameFromAstNode(init_expr);
		if (!origin_name.empty()) {
			origin = StringTable::getOrInternStringHandle(origin_name);
		}
	}
	if (!origin.isValid() && !var_name.empty() && init_expr.is<ExpressionNode>() &&
		std::holds_alternative<StringLiteralNode>(init_expr.as<ExpressionNode>())) {
		origin = StringTable::getOrInternStringHandle(var_name);
	}
	if (!origin.isValid()) {
		return EvalResult::error("Constexpr array-to-pointer decay failed: could not resolve array origin for pointer initializer");
	}

	EvalResult decayed_ptr = EvalResult::from_pointer(origin, 0);
	decayed_ptr.source_declaration = init_result.source_declaration;
	if (!init_result.array_elements.empty()) {
		decayed_ptr.pointer_value_snapshot = init_result.array_elements;
	} else if (!init_result.array_values.empty()) {
		decayed_ptr.pointer_value_snapshot.reserve(init_result.array_values.size());
		for (int64_t value : init_result.array_values) {
			decayed_ptr.pointer_value_snapshot.push_back(EvalResult::from_int(value));
		}
	}
	return decayed_ptr;
}

const TemplateTypeArg* findTemplateValueParameterBindingCompatibility(
	StringHandle param_name_handle,
	const EvaluationContext& context) {
	if (!param_name_handle.isValid()) {
		return nullptr;
	}

	const std::string_view param_name = StringTable::getStringView(param_name_handle);
	for (size_t i = 0; i < context.template_param_names.size() && i < context.template_args.size(); ++i) {
		if (context.template_param_names[i] == param_name) {
			return &context.template_args[i];
		}
	}
	return nullptr;
}

const TemplateTypeArg* findTemplateValueParameterBindingImpl(StringHandle param_name_handle, const EvaluationContext& context) {
	if (!param_name_handle.isValid()) {
		return nullptr;
	}
	if (const TemplateTypeArg* env_arg = context.template_environment.findOne(param_name_handle)) {
		return env_arg;
	}
	return findTemplateValueParameterBindingCompatibility(param_name_handle, context);
}

// Walk the template-environment chain and return the first matching pack binding.
// Returns nullptr when no pack with the requested name exists in the chain.
const TemplateBinding* findTemplatePackBinding(
	StringHandle pack_name_handle,
	const TemplateEnvironment& environment) {
	for (const TemplateBinding& binding : environment.bindings) {
		if (binding.name == pack_name_handle && binding.is_pack) {
			return &binding;
		}
	}
	if (environment.parent != nullptr) {
		return findTemplatePackBinding(pack_name_handle, *environment.parent);
	}
	return nullptr;
}

// Resolve sizeof...(Pack) count from constexpr evaluation context in priority order:
// 1) explicit template-environment pack binding, 2) parser pack-size registries,
// 3) compatibility fallback from template_param_names/template_args.
std::optional<size_t> resolveSizeofPackCount(
	std::string_view pack_name,
	const EvaluationContext& context) {
	if (pack_name.empty()) {
		return std::nullopt;
	}
	Parser& parser = context.parser;

	StringHandle pack_name_handle = StringTable::getOrInternStringHandle(pack_name);
	if (const TemplateBinding* pack_binding =
			findTemplatePackBinding(pack_name_handle, context.template_environment);
		pack_binding != nullptr) {
		// Some template environments represent a pack as a single pack-typed placeholder arg.
		// In that shape, args.size()==1 is not the concrete expansion cardinality, so prefer
		// parser-side pack-size registries when available.
		if (pack_binding->args.size() == 1 &&
			pack_binding->args.front().is_pack) {
			if (auto parser_pack_size = parser.resolveSizeofPackCount(pack_name)) {
				return *parser_pack_size;
			}
		}
		return pack_binding->args.size();
	}

	if (auto parser_pack_size = parser.resolveSizeofPackCount(pack_name)) {
		return *parser_pack_size;
	}

	for (size_t i = 0; i < context.template_param_names.size(); ++i) {
		if (context.template_param_names[i] != pack_name) {
			continue;
		}
		const size_t required_after = context.template_param_names.size() - (i + 1);
		if (context.template_args.size() < i + required_after) {
			return std::nullopt;
		}
		return context.template_args.size() - i - required_after;
	}

	return std::nullopt;
}

const StructTypeInfo* structuralClassStructInfo(TypeIndex type_index);

EvalResult evalResultFromStructuralValue(
	const FlashCpp::StructuralClassValue& structural_value) {
	const auto decode_scalar = [](const FlashCpp::NonTypeValueIdentity& scalar) -> EvalResult {
		if (scalar.kind == FlashCpp::NonTypeValueIdentityKind::Floating) {
			if (scalar.valueTypeCategory() == TypeCategory::Float) {
				const uint32_t bits = static_cast<uint32_t>(scalar.value);
				float float_value = 0.0f;
				std::memcpy(&float_value, &bits, sizeof(float_value));
				return EvalResult::from_double(static_cast<double>(float_value));
			}
			return EvalResult::from_double(
				std::bit_cast<double>(static_cast<uint64_t>(scalar.value)));
		}
		if (scalar.valueTypeCategory() == TypeCategory::Bool) {
			return EvalResult::from_bool(scalar.value != 0);
		}
		if (is_unsigned_integer_type(scalar.valueTypeCategory())) {
			return EvalResult::from_uint(static_cast<unsigned long long>(scalar.value));
		}
		return EvalResult::from_int(scalar.value);
	};
	const auto attach_scalar_type = [](EvalResult& result, const FlashCpp::NonTypeValueIdentity& scalar) {
		const TypeIndex scalar_type = scalar.value_type_index;
		if (!scalar_type.is_valid()) {
			return;
		}
		const TypeInfo* scalar_type_info = tryGetTypeInfo(scalar_type);
		const int size_bits = scalar_type_info
			? scalar_type_info->sizeInBits().value
			: get_type_size_bits(scalar_type.category());
		result.set_exact_type(TypeSpecifierNode(
			scalar_type, TypeQualifier::None, SizeInBits{size_bits}, Token{}, CVQualifier::None));
	};
	if (structural_value.is_array) {
		EvalResult result = EvalResult::from_int(0);
		result.is_array = true;
		result.array_elements.reserve(structural_value.members.size());
		std::vector<int64_t> array_values;
		bool all_scalar = true;
		for (const FlashCpp::StructuralClassValueMember& member : structural_value.members) {
			EvalResult element_result;
			if (member.nested_value != nullptr) {
				element_result = evalResultFromStructuralValue(*member.nested_value);
			} else if (member.scalar_value.kind == FlashCpp::NonTypeValueIdentityKind::Nullptr) {
				element_result = EvalResult::from_int(0);
				TypeSpecifierNode element_type(structural_value.type_index, 0, Token{}, CVQualifier::None, ReferenceQualifier::None);
				element_type.add_pointer_levels(structural_value.array_element_pointer_depth);
				element_result.set_exact_type(element_type);
			} else if (member.scalar_value.kind == FlashCpp::NonTypeValueIdentityKind::MemberPointer && member.scalar_value.member_name.isValid()) {
				element_result = EvalResult::from_int(member.scalar_value.value);
				element_result.member_pointer_member = member.scalar_value.member_name;
				TypeSpecifierNode element_type(structural_value.type_index, 0, Token{}, CVQualifier::None, ReferenceQualifier::None);
				element_type.add_pointer_levels(structural_value.array_element_pointer_depth);
				element_result.set_exact_type(element_type);
			} else {
				element_result = decode_scalar(member.scalar_value);
				attach_scalar_type(element_result, member.scalar_value);
			}
			if (!element_result.success()) {
				return element_result;
			}
			if (element_result.is_array || element_result.object_type_index.is_valid() ||
				std::holds_alternative<double>(element_result.value)) {
				all_scalar = false;
			} else {
				array_values.push_back(element_result.as_int());
			}
			result.array_elements.push_back(std::move(element_result));
		}
		if (all_scalar) {
			result.array_values = std::move(array_values);
		}
		return result;
	}
	EvalResult result = EvalResult::from_int(0);
	result.object_type_index = structural_value.type_index;
	result.object_base_values.reserve(structural_value.base_values.size());
	for (const FlashCpp::StructuralClassValue* base_value : structural_value.base_values) {
		if (base_value == nullptr) {
			return EvalResult::error("Structural class value has a null base subobject");
		}
		EvalResult base_result = evalResultFromStructuralValue(*base_value);
		if (!base_result.success()) {
			return base_result;
		}
		result.object_base_values.push_back(std::move(base_result));
	}
	const StructTypeInfo* struct_info = structuralClassStructInfo(structural_value.type_index);
	for (const FlashCpp::StructuralClassValueMember& member : structural_value.members) {
		EvalResult member_result;
		const StructMember* field = struct_info != nullptr ? struct_info->findMember(member.name) : nullptr;
		if (member.nested_value != nullptr) {
			member_result = evalResultFromStructuralValue(*member.nested_value);
		} else if (member.scalar_value.kind == FlashCpp::NonTypeValueIdentityKind::Nullptr) {
			member_result = EvalResult::from_int(0);
			if (field != nullptr && field->canonical_type_id) {
				member_result.set_exact_type(typeSpecifierFromStructMemberProjection(*field));
			} else {
				attach_scalar_type(member_result, member.scalar_value);
			}
		} else if (member.scalar_value.kind == FlashCpp::NonTypeValueIdentityKind::MemberPointer && member.scalar_value.member_name.isValid()) {
			member_result = EvalResult::from_int(member.scalar_value.value);
			member_result.member_pointer_member = member.scalar_value.member_name;
			if (field != nullptr && field->canonical_type_id) {
				member_result.set_exact_type(typeSpecifierFromStructMemberProjection(*field));
			} else {
				attach_scalar_type(member_result, member.scalar_value);
			}
		} else {
			member_result = decode_scalar(member.scalar_value);
			attach_scalar_type(member_result, member.scalar_value);
		}
		result.object_member_bindings[StringTable::getStringView(member.name)] = std::move(member_result);
	}
	for (const FlashCpp::StructuralUnionSelection& selection : structural_value.union_selections) {
		if (!selection.hasActiveVariant()) {
			continue;
		}
		if (struct_info == nullptr || selection.active_variant >= struct_info->members.size()) {
			return EvalResult::error("Structural class value has an invalid union selection");
		}
		const StringHandle active_name = struct_info->members[selection.active_variant].getName();
		if (!active_name.isValid()) {
			return EvalResult::error("Structural class value selects a padding union member");
		}
		auto binding = result.object_member_bindings.find(StringTable::getStringView(active_name));
		if (binding == result.object_member_bindings.end()) {
			return EvalResult::error("Structural class value omits its active union member");
		}
		binding->second.is_active_union_member = true;
	}
	return result;
}

const StructTypeInfo* structuralClassStructInfo(TypeIndex type_index) {
	const TypeInfo* type_info = tryGetTypeInfo(type_index);
	return type_info ? type_info->getStructInfo() : nullptr;
}

// A struct variant of a union group can be activated by writing one of its own
// members (`holder.variant.field = value`) without an assignment to the enclosing
// union member. The nested object then holds initialized members while the
// group's direct activity still names its default variant. Compose the two
// carriers here: an initialized nested object owns the outer group's active
// variant. Indeterminate bindings carry no value, so a default-selected struct
// variant cannot claim activity from stored bits or from a spelling.
bool hasInitializedObjectMember(const EvalResult& object) {
	for (const auto& entry : object.object_member_bindings) {
		if (!entry.second.is_indeterminate) {
			return true;
		}
	}
	return false;
}

// C++20 [class.bit]: a bit-field value keeps only its declared width, and a
// signed field is interpreted in two's complement. Store the converted value so
// structural equality and canonical import agree even when the enclosing list
// used an out-of-range spelling.
int64_t normalizeStructuralBitfieldScalar(const StructMember& member_info, int64_t value) {
	if (!member_info.bitfield_width.has_value()) {
		return value;
	}
	const size_t width = *member_info.bitfield_width;
	if (width == 0 || width > 64) {
		return value;
	}
	TypeCategory category = member_info.memberType();
	if (category == TypeCategory::Enum) {
		if (const TypeInfo* type_info = tryGetTypeInfo(member_info.type_index)) {
			if (const EnumTypeInfo* enum_info = type_info->getEnumInfo()) {
				category = enum_info->underlying_type;
			}
		}
	}
	return static_cast<int64_t>(
		normalizeIntegralImmediateValue(static_cast<uint64_t>(value), category, static_cast<int>(width)));
}

std::optional<FlashCpp::NonTypeValueIdentity> makeStructuralClassValueIdentityImpl(
	const EvalResult& result);

std::optional<FlashCpp::StructuralClassValue*> makeStructuralArrayValueIdentityImpl(
	const EvalResult& result, TypeIndex element_type, std::span<const size_t> dimensions, uint8_t element_pointer_depth) {
	if (!result.is_array || dimensions.empty() || dimensions.front() == 0 ||
		result.array_elements.size() != dimensions.front()) {
		return std::nullopt;
	}
	SizeInBits element_bits{get_type_size_bits(element_type.category())};
	if (const TypeInfo* type_info = tryGetTypeInfo(element_type)) {
		const SizeInBits declared_size = type_info->sizeInBits();
		if (declared_size.is_set()) {
			element_bits = declared_size;
		}
	}
	const TypeSpecifierNode element_spec(
		element_type, TypeQualifier::None, element_bits, Token{}, CVQualifier::None);
	FlashCpp::StructuralClassValue& array_value = FlashCpp::gStructuralClassValues.emplace_back();
	array_value.is_array = true;
	array_value.type_index = element_type;
	array_value.array_element_pointer_depth = element_pointer_depth;
	array_value.members.reserve(result.array_elements.size());
	for (const EvalResult& element : result.array_elements) {
		FlashCpp::StructuralClassValueMember member;
		if (dimensions.size() > 1) {
			if (!element.is_array) {
				return std::nullopt;
			}
			const auto nested = makeStructuralArrayValueIdentityImpl(element, element_type, dimensions.subspan(1), element_pointer_depth);
			if (!nested.has_value()) {
				return std::nullopt;
			}
			member.nested_value = *nested;
		} else if (!element.is_array && element.object_type_index.is_valid()) {
			const auto nested = makeStructuralClassValueIdentityImpl(element);
			if (!nested.has_value() || nested->structural_value == nullptr) {
				return std::nullopt;
			}
			member.nested_value = nested->structural_value;
		} else if (element.is_array) {
			return std::nullopt;
		} else {
			const TypeCategory declared_category = element_type.category();
			const bool pointer_like = element_pointer_depth > 0 || declared_category == TypeCategory::FunctionPointer ||
				declared_category == TypeCategory::MemberObjectPointer ||
				declared_category == TypeCategory::MemberFunctionPointer;
			if (pointer_like) {
				if (element.member_pointer_member.isValid()) {
					member.scalar_value = FlashCpp::NonTypeValueIdentity::makeMemberPointer(element_type, element.member_pointer_member, element.as_int(), {});
				} else {
					const bool is_null = !element.is_indeterminate && !element.pointer_to_var.isValid() &&
						!element.member_pointer_member.isValid() &&
						(element.is_null_member_pointer || element.as_int() == 0);
					if (is_null) {
						member.scalar_value = FlashCpp::NonTypeValueIdentity::makeNullptr(element_type);
					} else if (declared_category == TypeCategory::FunctionPointer && element.pointer_to_var.isValid()) {
						const std::optional<ASTNode> symbol =
							gSymbolTable.lookup(StringTable::getStringView(element.pointer_to_var));
						if (!symbol.has_value() || !symbol->is<FunctionDeclarationNode>()) {
							return std::nullopt;
						}
						const FunctionDeclarationNode& target = symbol->as<FunctionDeclarationNode>();
						FlashCpp::NonTypeValueIdentity identity = FlashCpp::NonTypeValueIdentity::makeFunctionPointer(
							element_type, element.pointer_to_var, target.entity_id());
						identity.canonical_function_type = tryImportCanonicalTargetFunctionType(
							requireFrontendContext().canonicalTypes(), target).value_or(TypeId{});
						member.scalar_value = identity;
					} else if (element.pointer_to_var.isValid() && element.source_declaration != nullptr) {
						const EntityId target = publishDeclarationIdentity(element.source_declaration->declaration());
						if (!target) {
							return std::nullopt;
						}
						member.scalar_value = FlashCpp::NonTypeValueIdentity::makeObjectPointer(
							element_type, element.pointer_to_var, element.pointer_offset, target);
					} else {
						return std::nullopt;
					}
				}
			} else {
				EvalResult converted = Evaluator::convertEvalResultToTargetType(
					element_spec, element, "Unsupported array element type in structural value");
				if (!converted.success()) {
					return std::nullopt;
				}
				TypeCategory category = converted.exact_type.has_value()
					? converted.exact_type->category()
					: declared_category;
				TypeIndex value_type = converted.exact_type.has_value()
					? converted.exact_type->type_index().withCategory(category)
					: element_type;
				if (std::holds_alternative<double>(converted.value)) {
					member.scalar_value = FlashCpp::NonTypeValueIdentity::makeFloating(
						std::get<double>(converted.value), value_type);
				} else {
					member.scalar_value = FlashCpp::NonTypeValueIdentity::makeConcrete(converted.as_int(), value_type);
				}
			}
		}
		array_value.members.push_back(std::move(member));
	}
	return &array_value;
}

std::optional<FlashCpp::NonTypeValueIdentity> makeStructuralClassValueIdentityImpl(
	const EvalResult& result) {
	if (!result.object_type_index.is_valid()) {
		return std::nullopt;
	}
	const StructTypeInfo* struct_info = structuralClassStructInfo(result.object_type_index);
	if (!struct_info || result.object_base_values.size() != struct_info->base_classes.size()) {
		return std::nullopt;
	}

	FlashCpp::StructuralClassValue& structural_value =
		FlashCpp::gStructuralClassValues.emplace_back();
	structural_value.type_index = result.object_type_index;
	structural_value.base_values.reserve(result.object_base_values.size());
	for (const EvalResult& base_result : result.object_base_values) {
		std::optional<FlashCpp::NonTypeValueIdentity> base_identity =
			makeStructuralClassValueIdentityImpl(base_result);
		if (!base_identity.has_value() || base_identity->structural_value == nullptr) {
			return std::nullopt;
		}
		structural_value.base_values.push_back(base_identity->structural_value);
	}
	structural_value.members.reserve(struct_info->members.size());
	const auto append_member = [&](const StructMember& member_info) -> bool {
		if (member_info.isUnnamedOrZeroWidthBitfield()) {
			return true;
		}
		const std::string_view member_name = StringTable::getStringView(member_info.getName());
		auto member_it = result.object_member_bindings.find(member_name);
		if (member_it == result.object_member_bindings.end()) {
			return false;
		}
		const EvalResult& member_result = member_it->second;
		if (member_info.is_array != member_result.is_array) {
			return false;
		}
		FlashCpp::StructuralClassValueMember member;
		member.name = member_info.getName();
		if (member_result.is_array) {
			if (!member_info.is_array || member_info.array_dimensions.empty()) {
				return false;
			}
			const auto array_value =
				makeStructuralArrayValueIdentityImpl(member_result, member_info.type_index, member_info.array_dimensions,
					static_cast<uint8_t>(member_info.pointer_depth));
			if (!array_value.has_value()) {
				return false;
			}
			member.nested_value = *array_value;
		} else if (member_result.object_type_index.is_valid()) {
			std::optional<FlashCpp::NonTypeValueIdentity> nested_identity =
				makeStructuralClassValueIdentityImpl(member_result);
			if (!nested_identity.has_value() || nested_identity->structural_value == nullptr) {
				return false;
			}
			member.nested_value = nested_identity->structural_value;
		} else {
			const TypeCategory declared_category = member_info.memberType();
			const bool pointer_like = member_info.pointer_depth > 0 ||
				declared_category == TypeCategory::FunctionPointer ||
				declared_category == TypeCategory::MemberObjectPointer ||
				declared_category == TypeCategory::MemberFunctionPointer;
			if (pointer_like) {
				if (member_result.member_pointer_member.isValid()) {
					StringHandle member_class_name{};
					if (member_result.exact_type.has_value() && member_result.exact_type->has_member_class()) {
						member_class_name = member_result.exact_type->member_class_name();
					}
					member.scalar_value = FlashCpp::NonTypeValueIdentity::makeMemberPointer(
						member_info.type_index, member_result.member_pointer_member, member_result.as_int(), member_class_name);
				} else {
					const bool is_null = !member_result.is_indeterminate && !member_result.pointer_to_var.isValid() &&
						!member_result.member_pointer_member.isValid() &&
						(member_result.is_null_member_pointer || member_result.as_int() == 0);
					if (is_null) {
						member.scalar_value = FlashCpp::NonTypeValueIdentity::makeNullptr(member_info.type_index);
					} else if (declared_category == TypeCategory::FunctionPointer && member_result.pointer_to_var.isValid()) {
						// A function pointer member contributes the function it designates, so
						// the target entity and its published signature are part of the value.
						const std::optional<ASTNode> symbol =
							gSymbolTable.lookup(StringTable::getStringView(member_result.pointer_to_var));
						if (!symbol.has_value() || !symbol->is<FunctionDeclarationNode>()) {
							return false;
						}
						const FunctionDeclarationNode& target = symbol->as<FunctionDeclarationNode>();
						FlashCpp::NonTypeValueIdentity identity = FlashCpp::NonTypeValueIdentity::makeFunctionPointer(
							member_info.type_index, member_result.pointer_to_var, target.entity_id());
						identity.canonical_function_type = tryImportCanonicalTargetFunctionType(
							requireFrontendContext().canonicalTypes(), target).value_or(TypeId{});
						member.scalar_value = identity;
					} else if (member_result.pointer_to_var.isValid() && member_result.source_declaration != nullptr) {
						// [temp.arg.nontype]: a pointer member contributes the object it
						// points to. Without a published target the value has no identity,
						// so it stays non-structural instead of comparing equal by spelling.
						const EntityId target = publishDeclarationIdentity(member_result.source_declaration->declaration());
						if (!target) {
							return false;
						}
						member.scalar_value = FlashCpp::NonTypeValueIdentity::makeObjectPointer(
							member_info.type_index, member_result.pointer_to_var, member_result.pointer_offset, target);
					} else {
						return false;
					}
				}
			} else if (declared_category == TypeCategory::Nullptr) {
				member.scalar_value = FlashCpp::NonTypeValueIdentity::makeNullptr(member_info.type_index);
			} else {
				TypeCategory category = member_result.exact_type.has_value() ? member_result.exact_type->category() : declared_category;
				TypeIndex type_index = member_result.exact_type.has_value()
					? member_result.exact_type->type_index().withCategory(category)
					: member_info.type_index;
				if (!type_index.is_valid()) {
					type_index = nativeTypeIndex(category);
				}
				if (!type_index.is_valid()) {
					type_index = TypeIndex{0, category};
				}
				if (std::holds_alternative<double>(member_result.value)) {
					member.scalar_value = FlashCpp::NonTypeValueIdentity::makeFloating(std::get<double>(member_result.value), type_index);
				} else {
					const int64_t converted = normalizeStructuralBitfieldScalar(member_info, member_result.as_int());
					member.scalar_value = FlashCpp::NonTypeValueIdentity::makeConcrete(converted, type_index);
				}
			}
		}
		structural_value.members.push_back(std::move(member));
		return true;
	};
	size_t member_index = 0;
	while (member_index < struct_info->members.size()) {
		const std::optional<std::pair<size_t, size_t>> group = Evaluator::declaredUnionGroupBounds(struct_info, member_index);
		if (group.has_value()) {
			if (group->first != member_index || group->first > UINT16_MAX || group->second > UINT16_MAX) {
				return std::nullopt;
			}
			size_t active = struct_info->members.size();
			size_t initialized_object = struct_info->members.size();
			for (size_t index = group->first; index <= group->second; ++index) {
				if (!struct_info->members[index].getName().isValid()) {
					continue;
				}
				auto binding = result.object_member_bindings.find(StringTable::getStringView(struct_info->members[index].getName()));
				if (binding == result.object_member_bindings.end()) {
					continue;
				}
				if (binding->second.is_active_union_member) {
					if (active != struct_info->members.size()) {
						return std::nullopt;
					}
					active = index;
				}
				if (binding->second.object_type_index.is_valid() && hasInitializedObjectMember(binding->second)) {
					if (initialized_object != struct_info->members.size()) {
						return std::nullopt;
					}
					initialized_object = index;
				}
			}
			if (initialized_object != struct_info->members.size()) {
				active = initialized_object;
			}
			structural_value.union_selections.push_back({
				.first_variant = static_cast<uint16_t>(group->first),
				.active_variant = active == struct_info->members.size()
					? FlashCpp::kNoStructuralUnionActiveVariant : static_cast<uint16_t>(active)});
			if (active != struct_info->members.size() && !append_member(struct_info->members[active])) {
				return std::nullopt;
			}
			member_index = group->second + 1;
			continue;
		}
		if (!append_member(struct_info->members[member_index])) {
			return std::nullopt;
		}
		++member_index;
	}
	return FlashCpp::NonTypeValueIdentity::makeStructuralClass(
		result.object_type_index,
		&structural_value);
}

std::optional<EvalResult> tryResolveTemplateValueParameterImpl(const TemplateTypeArg& arg) {
	if (!arg.is_value || arg.is_dependent) {
		return std::nullopt;
	}
	if (arg.valueIdentity().kind == FlashCpp::NonTypeValueIdentityKind::StructuralClass &&
		arg.valueIdentity().structural_value != nullptr) {
		return evalResultFromStructuralValue(*arg.valueIdentity().structural_value);
	}
	if (arg.category() == TypeCategory::Bool) {
		return EvalResult::from_bool(arg.value != 0);
	}
	if (arg.category() == TypeCategory::Enum) {
		return EvalResult::from_int(arg.value);
	}
	if (is_unsigned_integer_type(arg.category())) {
		return EvalResult::from_uint(static_cast<unsigned long long>(arg.value));
	}
	if (arg.category() == TypeCategory::WChar) {
		return (g_target_data_model == TargetDataModel::LLP64)
			? EvalResult::from_uint(static_cast<unsigned long long>(arg.value))
			: EvalResult::from_int(arg.value);
	}
	if (isIntegralType(arg.category())) {
		return EvalResult::from_int(arg.value);
	}
	return std::nullopt;
}

const StructTypeInfo* tryResolveStructInfoFromQualifiedScope(NamespaceHandle scope_handle) {
	if (scope_handle.isGlobal()) {
		return nullptr;
	}

	StringHandle struct_handle = gNamespaceRegistry.getQualifiedNameHandle(scope_handle);
	if (!struct_handle.isValid()) {
		std::string_view scope_name = gNamespaceRegistry.getQualifiedName(scope_handle);
		if (scope_name.empty()) {
			scope_name = gNamespaceRegistry.getName(scope_handle);
		}
		if (!scope_name.empty()) {
			struct_handle = StringTable::getOrInternStringHandle(scope_name);
		}
	}
	if (!struct_handle.isValid()) {
		return nullptr;
	}

	auto type_it = getTypesByNameMap().find(struct_handle);
	if (type_it == getTypesByNameMap().end()) {
		std::string_view full_name = StringTable::getStringView(struct_handle);
		size_t last_colon = full_name.rfind("::");
		if (last_colon != std::string_view::npos) {
			StringHandle short_handle = StringTable::getOrInternStringHandle(full_name.substr(last_colon + 2));
			type_it = getTypesByNameMap().find(short_handle);
		}
	}
	if (type_it == getTypesByNameMap().end()) {
		return nullptr;
	}

	const TypeInfo* type_info = type_it->second;
	constexpr size_t kMaxAliasChainDepth = 100;
	for (size_t alias_depth = 0; type_info && alias_depth < kMaxAliasChainDepth; ++alias_depth) {
		if (type_info->isStruct() && type_info->getStructInfo() != nullptr) {
			return type_info->getStructInfo();
		}

		const TypeInfo* underlying = tryGetTypeInfo(type_info->type_index_);
		if (!underlying || underlying == type_info) {
			break;
		}
		type_info = underlying;
	}

	return nullptr;
}

std::optional<MemberPointerTarget> tryResolveMemberPointerTargetRecursive(
	const StructTypeInfo* struct_info,
	StringHandle member_name,
	int64_t base_offset) {
	if (!struct_info) {
		return std::nullopt;
	}

	for (const auto& member : struct_info->members) {
		if (member.getName() == member_name) {
			// The member pointer value is relative to its declaring owner; a
			// base-to-derived conversion adds the subobject adjustment later.
			return MemberPointerTarget{member_name, static_cast<int64_t>(member.offset)};
		}
	}

	for (const auto& member_function : struct_info->member_functions) {
		if (member_function.name == member_name &&
			!member_function.is_constructor &&
			!member_function.is_destructor) {
			return MemberPointerTarget{member_name, 0};
		}
	}

	for (const auto& base : struct_info->base_classes) {
		if (const TypeInfo* base_type = tryGetTypeInfo(base.type_index);
			base_type && base_type->getStructInfo()) {
			if (auto resolved = tryResolveMemberPointerTargetRecursive(
					base_type->getStructInfo(),
					member_name,
					base_offset + static_cast<int64_t>(base.offset))) {
				return resolved;
			}
		}
	}

	return std::nullopt;
}
EvalResult makeConvertedEvalResult(const TypeSpecifierNode& target_type, const EvalResult& expr_result) {
	const TypeCategory category = target_type.category();
	if (category == TypeCategory::Bool) {
		EvalResult result = EvalResult::from_bool(expr_result.as_bool());
		result.set_exact_type(target_type);
		return result;
	}
	if (isFloatingPointType(category)) {
		EvalResult result = EvalResult::from_double(expr_result.as_double());
		result.set_exact_type(target_type);
		return result;
	}
	// For enum types, resolve the underlying type to determine signedness.
	// is_unsigned_integer_type(Enum) is always false, so we must check the
	// actual underlying type (e.g., unsigned int) to pick from_uint vs from_int.
	TypeCategory effective_category = category;
	if (category == TypeCategory::Enum) {
		TypeIndex ti = target_type.type_index();
		if (const TypeInfo* type_info = tryGetTypeInfo(ti)) {
			if (const EnumTypeInfo* ei = type_info->getEnumInfo()) {
				effective_category = ei->underlying_type;
			}
		}
	}
	int target_width_bits = getTypeSpecSizeBits(target_type);
	if (target_width_bits <= 0) {
		target_width_bits = get_type_size_bits(effective_category);
	}
	const unsigned long long raw_value = expr_result.as_uint_raw();
	const bool is_unsigned_target = is_unsigned_integer_type(effective_category);
	const auto truncate_to_width = [](unsigned long long value, int width_bits) {
		// EvalResult already stores integer constants in a 64-bit carrier, so
		// 64-bit targets keep the full bit-pattern unchanged.
		if (width_bits <= 0 || width_bits >= 64) {
			return value;
		}
		return value & ((1ULL << width_bits) - 1ULL);
	};
	EvalResult result;
	if (is_unsigned_target) {
		result = EvalResult::from_uint(truncate_to_width(raw_value, target_width_bits));
	} else {
		unsigned long long truncated = truncate_to_width(raw_value, target_width_bits);
		if (target_width_bits > 0 && target_width_bits < 64) {
			const unsigned long long sign_bit = 1ULL << (target_width_bits - 1);
			if ((truncated & sign_bit) != 0) {
				truncated |= ~((1ULL << target_width_bits) - 1ULL);
			}
		}
		result = EvalResult::from_int(static_cast<long long>(truncated));
	}
	result.set_exact_type(target_type);
	return result;
}

} // namespace

ScopedFunctionLookupContext::ScopedFunctionLookupContext(EvaluationContext& context, NamespaceHandle declaration_namespace) :
	context_(context),
	saved_force_global_lookup_(context.force_global_lookup),
	saved_lookup_namespace_(context.lookup_namespace) {
	context_.force_global_lookup = false;
	context_.lookup_namespace = declaration_namespace;
}

ScopedFunctionLookupContext::~ScopedFunctionLookupContext() {
	context_.force_global_lookup = saved_force_global_lookup_;
	context_.lookup_namespace = saved_lookup_namespace_;
}

EvalResult Evaluator::finalize_variable_initialization(
	const VariableDeclarationNode& var_decl, std::string_view variable_name,
	const ASTNode& init_expr, EvalResult result, EvaluationContext& context) {
	if (!result.success()) {
		return result;
	}
	maybe_set_binding_result_exact_type(result, var_decl.declaration(), &init_expr, context);
	if (result.is_array && result.array_origin_var.isValid()) {
		if (auto decayed_ptr = try_decay_array_initializer_to_pointer(
				result, init_expr, var_decl.declaration().type_specifier_node(), variable_name)) {
			result = std::move(*decayed_ptr);
			if (!result.success()) {
				return result;
			}
			maybe_set_binding_result_exact_type(result, var_decl.declaration(), &init_expr, context);
		}
	}
	apply_uint_init_narrowing(result);
	return result;
}

const TemplateTypeArg* findTemplateValueParameterBinding(
	StringHandle param_name_handle,
	const EvaluationContext& context) {
	return findTemplateValueParameterBindingImpl(param_name_handle, context);
}

std::optional<EvalResult> tryResolveTemplateValueParameter(const TemplateTypeArg& arg) {
	return tryResolveTemplateValueParameterImpl(arg);
}

std::optional<FlashCpp::NonTypeValueIdentity> makeStructuralClassValueIdentity(
	const EvalResult& result) {
	return makeStructuralClassValueIdentityImpl(result);
}

EvalResult validateConstexprRead(const EvalResult& heap_val) {
	if (heap_val.is_indeterminate) {
		return indeterminateValueReadError();
	}
	return heap_val;
}

std::optional<MemberPointerTarget> tryResolveMemberPointerTarget(const QualifiedIdentifierNode& qualified_id) {
	const StructTypeInfo* struct_info = tryResolveStructInfoFromQualifiedScope(qualified_id.namespace_handle());
	if (!struct_info) {
		return std::nullopt;
	}

	return tryResolveMemberPointerTargetRecursive(struct_info, qualified_id.nameHandle(), /*base_offset=*/0);
}

EvalResult Evaluator::convertEvalResultToTargetType(const TypeSpecifierNode& target_type, const EvalResult& expr_result, const char* invalidTypeErrorStr) {
	const TypeCategory category = target_type.category();
	if (category == TypeCategory::Void) {
		EvalResult result = EvalResult::from_int(0);
		result.set_exact_type(target_type);
		return result;
	}
	if (isIntegralType(category) ||
		isFloatingPointType(category) ||
		category == TypeCategory::Enum) {
		return makeConvertedEvalResult(target_type, expr_result);
	}

	// Handle static_cast<MemberObjectPointer>(nullptr/0) and
	// static_cast<MemberFunctionPointer>(nullptr/0): produce a null member pointer.
	if (category == TypeCategory::MemberObjectPointer ||
		category == TypeCategory::MemberFunctionPointer) {
		// Allow conversion from nullptr literal (TypeCategory::Nullptr) or integer zero.
		bool source_is_null = false;
		if (expr_result.exact_type.has_value() &&
			expr_result.exact_type->category() == TypeCategory::Nullptr) {
			source_is_null = true;
		} else if (expr_result.is_null_member_pointer) {
			source_is_null = true;
		} else if (expr_result.as_int() == 0) {
			source_is_null = true;
		}
		if (source_is_null) {
			EvalResult r = EvalResult::from_int(0);
			r.set_exact_type(target_type); // set_exact_type sets is_null_member_pointer=true
			return r;
		}
	}

	return EvalResult::error(invalidTypeErrorStr);
}

// Main evaluation entry point
// Evaluates a constant expression and returns the result
EvalResult Evaluator::evaluate(const ASTNode& expr_node, EvaluationContext& context) {
	// Check complexity limit
	if (++context.step_count > context.max_steps) {
		return EvalResult::error("Constexpr evaluation exceeded complexity limit (infinite loop?)");
	}
	if (context.evaluation_depth >= context.max_recursion_depth) {
		return EvalResult::error("Constexpr evaluation exceeded recursion depth");
	}
	struct EvalDepthGuard {
		EvaluationContext& context;
		explicit EvalDepthGuard(EvaluationContext& eval_context)
			: context(eval_context) {
			++context.evaluation_depth;
		}
		~EvalDepthGuard() {
			--context.evaluation_depth;
		}
	} eval_depth_guard(context);

	// Evaluate a constant expression
	// Returns the result or an error if not a constant expression

	// The expr_node should be an ExpressionNode variant
	if (!expr_node.is<ExpressionNode>()) {
		return EvalResult::error("AST node is not an expression");
	}

	const ExpressionNode& expr = expr_node.as<ExpressionNode>();

	// Debug logging - show what type of expression we're evaluating
	FLASH_LOG(ConstExpr, Trace, "ConstExpr::evaluate: expr index=", expr.index());

	// Check what type of expression it is
	if (const auto* bool_literal = std::get_if<BoolLiteralNode>(&expr)) {
		EvalResult result = EvalResult::from_bool(bool_literal->value());
		result.set_exact_type(TypeSpecifierNode(TypeCategory::Bool, TypeQualifier::None, 8, Token{}, CVQualifier::None));
		return result;
	}

	if (const auto* numeric_literal = std::get_if<NumericLiteralNode>(&expr)) {
		return evaluate_numeric_literal(*numeric_literal);
	}

	// For BinaryOperatorNode, we need to check if it's in the variant
	if (const auto* bin_op = std::get_if<BinaryOperatorNode>(&expr)) {
		return evaluate_binary_operator(*bin_op, context);
	}

	// For UnaryOperatorNode
	if (const auto* unary_op = std::get_if<UnaryOperatorNode>(&expr)) {
		if (unary_op->op() == "+" || unary_op->op() == "-" || unary_op->op() == "~") {
			context.parser.semanticAnalysis().ensureUnaryArithmeticOperatorResolved(*unary_op);
			if (const FunctionDeclarationNode* function = unary_op->resolved_arithmetic_operator()) {
				ChunkedVector<ASTNode> arguments;
				if (unary_op->arithmetic_operator_is_member()) {
					CallExprNode call = makeResolvedMemberCallExpr(unary_op->get_operand(), *function, std::move(arguments), unary_op->get_token());
					return evaluate_member_function_call(call, context);
				}
				arguments.push_back(unary_op->get_operand());
				CallExprNode call = makeResolvedCallExpr(*function, std::move(arguments), unary_op->get_token());
				return evaluate_function_call(call, context);
			}
		}
		return evaluate_unary_operator(unary_op->get_operand(), unary_op->op(), context);
	}

	// For SizeofExprNode
	if (const auto* sizeof_expr = std::get_if<SizeofExprNode>(&expr)) {
		return evaluate_sizeof(*sizeof_expr, context);
	}

	// For SizeofPackNode (sizeof... operator)
	if (std::holds_alternative<SizeofPackNode>(expr)) {
		const auto& sizeof_pack = std::get<SizeofPackNode>(expr);
		std::string_view pack_name = sizeof_pack.pack_name();
		if (auto pack_size = resolveSizeofPackCount(pack_name, context)) {
			return EvalResult::from_uint(static_cast<unsigned long long>(*pack_size));
		}

		return EvalResult::error(
			"sizeof... requires template instantiation context for pack: " + std::string(pack_name),
			EvalErrorType::TemplateDependentExpression);
	}

	// For AlignofExprNode
	if (const auto* alignof_expr = std::get_if<AlignofExprNode>(&expr)) {
		return evaluate_alignof(*alignof_expr, context);
	}

	// For OffsetofExprNode
	if (const auto* offsetof_expr = std::get_if<OffsetofExprNode>(&expr)) {
		return evaluate_offsetof(*offsetof_expr);
	}

	// For NoexceptExprNode
	if (const auto* noexcept_expr = std::get_if<NoexceptExprNode>(&expr)) {
		return evaluate_noexcept_expr(*noexcept_expr, context);
	}

	if (const auto* throw_expr = std::get_if<ThrowExpressionNode>(&expr)) {
		return evaluate_throw_expression(*throw_expr);
	}

	// For ConstructorCallNode (type conversions like float(3.14), int(100))
	if (const auto* constructor_call = std::get_if<ConstructorCallNode>(&expr)) {
		return evaluate_constructor_call(*constructor_call, context);
	}

	// For IdentifierNode (variable references like 'x' in 'constexpr int y = x + 1;')
	if (const auto* identifier = std::get_if<IdentifierNode>(&expr)) {
		return evaluate_identifier(*identifier, context);
	}

	// For TemplateParameterReferenceNode (references to template parameters like 'T' or 'N')
	if (std::holds_alternative<TemplateParameterReferenceNode>(expr)) {
		const auto& template_param = std::get<TemplateParameterReferenceNode>(expr);
		const StringHandle param_name_handle = template_param.param_name();
		std::string_view param_name = StringTable::getStringView(param_name_handle);
		if (const TemplateTypeArg* arg = findTemplateValueParameterBinding(param_name_handle, context)) {
			if (arg->is_dependent) {
				return EvalResult::error(
					"Template parameter in constant expression: " + std::string(param_name),
					EvalErrorType::TemplateDependentExpression);
			}
			if (auto resolved = tryResolveTemplateValueParameter(*arg)) {
				return *resolved;
			}
			if (!arg->is_value) {
				return EvalResult::error(
					"Type template parameter used as value in constant expression: " + std::string(param_name),
					EvalErrorType::TemplateDependentExpression);
			}
			return EvalResult::error(
				"Unsupported non-type template parameter category '" +
					std::string(TemplateRegistry::typeToString(arg->category())) +
					"' in constant expression: " + std::string(param_name),
				EvalErrorType::Other);
		}
		return EvalResult::error(
			"Template parameter in constant expression: " + std::string(param_name),
			EvalErrorType::TemplateDependentExpression);
	}

	// For TernaryOperatorNode (condition ? true_expr : false_expr)
	if (const auto* ternary_operator = std::get_if<TernaryOperatorNode>(&expr)) {
		return evaluate_ternary_operator(*ternary_operator, context);
	}

	// Unified call-expression node — reuse the legacy constexpr paths until
	// the evaluator reads CallExprNode directly.
	if (const auto* call_expr = std::get_if<CallExprNode>(&expr)) {
		if (call_expr->has_receiver()) {
			return evaluate_member_function_call(*call_expr, context);
		}

		return evaluate_function_call(*call_expr, context);
	}

	// For LambdaExpressionNode (callable lambda values)
	if (const auto* lambda_expression = std::get_if<LambdaExpressionNode>(&expr)) {
		return materialize_lambda_value(*lambda_expression, context);
	}

	// For QualifiedIdentifierNode (e.g., Template<T>::member)
	if (const auto* qualified_identifier = std::get_if<QualifiedIdentifierNode>(&expr)) {
		return evaluate_qualified_identifier(*qualified_identifier, context);
	}

	// For MemberAccessNode (e.g., obj.member or ptr->member)
	if (const auto* member_access = std::get_if<MemberAccessNode>(&expr)) {
		return evaluate_member_access(*member_access, context);
	}

	// For PointerToMemberAccessNode (e.g., obj.*pm or ptr->*pm)
	if (const auto* member_pointer_access = std::get_if<PointerToMemberAccessNode>(&expr)) {
		return evaluate_pointer_to_member_access(*member_pointer_access, context);
	}

	// For StaticCastNode (static_cast<Type>(expr) and C-style casts)
	if (const auto* static_cast_node = std::get_if<StaticCastNode>(&expr)) {
		return evaluate_static_cast(*static_cast_node, context);
	}

	// For ConstCastNode (const_cast<Type>(expr))
	if (const auto* const_cast_node = std::get_if<ConstCastNode>(&expr)) {
		return evaluate_const_cast(*const_cast_node, context);
	}

	// For ArraySubscriptNode (e.g., arr[0] or obj.data[1])
	if (const auto* array_subscript = std::get_if<ArraySubscriptNode>(&expr)) {
		return evaluate_array_subscript(*array_subscript, context);
	}

	// For TypeTraitExprNode (e.g., __is_void(int), __is_constant_evaluated())
	if (const auto* type_trait_expr = std::get_if<TypeTraitExprNode>(&expr)) {
		return evaluate_type_trait(*type_trait_expr, context);
	}

	// For FoldExpressionNode (e.g., (args && ...))
	// Fold expressions depend on template parameter packs and must be evaluated during template instantiation.
	// Phase 4 note: the pre-sema boundary check guarantees these do not survive into the sema-owned surface,
	// but the constexpr evaluator is also called from parser-owned contexts during template substitution
	// where fold expressions may legitimately appear; this error-return path serves that dual use.
	if (std::holds_alternative<FoldExpressionNode>(expr)) {
		return EvalResult::error("Fold expression requires template instantiation context",
								 EvalErrorType::TemplateDependentExpression);
	}

	// For PackExpansionExprNode (e.g., args...)
	// Pack expansions depend on template parameter packs and must be evaluated during template instantiation.
	// Phase 4 note: same dual-context rationale as FoldExpressionNode above.
	if (std::holds_alternative<PackExpansionExprNode>(expr)) {
		return EvalResult::error("Pack expansion requires template instantiation context",
								 EvalErrorType::TemplateDependentExpression);
	}

	// For StringLiteralNode: produce an array of char EvalResults so that pointer/subscript
	// operations on constexpr const char* variables and string-literal arguments work correctly
	// (e.g. constexpr const char* s = "Hi"; static_assert(s[0] == 'H');).
	if (const auto* str_literal = std::get_if<StringLiteralNode>(&expr)) {
		auto parsed_literal = FlashCpp::parseStringLiteralToken(str_literal->value());
		const bool process_escapes = !parsed_literal.is_raw;
		std::string_view str_content =
			parsed_literal.is_raw && !parsed_literal.has_delimited_content
			? parsed_literal.normalized_token
			: parsed_literal.content;
		// Build an is_array result whose elements are the individual characters.
		// The null terminator is appended so that str[n] == '\0' comparisons work.
		const TypeSpecifierNode char_type(TypeCategory::Char, TypeQualifier::None, 8, Token{}, CVQualifier::None);
		EvalResult result = EvalResult::from_int(0LL);
		result.is_array = true;
		for (size_t si = 0; si < str_content.size(); ++si) {
			char c = str_content[si];
			if (process_escapes && c == '\\' && si + 1 < str_content.size()) {
				// Match the same escape-handling logic as IrGenerator_Stmt_Decl.cpp.
				switch (str_content[si + 1]) {
				case 'n':
					c = '\n';
					++si;
					break;
				case 't':
					c = '\t';
					++si;
					break;
				case 'r':
					c = '\r';
					++si;
					break;
				case '\\':
					c = '\\';
					++si;
					break;
				case '"':
					c = '"';
					++si;
					break;
				case '\'':
					c = '\'';
					++si;
					break;
				case '0':
					c = '\0';
					++si;
					break;
				default: /* keep the backslash character */
					break;
				}
			}
			EvalResult ch = EvalResult::from_int(static_cast<long long>(c));
			ch.set_exact_type(char_type);
			result.array_elements.push_back(std::move(ch));
		}
		// Null terminator
		EvalResult nul = EvalResult::from_int(0LL);
		nul.set_exact_type(char_type);
		result.array_elements.push_back(std::move(nul));
		return result;
	}

	// For NewExpressionNode (C++20 constexpr new)
	if (const auto* new_expr = std::get_if<NewExpressionNode>(&expr)) {
		return evaluate_new_expression(*new_expr, context, nullptr, nullptr);
	}

	// For DeleteExpressionNode (C++20 constexpr delete)
	if (const auto* del_expr = std::get_if<DeleteExpressionNode>(&expr)) {
		return evaluate_delete_expression(*del_expr, context, nullptr, nullptr);
	}

	// Other expression types are not supported as constant expressions yet
	return EvalResult::error("Expression type not supported in constant expressions");
}

// Internal evaluation methods for different node types
EvalResult Evaluator::evaluate_numeric_literal(const NumericLiteralNode& literal) {
	const auto& value = literal.value();
	const TypeSpecifierNode literal_type(literal.type(), literal.qualifier(), literal.sizeInBits(), Token{}, CVQualifier::None);

	if (std::holds_alternative<unsigned long long>(value)) {
		unsigned long long val = std::get<unsigned long long>(value);
		EvalResult result = is_unsigned_integer_type(literal.type())
								? EvalResult::from_uint(val)
								: EvalResult::from_int(static_cast<long long>(val));
		result.set_exact_type(literal_type);
		return result;
	} else if (const auto* d_val = std::get_if<double>(&value)) {
		double val = *d_val;
		EvalResult result = EvalResult::from_double(val);
		result.set_exact_type(literal_type);
		return result;
	}

	return EvalResult::error("Unknown numeric literal type");
}

EvalResult Evaluator::evaluate_binary_operator(const BinaryOperatorNode& binary_operator, EvaluationContext& context) {
	const ASTNode& lhs_node = binary_operator.get_lhs();
	const ASTNode& rhs_node = binary_operator.get_rhs();
	const std::string_view op = binary_operator.op();
	// Evaluate LHS first so built-in &&/|| can still short-circuit in non-speculative
	// mode. In speculative mode we avoid early short-circuit to keep both operands
	// visible to template-argument disambiguation, and overloaded operator&&/operator||
	// must always evaluate both operands.
	auto lhs_result = evaluate(lhs_node, context);
	if (!lhs_result.success()) {
		return lhs_result;
	}

	if (!context.is_speculative && (op == "&&" || op == "||")) {
		const bool lhs_has_overloaded_logical =
			binary_operator.has_resolved_operator_overload() ||
			lhs_result.object_type_index.is_valid();
		if (!lhs_has_overloaded_logical) {
			const bool lhs_bool = lhs_result.pointer_to_var.isValid() ? true : lhs_result.as_bool();
			if (op == "&&" && !lhs_bool)
				return EvalResult::from_bool(false);
			if (op == "||" && lhs_bool)
				return EvalResult::from_bool(true);
		}
	}

	auto rhs_result = evaluate(rhs_node, context);
	if (!rhs_result.success()) {
		return rhs_result;
	}

	if (auto member_operator_result =
			try_evaluate_constexpr_member_binary_operator(binary_operator, lhs_result, rhs_result, context)) {
		return *member_operator_result;
	}
	if (op == "&&" || op == "||") {
		const bool lhs_bool = lhs_result.pointer_to_var.isValid() ? true : lhs_result.as_bool();
		const bool rhs_bool = rhs_result.pointer_to_var.isValid() ? true : rhs_result.as_bool();
		return EvalResult::from_bool(op == "&&" ? (lhs_bool && rhs_bool) : (lhs_bool || rhs_bool));
	}

	return apply_binary_op(lhs_result, rhs_result, op, &context);
}

std::optional<EvalResult> Evaluator::try_evaluate_constexpr_member_binary_operator(
	const BinaryOperatorNode& binary_operator,
	const EvalResult& lhs_result,
	const EvalResult& rhs_result,
	EvaluationContext& context) {
	if (lhs_result.object_type_index.is_valid()) {
		const TypeInfo* type_info = tryGetTypeInfo(lhs_result.object_type_index);
		const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr;
		if (struct_info) {
			const FunctionDeclarationNode* function = nullptr;
			if (binary_operator.has_resolved_member_operator_overload()) {
				const StructMemberFunction* member_overload = binary_operator.resolved_member_operator_overload();
				if (member_overload && member_overload->function_decl.is<FunctionDeclarationNode>()) {
					function = &member_overload->function_decl.as<FunctionDeclarationNode>();
				}
			} else {
				StringBuilder operator_name_builder;
				operator_name_builder.append("operator").append(overloadableOperatorToString(binary_operator.operator_kind()));
				StringHandle operator_name = StringTable::getOrInternStringHandle(operator_name_builder.commit());
				ResolvedMemberFunctionCandidate candidate =
					findConstexprOperatorOverload(struct_info, operator_name, 1, context);
				if (candidate.ambiguous) {
					return EvalResult::error("Ambiguous binary operator overload in constant expression");
				}
				function = candidate.function;
			}
			if (function) {
				return invokeConstexprMemberFunction(
					*function,
					lhs_result.object_member_bindings,
					lhs_result.object_type_index,
					type_info,
					struct_info,
					{rhs_result},
					context,
					"binary operator body is not a block",
					"binary operator did not return a value");
			}
		}
	}
	return std::nullopt;
}

static EvalResult makePointerWithSourceDeclaration(StringHandle name, int64_t offset, const VariableDeclarationNode* declaration) {
	EvalResult result = EvalResult::from_pointer(name, offset);
	result.source_declaration = declaration;
	return result;
}

EvalResult Evaluator::evaluate_unary_operator(const ASTNode& operand_node, std::string_view op, EvaluationContext& context) {
	// Handle address-of (&) for simple entities, resolving array-subscript bases by declared type.
	if (op == "&") {
		if (operand_node.is<ExpressionNode>()) {
			const ExpressionNode& expr = operand_node.as<ExpressionNode>();
			if (const auto* id = std::get_if<IdentifierNode>(&expr)) {
				EvalResult result = EvalResult::from_pointer(id->name());
				if (context.symbols != nullptr) {
					const std::optional<ASTNode> symbol = lookup_identifier_symbol(id, id->name(), *context.symbols);
					if (symbol.has_value() && symbol->is<VariableDeclarationNode>()) {
						result.source_declaration = &symbol->as<VariableDeclarationNode>();
					}
				}
				return result;
			}
			if (const auto* qualified_id = std::get_if<QualifiedIdentifierNode>(&expr)) {
				if (auto member = tryResolveMemberPointerTarget(*qualified_id)) {
					return EvalResult::from_member_pointer(member->member_name, member->offset);
				}
			}
			// &arr[i]: address of an array element → pointer with offset
			if (const auto* subscript = std::get_if<ArraySubscriptNode>(&expr)) {
				const IdentifierNode* array_identifier = tryGetIdentifier(subscript->array_expr());
				if (!array_identifier || !context.symbols) {
					return EvalResult::error(
						"Array type is unavailable for address-of subscript in constant expression",
						EvalErrorType::NotConstantExpression);
				}

				auto index_result = evaluate(subscript->index_expr(), context);
				if (!index_result.success()) {
					return index_result;
				}

				if (const EvalResult* array_binding = findLocalBinding(array_identifier->name(), context);
					array_binding && array_binding->pointer_to_var.isValid()) {
					return makePointerWithSourceDeclaration(
						array_binding->pointer_to_var, array_binding->pointer_offset + index_result.as_int(), array_binding->source_declaration);
				}

				const IdentifierNode* base_identifier = array_identifier;
				std::vector<const VariableDeclarationNode*> visited_references;
				for (;;) {
					std::optional<ASTNode> symbol = lookup_identifier_symbol(
						base_identifier, base_identifier->name(), *context.symbols);
					if (!symbol.has_value() && context.global_symbols && context.global_symbols != context.symbols) {
						symbol = lookup_identifier_symbol(
							base_identifier, base_identifier->name(), *context.global_symbols);
					}
					const DeclarationNode* declaration = symbol.has_value() ? get_decl_from_symbol(*symbol) : nullptr;
					if (!declaration) {
						return EvalResult::error(
							"Array type is unavailable for address-of subscript in constant expression",
							EvalErrorType::NotConstantExpression);
					}

					const TypeSpecifierNode& type = declaration->type_specifier_node();
					// An array declaration without an explicit initializer keeps its
					// extents on the declaration; only a brace initializer materializes
					// them into the type specifier. Ask the declaration whether it
					// denotes array storage so an unmaterialized static row is still a
					// constant address, while a pointer-to-array declarator stays
					// non-constant because its current value is needed.
					if (declaration->denotes_array_object()) {
						const VariableDeclarationNode* variable = symbol->is<VariableDeclarationNode>() ? &symbol->as<VariableDeclarationNode>() : nullptr;
						return makePointerWithSourceDeclaration(StringTable::getOrInternStringHandle(base_identifier->name()), index_result.as_int(), variable);
					}
					if (!type.is_reference_to_array() || !symbol->is<VariableDeclarationNode>()) {
						return EvalResult::error(
							"Array type is unavailable for address-of subscript in constant expression",
							EvalErrorType::NotConstantExpression);
					}

					const VariableDeclarationNode& reference = symbol->as<VariableDeclarationNode>();
					bool already_visited = false;
					for (const VariableDeclarationNode* visited_reference : visited_references) {
						if (visited_reference == &reference) {
							already_visited = true;
							break;
						}
					}
					if (already_visited || !reference.initializer().has_value()) {
						return EvalResult::error(
							"Reference target is unavailable for address-of subscript in constant expression",
							EvalErrorType::NotConstantExpression);
					}
					visited_references.push_back(&reference);
					base_identifier = tryGetIdentifier(*reference.initializer());
					if (!base_identifier) {
						return EvalResult::error(
							"Reference target is unavailable for address-of subscript in constant expression",
							EvalErrorType::NotConstantExpression);
					}
				}
			}
		}
		return EvalResult::error("Address-of operator (&) is only supported on named variables and array elements in constant expressions");
	}

	// Recursively evaluate operand
	auto operand_result = evaluate(operand_node, context);

	if (!operand_result.success()) {
		return operand_result;
	}

	const bool unary_promotion_candidate = (op == "+" || op == "-" || op == "~") && operand_result.exact_type.has_value() &&
		operand_result.exact_type->runtime_pointer_depth() == 0 && !operand_result.exact_type->is_array() &&
		!operand_result.exact_type->is_reference();
	if (unary_promotion_candidate) {
		const TypeCategory operand_category = operand_result.exact_type->category();
		if (isIntegralType(operand_category) || operand_category == TypeCategory::Bool) {
			const TypeCategory promoted_category = promote_integer_type(operand_category);
			if (promoted_category != operand_category) {
				TypeSpecifierNode promoted_type = *operand_result.exact_type;
				promoted_type.set_type_index(nativeTypeIndex(promoted_category));
				promoted_type.set_size_in_bits(get_type_size_bits(promoted_category));
				promoted_type.set_reference_qualifier(ReferenceQualifier::None);
				operand_result = EvalResult::from_int(operand_result.as_int());
				operand_result.set_exact_type(promoted_type);
			}
		}
	}

	// Handle dereference (*): if the operand is a constexpr pointer, look up and evaluate the target variable.
	if (op == "*") {
		if (operand_result.pointer_to_var.isValid()) {
			return dereference_constexpr_pointer(
				StringTable::getStringView(operand_result.pointer_to_var),
				operand_result.source_declaration, context, operand_result.pointer_offset);
		}
			if (!operand_result.pointer_to_var.isValid() &&
				operand_result.exact_type.has_value() &&
				(operand_result.exact_type->category() == TypeCategory::Nullptr ||
				 (operand_result.exact_type->runtime_pointer_depth() > 0 &&
				  operand_result.as_uint_raw() == 0))) {
				return EvalResult::error(
					"Dereference of null pointer in constant expression",
					EvalErrorType::NotConstantExpression,
					DiagnosticId::ConstantExpressionNullPointerDereference);
			}
		return EvalResult::error("Dereference operator (*) on a non-pointer value in constant expressions");
	}

	return apply_unary_op(operand_result, op);
}

// Look up the named constexpr variable and evaluate it (used to dereference constexpr pointers).
// When offset != 0, the variable must be an array and we dereference element [offset].
// When offset == 0 and the variable is an array, element [0] is returned.
EvalResult Evaluator::dereference_constexpr_pointer(std::string_view var_name, const VariableDeclarationNode* source_declaration,
	EvaluationContext& context, int64_t offset) {
	// Check the constexpr heap first (for new-expressions inside constexpr functions).
	// Guard with empty() so the common (no-heap) path avoids any lookup overhead.
	if (!context.constexpr_heap.empty()) {
		StringHandle heap_key = StringTable::getOrInternStringHandle(var_name);
		auto heap_it = context.constexpr_heap.find(heap_key);
		if (heap_it != context.constexpr_heap.end()) {
			if (heap_it->second.freed) {
				return EvalResult::error("Use after free in constant expression: pointer '" +
										 std::string(var_name) + "' has already been deleted",
										 EvalErrorType::Other,
										 DiagnosticId::ConstantExpressionUseAfterFree);
			}
			const EvalResult& heap_val = heap_it->second.value;
			if (offset == 0 && !heap_val.is_array) {
				return validateConstexprRead(heap_val);
			}
			if (heap_val.is_array) {
				if (offset < 0 || static_cast<size_t>(offset) >= heap_val.array_elements.size()) {
					return EvalResult::error("Array access out of bounds in constant expression (heap)",
											 EvalErrorType::Other,
											 DiagnosticId::ConstantExpressionOutOfBoundsAccess);
				}
				return validateConstexprRead(heap_val.array_elements[static_cast<size_t>(offset)]);
			}
			if (offset != 0) {
				return EvalResult::error("Non-zero offset on non-array heap object in constant expression",
										 EvalErrorType::Other,
										 DiagnosticId::ConstantExpressionOutOfBoundsAccess);
			}
			return heap_val;
		}
	}

	auto evaluate_array_element = [&](const ASTNode& element, TypeIndex element_type_index) -> EvalResult {
		if (element.is<InitializerListNode>()) {
			const auto& element_init_list = element.as<InitializerListNode>();
			if (is_struct_type(element_type_index.category())) {
				if (const TypeInfo* element_type_info = tryGetTypeInfo(element_type_index);
					const StructTypeInfo* element_struct_info = element_type_info ? element_type_info->getStructInfo() : nullptr) {
					return materialize_aggregate_object_value(
						element_struct_info,
						element_type_index,
						element_init_list,
						context);
				}
				return EvalResult::error("Array element struct type info not found in constant expression");
			}
			return materialize_array_value(element_type_index, element_init_list, context, nullptr);
		}

		return evaluate(element, context);
	};

	auto dereference_array_initializer =
		[&](const InitializerListNode& init_list, TypeIndex element_type_index) -> EvalResult {
		const auto& elements = init_list.initializers();
		if (static_cast<size_t>(offset) >= elements.size()) {
			return EvalResult::error("Pointer dereference at offset " + std::to_string(offset) +
										 " out of bounds (size " + std::to_string(elements.size()) + ")",
									 EvalErrorType::NotConstantExpression,
									 DiagnosticId::ConstantExpressionOutOfBoundsAccess);
		}

		return evaluate_array_element(elements[static_cast<size_t>(offset)], element_type_index);
	};

	const VariableDeclarationNode* target_declaration = source_declaration;
	if (target_declaration == nullptr) {
		if (!context.symbols) {
			return EvalResult::error("Cannot dereference constexpr pointer: no symbol table available");
		}
		auto symbol = context.symbols->lookup(var_name);
		if (!symbol.has_value() && context.global_symbols) {
			symbol = context.global_symbols->lookup(var_name);
		}
		if (!symbol.has_value() && context.struct_info) {
			StringHandle member_name_handle = StringTable::getOrInternStringHandle(var_name);
			auto [static_member, owner_struct] = context.struct_info->findStaticMemberRecursive(member_name_handle);
			if (static_member != nullptr && owner_struct != nullptr) {
				StringHandle qualified_handle = StringTable::getOrInternStringHandle(
					StringBuilder().append(owner_struct->getName()).append("::"sv).append(member_name_handle).commit());
				symbol = context.symbols->lookup(qualified_handle);
				if (!symbol.has_value() && context.global_symbols) {
					symbol = context.global_symbols->lookup(qualified_handle);
				}
				if (!symbol.has_value() &&
					static_member->initializer.has_value() &&
					static_member->initializer->is<InitializerListNode>()) {
					const auto& init_list = static_member->initializer->as<InitializerListNode>();
					if (static_member->is_array) {
						return dereference_array_initializer(init_list, static_member->type_index);
					}
					if (offset == 0 && is_struct_type(static_member->type_index.category())) {
						if (const TypeInfo* type_info = tryGetTypeInfo(static_member->type_index);
							const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr) {
							return materialize_aggregate_object_value(
								struct_info,
								static_member->type_index,
								init_list,
								context);
						}
					}
				}
			}
		}
		if (!symbol.has_value()) {
			return EvalResult::error("Cannot dereference constexpr pointer: variable '" + std::string(var_name) + "' not found");
		}
		// The symbol should be a VariableDeclarationNode; evaluate its initializer.
		if (!symbol->is<VariableDeclarationNode>()) {
			return EvalResult::error("Cannot dereference constexpr pointer: '" + std::string(var_name) + "' is not a variable");
		}
		target_declaration = &symbol->as<VariableDeclarationNode>();
	}
	const VariableDeclarationNode& var_decl = *target_declaration;
	if (!var_decl.is_constexpr()) {
		return EvalResult::error("Cannot dereference pointer to non-constexpr variable: " + std::string(var_name));
	}
	const auto& initializer = var_decl.initializer();
	if (!initializer.has_value()) {
		return EvalResult::error("Cannot dereference constexpr pointer: variable '" + std::string(var_name) + "' has no initializer");
	}

	// Reject negative pointer offsets regardless of variable type.
	if (offset < 0) {
		return EvalResult::error("Negative pointer offset " + std::to_string(offset) + " in constant expression",
								 EvalErrorType::NotConstantExpression,
								 DiagnosticId::ConstantExpressionPointerCreationOutsideObject);
	}

	// Check if the target variable is an array — if so, always use array element access.
	bool is_array_var = var_decl.declaration().is_array();

	if (is_array_var) {
		// Handle InitializerListNode directly (arrays store their initializer as
		// InitializerListNode, not ExpressionNode, so evaluate() would reject it).
		if (initializer->is<InitializerListNode>()) {
			const auto& init_list = initializer->as<InitializerListNode>();
			const auto& type_spec = var_decl.declaration().type_specifier_node();
			return dereference_array_initializer(init_list, type_spec.type_index());
		}

		// For other array forms, materialize then index.
		EvalResult arr_result = evaluate(initializer.value(), context);
		if (!arr_result.success())
			return arr_result;
		if (arr_result.is_array) {
			if (!arr_result.array_elements.empty()) {
				if (static_cast<size_t>(offset) >= arr_result.array_elements.size()) {
					return EvalResult::error("Pointer dereference at offset " + std::to_string(offset) +
												 " out of bounds (array size " + std::to_string(arr_result.array_elements.size()) + ")",
											 EvalErrorType::NotConstantExpression,
											 DiagnosticId::ConstantExpressionOutOfBoundsAccess);
				}
				return validateConstexprRead(arr_result.array_elements[static_cast<size_t>(offset)]);
			}
			if (!arr_result.array_values.empty()) {
				if (static_cast<size_t>(offset) >= arr_result.array_values.size()) {
					return EvalResult::error("Pointer dereference at offset " + std::to_string(offset) +
												 " out of bounds (array size " + std::to_string(arr_result.array_values.size()) + ")",
											 EvalErrorType::NotConstantExpression,
											 DiagnosticId::ConstantExpressionOutOfBoundsAccess);
				}
				return EvalResult::from_int(arr_result.array_values[static_cast<size_t>(offset)]);
			}
		}
		return EvalResult::error("Cannot dereference pointer with offset: variable '" + std::string(var_name) + "' is not evaluable as an array");
	}

	// Non-array variable: only offset 0 is valid (pointer to scalar)
	if (offset != 0) {
		return EvalResult::error("Cannot dereference pointer with non-zero offset on non-array variable '" + std::string(var_name) + "'");
	}

	EvalResult result = evaluate(initializer.value(), context);
	if (result.success()) {
		maybe_set_binding_result_exact_type(result, var_decl.declaration(), &initializer.value(), context);
		apply_uint_init_narrowing(result);
	}
	return result;
}

// Dereference a pointer (EvalResult with pointer_to_var set) against local bindings first,
// then the symbol table.  Handles scalars (offset == 0) and arrays (any offset).
// This is the preferred deref helper for all bindings-aware evaluation paths.
EvalResult Evaluator::deref_pointer_with_bindings(
	const EvalResult& ptr,
	const std::unordered_map<std::string_view, EvalResult>& bindings,
	EvaluationContext& context) {
	std::string_view var_name = StringTable::getStringView(ptr.pointer_to_var);
	int64_t offset = ptr.pointer_offset;

	// Check the constexpr heap first (for new-expressions inside constexpr functions).
	// Guard with empty() so the common (no-heap) path avoids any lookup overhead.
	if (!context.constexpr_heap.empty()) {
		// pointer_to_var is already an interned StringHandle — use it directly.
		StringHandle heap_key = ptr.pointer_to_var;
		auto heap_it = context.constexpr_heap.find(heap_key);
		if (heap_it != context.constexpr_heap.end()) {
			if (heap_it->second.freed) {
				return EvalResult::error("Use after free in constant expression: pointer '" +
										 std::string(var_name) + "' has already been deleted",
										 EvalErrorType::Other,
										 DiagnosticId::ConstantExpressionUseAfterFree);
			}
			const EvalResult& heap_val = heap_it->second.value;
			if (offset == 0 && !heap_val.is_array) {
				return validateConstexprRead(heap_val);
			}
			if (heap_val.is_array) {
				if (offset < 0 || static_cast<size_t>(offset) >= heap_val.array_elements.size()) {
					return EvalResult::error("Array access out of bounds in constant expression (heap)",
											 EvalErrorType::Other,
											 DiagnosticId::ConstantExpressionOutOfBoundsAccess);
				}
				return validateConstexprRead(heap_val.array_elements[static_cast<size_t>(offset)]);
			}
			if (offset != 0) {
				return EvalResult::error("Non-zero offset on non-array heap object in constant expression",
										 EvalErrorType::Other,
										 DiagnosticId::ConstantExpressionOutOfBoundsAccess);
			}
			return heap_val;
		}
	}

	// Check local bindings first (handles local scalars and arrays at any offset).
	auto it = bindings.find(var_name);
	if (it != bindings.end()) {
		const EvalResult& bound = it->second;
		if (bound.is_array) {
			if (offset < 0)
					return EvalResult::error("Negative pointer offset in dereference",
											 EvalErrorType::Other,
											 DiagnosticId::ConstantExpressionOutOfBoundsAccess);
			size_t idx = static_cast<size_t>(offset);
			if (!bound.array_elements.empty()) {
				if (idx >= bound.array_elements.size())
					return EvalResult::error("Array index out of bounds in constant expression",
										 EvalErrorType::Other,
										 DiagnosticId::ConstantExpressionOutOfBoundsAccess);
				return validateConstexprRead(bound.array_elements[idx]);
			}
			if (!bound.array_values.empty()) {
				if (idx >= bound.array_values.size())
					return EvalResult::error("Array index out of bounds in constant expression",
										 EvalErrorType::Other,
										 DiagnosticId::ConstantExpressionOutOfBoundsAccess);
				return EvalResult::from_int(bound.array_values[idx]);
			}
		} else if (offset == 0) {
			return bound;
		} else {
			return EvalResult::error("Cannot dereference pointer with non-zero offset on non-array variable '" + std::string(var_name) + "'",
									 EvalErrorType::Other,
									 DiagnosticId::ConstantExpressionOutOfBoundsAccess);
		}
	}
	// Check for a value snapshot stored in the pointer EvalResult.
	// For scalar pointers: pointer_value_snapshot = {pointed_value}, offset = 0.
	// For array pointers/materialized member-array pointers, pointer_value_snapshot may
	// contain the full array snapshot so the current offset can still be applied
	// after the original binding has gone out of scope.
	if (!ptr.pointer_value_snapshot.empty()) {
		if (offset < 0) {
			return EvalResult::error("Negative pointer offset in dereference");
		}
		size_t idx = static_cast<size_t>(offset);
		if (ptr.pointer_value_snapshot.size() == 1) {
			// Single-element snapshot (e.g., &arr[i] stored only element i).
			if (idx != 0) {
				return EvalResult::error("Array index out of bounds in constant expression",
										 EvalErrorType::Other,
										 DiagnosticId::ConstantExpressionOutOfBoundsAccess);
			}
			return ptr.pointer_value_snapshot[0];
		}
		if (idx >= ptr.pointer_value_snapshot.size()) {
			return EvalResult::error("Array index out of bounds in constant expression",
									 EvalErrorType::Other,
									 DiagnosticId::ConstantExpressionOutOfBoundsAccess);
		}
		return ptr.pointer_value_snapshot[idx];
	}
	return dereference_constexpr_pointer(var_name, ptr.source_declaration, context, offset);
}

static TypeSpecifierNode declaredSizeofTypeSpecifier(const DeclarationNode& decl, EvaluationContext& context) {
	TypeSpecifierNode declared_type = decl.type_specifier_node();
	applyDeclarationArrayBoundsToTypeSpec(decl, declared_type, context);
	return declared_type;
}

// An omitted-bound array entity whose bound did not reach the declared type
// would otherwise be sized from its element type. Fail closed instead of
// guessing.
static bool hasUnrepresentedArrayShape(const DeclarationNode& decl, const TypeSpecifierNode& declared_type) {
	return decl.is_unsized_array() && decl.is_array_object() && !declared_type.is_array() && !declared_type.has_ordered_declarator();
}

EvalResult Evaluator::evaluate_sizeof(const SizeofExprNode& sizeof_expr, EvaluationContext& context) {
	// sizeof is always a constant expression
	// Get the actual size from the type
	if (sizeof_expr.is_type()) {
		// sizeof(type) - get size from TypeSpecifierNode
		const auto& type_node = sizeof_expr.type_or_expr();
		if (type_node.is<TypeSpecifierNode>()) {
			const auto& type_spec = type_node.as<TypeSpecifierNode>();
			const auto try_bound_type_size = [&](const TemplateTypeArg& arg) -> std::optional<long long> {
				if (!arg.isTypeArgument()) {
					return std::nullopt;
				}
				const TypeSpecifierNode bound_spec = makeTypeSpecifierFromTemplateTypeArg(arg, type_spec.token());
				if (auto size_bytes = tryGetConstexprTypeSizeBytes(bound_spec); size_bytes.has_value()) {
					return static_cast<long long>(*size_bytes);
				}
				// An array argument's size is its canonical array shape. Falling
				// back to the argument's element type would report an element-sized
				// object for an unresolved or unknown bound.
				if (arg.is_array || arg.pointee_array_declarator) {
					return std::nullopt;
				}
				if (arg.type_index.is_valid()) {
					if (const TypeInfo* type_info = tryGetTypeInfo(arg.type_index)) {
						size_t fallback_size = toSizeT(type_info->sizeInBytes());
						if (fallback_size > 0) {
							return static_cast<long long>(fallback_size);
						}
					}
				}
				if (TypeCategory bound_category = arg.type_index.is_valid() ? arg.type_index.category() : arg.category();
					bound_category != TypeCategory::Invalid) {
					size_t fallback_size = get_type_size_bits(bound_category) / 8;
					if (fallback_size > 0) {
						return static_cast<long long>(fallback_size);
					}
				}
				return std::nullopt;
			};
			const auto find_bound_type_arg = [&](StringHandle type_handle) -> const TemplateTypeArg* {
				if (!type_handle.isValid()) {
					return nullptr;
				}
				if (const TemplateTypeArg* env_arg = context.template_environment.findOne(type_handle)) {
					return env_arg;
				}
				for (size_t i = 0; i < context.template_param_names.size() && i < context.template_args.size(); ++i) {
					if (context.template_param_names[i] == type_handle) {
						return &context.template_args[i];
					}
				}
				return nullptr;
			};

			if (type_spec.token().type() == Token::Type::Identifier &&
				type_spec.runtime_pointer_depth() == 0 &&
				!type_spec.is_array() &&
				type_spec.reference_qualifier() == ReferenceQualifier::None) {
				std::string_view type_name = type_spec.token().value();
				if (!type_name.empty()) {
					const StringHandle type_handle = StringTable::getOrInternStringHandle(type_name);
					if (const TemplateTypeArg* bound_arg = find_bound_type_arg(type_handle)) {
						if (auto bound_size = try_bound_type_size(*bound_arg)) {
							return EvalResult::from_int(*bound_size);
						}
					}
				}
			}

			// Workaround for parser limitation: when sizeof(arr) is parsed where arr is an
			// array variable, the parser may incorrectly parse it as a type.
			// If size_in_bits is 0, try looking up the identifier in the symbol table.
			if (type_spec.size_in_bits() == 0 && type_spec.token().type() == Token::Type::Identifier && context.symbols) {
				std::string_view identifier = type_spec.token().value();

				// Look up the identifier in the symbol table (local first, then global)
				std::optional<ASTNode> symbol = context.symbols->lookup(identifier);
				if (!symbol.has_value() && context.global_symbols) {
					symbol = context.global_symbols->lookup(identifier);
				}
				if (symbol.has_value()) {
					const DeclarationNode* decl = get_decl_from_symbol(*symbol);
					if (decl) {
						// The declaration's complete type, including an omitted outer
						// array bound, is the canonical shape. A pointer-to-array
						// entity such as T (*p)[N] stays a scalar pointer.
						const TypeSpecifierNode declared_type = declaredSizeofTypeSpecifier(*decl, context);
						if (hasUnrepresentedArrayShape(*decl, declared_type)) {
							return EvalResult::error("sizeof operand has an unresolved array bound", EvalErrorType::NotConstantExpression, DiagnosticId::IncompleteSizeofOperand);
						}
						if (declared_type.has_unsized_outer_array_dimension()) {
							return EvalResult::error("sizeof operand is an array of unknown bound", EvalErrorType::NotConstantExpression, DiagnosticId::IncompleteSizeofOperand);
						}
						if (declared_type.is_array() || declared_type.has_ordered_declarator()) {
							if (const std::optional<size_t> array_size = tryGetConstexprTypeSizeBytes(declared_type);
								array_size.has_value()) {
								return EvalResult::from_int(static_cast<long long>(*array_size));
							}
							return EvalResult::error("sizeof operand has an incomplete array type", EvalErrorType::NotConstantExpression, DiagnosticId::IncompleteSizeofOperand);
						}

						// Not an array, just return the variable's type size
						size_t var_size = get_typespec_size_bytes(declared_type);
						if (var_size > 0) {
							return EvalResult::from_int(static_cast<long long>(var_size));
						}
					}
				}

				// If not found in symbol table and we're in a template class member function,
				// try to resolve as a template parameter from the struct name
				if (!symbol.has_value() && context.struct_info) {
					std::string_view struct_name = StringTable::getStringView(context.struct_info->getName());

					// Parse the struct name to extract template arguments
					// e.g., "Container_int" -> T = int (4 bytes), "Processor_char" -> T = char (1 byte)
					// For variadic templates like "List_int_char", try all arguments in order
					// Pointer types have "P" suffix: "Container_intP" -> T = int* (8 bytes)
					// Reference types have "R" or "RR" suffix: "Container_intR" -> T = int& (sizeof returns size of int)

					// Find the first underscore (start of template arguments)
					size_t first_underscore = struct_name.find('_');
					if (first_underscore != std::string_view::npos && first_underscore + 1 < struct_name.size()) {
						// Extract all template arguments by splitting on underscores
						std::vector<std::string_view> template_args;
						size_t start = first_underscore + 1;
						while (start < struct_name.size()) {
							size_t next = struct_name.find('_', start);
							if (next == std::string_view::npos) {
								template_args.push_back(struct_name.substr(start));
								break;
							} else {
								template_args.push_back(struct_name.substr(start, next - start));
								start = next + 1;
							}
						}

						// Try each template argument in order until we find one with a valid size
						// For templates like List<Tp, Up...>, the first argument corresponds to Tp
						for (const auto& type_suffix_raw : template_args) {
							std::string_view type_suffix = type_suffix_raw;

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
								return EvalResult::from_int(8);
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
												return EvalResult::from_int(static_cast<long long>(base_size * array_count));
											}
										}
									}
								}
								// Failed to parse array dimensions - fall through
							} else {
								// Map common type suffixes to their sizes
								// Note: Must match the output of TemplateTypeArg::toString() in TemplateRegistry.h
								// This logic is duplicated in CodeGen.h::resolveTemplateSizeFromStructName
								size_t param_size_bytes = 0;
								if (type_suffix == "int")
									param_size_bytes = 4;
								else if (type_suffix == "char")
									param_size_bytes = 1;
								else if (type_suffix == "short")
									param_size_bytes = 2;
								else if (type_suffix == "long")
									param_size_bytes = get_long_size_bits() / 8;
								else if (type_suffix == "float")
									param_size_bytes = 4;
								else if (type_suffix == "double")
									param_size_bytes = 8;
								else if (type_suffix == "bool")
									param_size_bytes = 1;
								else if (type_suffix == "uint")
									param_size_bytes = 4;
								else if (type_suffix == "uchar")
									param_size_bytes = 1;
								else if (type_suffix == "ushort")
									param_size_bytes = 2;
								else if (type_suffix == "ulong")
									param_size_bytes = get_long_size_bits() / 8;
								else if (type_suffix == "ulonglong")
									param_size_bytes = 8;
								else if (type_suffix == "longlong")
									param_size_bytes = 8;

								if (param_size_bytes > 0) {
									return EvalResult::from_int(static_cast<long long>(param_size_bytes));
								}
							}
						} // End of for loop over template_args
					}
				}
			}

			const std::optional<size_t> size_in_bytes_opt = tryGetConstexprTypeSizeBytes(type_spec);
			unsigned long long size_in_bytes = size_in_bytes_opt.has_value() ? static_cast<unsigned long long>(*size_in_bytes_opt) : 0;
			// sizeof never returns 0 in valid C++ (sizeof(char) == 1, all complete types >= 1).
			// A zero result indicates an incomplete or template-dependent type.
			// Before returning an error, try template bindings from the active environment.
			if (size_in_bytes == 0) {
				std::string_view type_name = type_spec.token().value();
				auto try_bound_size = [&](const TemplateTypeArg& arg) -> std::optional<unsigned long long> {
					if (!arg.isTypeArgument()) {
						return std::nullopt;
					}
					const TypeSpecifierNode bound_spec = makeTypeSpecifierFromTemplateTypeArg(arg, type_spec.token());
					if (auto size_opt = tryGetConstexprTypeSizeBytes(bound_spec); size_opt.has_value()) {
						return static_cast<unsigned long long>(*size_opt);
					}
					// An array argument's size is its canonical array shape; the
					// element type must not stand in for an unresolved bound.
					if (arg.is_array || arg.pointee_array_declarator) {
						return std::nullopt;
					}
					if (arg.type_index.is_valid()) {
						if (const TypeInfo* type_info = tryGetTypeInfo(arg.type_index); type_info != nullptr) {
							size_t size_bytes = toSizeT(type_info->sizeInBytes());
							if (size_bytes > 0) {
								return static_cast<unsigned long long>(size_bytes);
							}
						}
					}
					TypeCategory bound_category = arg.type_index.is_valid()
						? arg.type_index.category()
						: arg.category();
					size_t fallback_size = get_type_size_bits(bound_category) / 8;
					if (fallback_size > 0) {
						return static_cast<unsigned long long>(fallback_size);
					}
					return std::nullopt;
				};

				if (!type_name.empty()) {
					const StringHandle type_handle = StringTable::getOrInternStringHandle(type_name);
					if (const TemplateTypeArg* bound_arg = find_bound_type_arg(type_handle)) {
						if (auto bound_size = try_bound_size(*bound_arg)) {
							return EvalResult::from_int(static_cast<long long>(*bound_size));
						}
					}
				}
			}
			if (size_in_bytes == 0) {
				return EvalResult::error(
					"sizeof evaluated to 0 for type '" + std::string(type_spec.token().value()) + "' (incomplete or dependent type)",
					EvalErrorType::TemplateDependentExpression);
			}
			return EvalResult::from_int(static_cast<long long>(size_in_bytes));
		}
	} else {
		// sizeof(expression) - determine the size from the expression's type
		const auto& expr_node = sizeof_expr.type_or_expr();
		if (expr_node.is<ExpressionNode>()) {
			const ExpressionNode& expr = expr_node.as<ExpressionNode>();
			std::optional<TypeSpecifierNode> expression_type =
				tryGetConstexprExpressionTypeForTypeTraits(expr_node, context);
			if (expression_type.has_value() &&
				(expression_type->has_ordered_declarator() ||
				 expression_type->is_array() ||
				 expression_type->has_pointee_array_declarator() ||
				 expression_type->has_unsized_outer_array_dimension())) {
				if (auto size_in_bytes =
						tryGetConstexprTypeSizeBytes(*expression_type);
					size_in_bytes.has_value()) {
					return EvalResult::from_int(
						static_cast<long long>(*size_in_bytes));
				}
			}
			if (const std::optional<size_t> canonical_size = context.semanticAnalysis().getExpressionSizeBytes(expr_node);
				canonical_size.has_value()) {
				return EvalResult::from_int(static_cast<long long>(*canonical_size));
			}

			// Handle identifier - get type from its declaration
			if (std::holds_alternative<IdentifierNode>(expr)) {
				const auto& id_node = std::get<IdentifierNode>(expr);
				if (context.struct_node != nullptr) {
					for (const StructMemberDecl& member : context.struct_node->members()) {
						const DeclarationNode* member_decl = nullptr;
						if (member.declaration.is<DeclarationNode>()) {
							member_decl = &member.declaration.as<DeclarationNode>();
						} else if (member.declaration.is<VariableDeclarationNode>()) {
							member_decl = &member.declaration.as<VariableDeclarationNode>().declaration();
						}
						if (member_decl == nullptr ||
							member_decl->identifier_token().handle() != id_node.nameHandle()) {
							continue;
						}

						size_t member_size_bytes =
							get_typespec_size_bytes(member_decl->type_specifier_node());
						if (member_decl->has_outer_array_extents()) {
							if (member_decl->array_dimensions().empty()) {
								return EvalResult::error(
									"sizeof: class member array has no complete bounds",
									EvalErrorType::TemplateDependentExpression);
							}
							for (const ASTNode& dimension : member_decl->array_dimensions()) {
								const EvalResult bound = Evaluator::evaluate(dimension, context);
								if (!bound.success() || bound.as_int() <= 0) {
									return EvalResult::error(
										"sizeof: class member array has an incomplete bound",
										EvalErrorType::TemplateDependentExpression);
								}
								const size_t extent = static_cast<size_t>(bound.as_int());
								if (member_size_bytes >
									std::numeric_limits<size_t>::max() / extent) {
									return EvalResult::error(
										"sizeof class member array size overflow in constant expression");
								}
								member_size_bytes *= extent;
							}
						}
						if (member_size_bytes == 0) {
							return EvalResult::error(
								"sizeof: class member has an incomplete or dependent type",
								EvalErrorType::TemplateDependentExpression);
						}
						return EvalResult::from_int(static_cast<long long>(member_size_bytes));
					}
				}

				// Look up the identifier in the symbol table (local first, then global)
				if (context.symbols) {
					auto symbol = context.symbols->lookup(id_node.name());
					if (!symbol.has_value() && context.global_symbols) {
						symbol = context.global_symbols->lookup(id_node.name());
					}
					if (symbol.has_value()) {
						// Get the declaration and extract the type
						const DeclarationNode* decl = get_decl_from_symbol(*symbol);

						if (decl) {
							// The declaration's complete type, including an omitted
							// outer array bound, is the canonical shape. A
							// pointer-to-array entity such as T (*p)[N] stays a
							// scalar pointer.
							const TypeSpecifierNode declared_type = declaredSizeofTypeSpecifier(*decl, context);
							if (hasUnrepresentedArrayShape(*decl, declared_type)) {
								return EvalResult::error("sizeof operand has an unresolved array bound", EvalErrorType::NotConstantExpression, DiagnosticId::IncompleteSizeofOperand);
							}
							if (declared_type.has_unsized_outer_array_dimension()) {
								return EvalResult::error("sizeof operand is an array of unknown bound", EvalErrorType::NotConstantExpression, DiagnosticId::IncompleteSizeofOperand);
							}
							if (declared_type.is_array() || declared_type.has_ordered_declarator()) {
								if (const std::optional<size_t> array_size = tryGetConstexprTypeSizeBytes(declared_type);
									array_size.has_value()) {
									return EvalResult::from_int(static_cast<long long>(*array_size));
								}
								return EvalResult::error("sizeof operand has an incomplete array type", EvalErrorType::NotConstantExpression, DiagnosticId::IncompleteSizeofOperand);
							}
							return EvalResult::from_int(static_cast<long long>(get_typespec_size_bytes(declared_type)));
						}
					}
				}

				// If we couldn't look up the identifier, return error
				return EvalResult::error("sizeof: identifier not found in symbol table");
			}

			// For numeric literals, we can determine the size from the literal itself
			if (const auto* lit = std::get_if<NumericLiteralNode>(&expr)) {
				unsigned long long size_in_bytes = lit->sizeInBits() / 8;
				return EvalResult::from_int(static_cast<long long>(size_in_bytes));
			}

			// Handle array subscript: sizeof(arr[index])
			// For single dimension: returns element size
			// For multidimensional (e.g. int arr[3][4]): sizeof(arr[0]) returns sizeof(int[4]) = 16
			if (std::holds_alternative<ArraySubscriptNode>(expr)) {
				const auto& array_subscript = std::get<ArraySubscriptNode>(expr);
				const ASTNode& array_expr_node = array_subscript.array_expr();

				// Check if the array expression is an identifier
				if (array_expr_node.is<ExpressionNode>()) {
					const ExpressionNode& array_expr = array_expr_node.as<ExpressionNode>();
					if (std::holds_alternative<IdentifierNode>(array_expr)) {
						const auto& id_node = std::get<IdentifierNode>(array_expr);

						// Look up the array identifier in the symbol table
						if (context.symbols) {
							auto symbol = context.symbols->lookup(id_node.name());
							if (!symbol.has_value() && context.global_symbols != nullptr &&
								context.global_symbols != context.symbols) {
								symbol = context.global_symbols->lookup(id_node.name());
							}
							if (symbol.has_value()) {
								const DeclarationNode* decl = get_decl_from_symbol(*symbol);
								if (decl && decl->is_array()) {
									const auto& array_type_spec = decl->type_specifier_node();
									// Get element size by creating a copy without array dimensions
									TypeSpecifierNode element_type_spec = array_type_spec;
									element_type_spec.set_array_dimensions({});
									size_t element_size = get_typespec_size_bytes(element_type_spec);

									// For multidimensional arrays, calculate sub-array size
									std::vector<size_t> extent_storage;
									const std::span<const size_t> dims = copyRequiredArrayExtents(requireFrontendContext().canonicalTypes(), array_type_spec, extent_storage);
									if (dims.size() > 1) {
										// Calculate size of sub-array: element_size * product of dims[1..]
										size_t sub_array_count = 1;
										bool all_evaluated = true;
										for (size_t i = 1; i < dims.size(); ++i) {
											if (dims[i] == 0 || dims[i] > std::numeric_limits<size_t>::max() / sub_array_count) {
												all_evaluated = false;
												break;
											}
											sub_array_count *= dims[i];
										}
										if (all_evaluated && element_size > 0) {
											return EvalResult::from_int(static_cast<long long>(element_size * sub_array_count));
										}
									} else {
										// Single dimension array, return element size
										if (element_size > 0) {
											return EvalResult::from_int(static_cast<long long>(element_size));
										}
									}
								}
							}
						}
					}
				}
			}

			if (auto expr_type_opt = tryGetConstexprExpressionTypeForTypeTraits(expr_node, context); expr_type_opt.has_value()) {
				if (auto size_in_bytes_opt = tryGetConstexprTypeSizeBytes(*expr_type_opt); size_in_bytes_opt.has_value()) {
					return EvalResult::from_int(static_cast<long long>(*size_in_bytes_opt));
				}
				return EvalResult::error("sizeof operand has incomplete or dependent type", EvalErrorType::TemplateDependentExpression);
			}

			return EvalResult::error("sizeof with complex expression not yet supported in constexpr");
		}
	}

	return EvalResult::error("Invalid sizeof operand");
}

EvalResult Evaluator::evaluate_alignof(const AlignofExprNode& alignof_expr, EvaluationContext& context) {
	// alignof is always a constant expression
	// Get the actual alignment from the type
	if (alignof_expr.is_type()) {
		// alignof(type) - get alignment from TypeSpecifierNode
		const auto& type_node = alignof_expr.type_or_expr();
		if (type_node.is<TypeSpecifierNode>()) {
			const auto& type_spec = type_node.as<TypeSpecifierNode>();

			// C++20 [expr.alignof]: a pointer or reference object is always a
			// 64-bit aligned entity on x64, whatever its pointee.
			if (type_spec.runtime_pointer_depth() > 0 ||
				type_spec.reference_qualifier() != ReferenceQualifier::None) {
				return EvalResult::from_int(8);
			}

			// For struct types, look up alignment from type info
			if (type_spec.category() == TypeCategory::Struct) {
				TypeIndex type_index = type_spec.type_index();
				if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
					const StructTypeInfo* struct_info = type_info->getStructInfo();
					if (struct_info) {
						return EvalResult::from_int(static_cast<long long>(struct_info->alignment));
					}
				}
				return EvalResult::error("Struct alignment not available");
			}

			if (auto alignment_opt = tryGetConstexprTypeAlignment(type_spec); alignment_opt.has_value()) {
				return EvalResult::from_int(static_cast<long long>(*alignment_opt));
			}
			return EvalResult::error("Alignment not available for type");
		}
	} else {
		// alignof(expression) - determine the alignment from the expression's type
		const auto& expr_node = alignof_expr.type_or_expr();
		if (expr_node.is<ExpressionNode>()) {
			const ExpressionNode& expr = expr_node.as<ExpressionNode>();

			// Handle identifier - get type from its declaration
			if (std::holds_alternative<IdentifierNode>(expr)) {
				const auto& id_node = std::get<IdentifierNode>(expr);

				// Look up the identifier in the symbol table
				if (context.symbols) {
					auto symbol = context.symbols->lookup(id_node.name());
					if (symbol.has_value()) {
						// Get the declaration and extract the type
						const DeclarationNode* decl = get_decl_from_symbol(*symbol);

						if (decl) {
							const auto& type_node = decl->type_node();
							if (type_node.is<TypeSpecifierNode>()) {
								const auto& type_spec = type_node.as<TypeSpecifierNode>();

								// C++20 [expr.alignof]: a pointer or reference
								// object is always a 64-bit aligned entity on
								// x64, whatever its pointee.
								if (type_spec.runtime_pointer_depth() > 0 ||
									type_spec.reference_qualifier() != ReferenceQualifier::None) {
									return EvalResult::from_int(8);
								}

								// Handle struct types
								if (type_spec.category() == TypeCategory::Struct) {
									TypeIndex type_index = type_spec.type_index();
									if (const TypeInfo* type_info = tryGetTypeInfo(type_index)) {
										const StructTypeInfo* struct_info = type_info->getStructInfo();
										if (struct_info) {
											return EvalResult::from_int(static_cast<long long>(struct_info->alignment));
										}
									}
								}

								if (auto alignment_opt = tryGetConstexprTypeAlignment(type_spec); alignment_opt.has_value()) {
									return EvalResult::from_int(static_cast<long long>(*alignment_opt));
								}
								return EvalResult::error("Alignment not available for expression type");
							}
						}
					}
				}

				// If we couldn't look up the identifier, return error
				return EvalResult::error("alignof: identifier not found in symbol table");
			}

			if (auto expr_type_opt = tryGetConstexprExpressionTypeForTypeTraits(expr_node, context); expr_type_opt.has_value()) {
				if (auto alignment_opt = tryGetConstexprTypeAlignment(*expr_type_opt); alignment_opt.has_value()) {
					return EvalResult::from_int(static_cast<long long>(*alignment_opt));
				}
				return EvalResult::error("alignof operand has incomplete or dependent type", EvalErrorType::TemplateDependentExpression);
			}

			return EvalResult::error("alignof with complex expression not yet supported in constexpr");
		}
	}

	return EvalResult::error("Invalid alignof operand");
}

EvalResult Evaluator::evaluate_offsetof(const OffsetofExprNode& offsetof_expr) {
	const TypeSpecifierNode& type_spec = offsetof_expr.type_node();
	if (type_spec.category() != TypeCategory::Struct) {
		return EvalResult::error("offsetof requires a struct type");
	}

	TypeIndex type_index = type_spec.type_index();
	if (!tryGetTypeInfo(type_index)) {
		return EvalResult::error("Invalid type index for struct");
	}

	auto path_result = FlashCpp::resolveOffsetofMemberPath(type_index, offsetof_expr.member_path());
	if (!path_result.success()) {
		return EvalResult::error(path_result.error_message);
	}

	return EvalResult::from_uint(static_cast<unsigned long long>(path_result.total_offset));
}

EvalResult Evaluator::evaluate_noexcept_expr(const NoexceptExprNode& noexcept_expr, EvaluationContext& context) {
	if (!noexcept_expr.expr().is<ExpressionNode>()) {
		return EvalResult::from_bool(false);
	}

	return EvalResult::from_bool(is_expression_noexcept(noexcept_expr.expr().as<ExpressionNode>(), context));
}

EvalResult Evaluator::evaluate_throw_expression(const ThrowExpressionNode& throw_expr) {
	if (throw_expr.is_rethrow()) {
		return EvalResult::error(
			"rethrow expression is not allowed in a constant expression",
			EvalErrorType::NotConstantExpression,
			DiagnosticId::ConstantExpressionThrow);
	}

	return EvalResult::error(
		"throw expression is not allowed in a constant expression",
		EvalErrorType::NotConstantExpression,
		DiagnosticId::ConstantExpressionThrow);
}

bool Evaluator::is_function_decl_noexcept(const FunctionDeclarationNode& func_decl, EvaluationContext& context) {
	if (!func_decl.has_noexcept_expression()) {
		return func_decl.is_noexcept();
	}

	auto eval_result = evaluate(func_decl.noexcept_expression()->node(), context);
	if (!eval_result.success()) {
		return func_decl.is_noexcept();
	}

	return eval_result.as_bool();
}


const FunctionDeclarationNode* Evaluator::resolve_function_call_decl(const CallExprNode& call_expr, EvaluationContext& context) {
	StringHandle function_name_handle = call_expr.callee().declaration().identifier_token().handle();
	auto current_match = find_current_struct_member_function_candidate(
		function_name_handle,
		call_expr.arguments().size(),
		context,
		MemberFunctionLookupMode::LookupOnly,
		false,
		true);
	if (current_match.function) {
		return current_match.function;
	}

	if (!context.symbols) {
		return nullptr;
	}

	auto lookup_function = [&](const SymbolTable* symbols, StringHandle name_handle) -> const FunctionDeclarationNode* {
		if (!symbols || !name_handle.isValid()) {
			return nullptr;
		}

		auto symbol = symbols->lookup(name_handle);
		if (!symbol.has_value()) {
			return nullptr;
		}

		return get_function_decl_node(*symbol);
	};

	if (call_expr.has_qualified_name()) {
		if (const FunctionDeclarationNode* qualified_decl = lookup_function(
				context.symbols,
				StringTable::getOrInternStringHandle(call_expr.qualified_name()))) {
			return qualified_decl;
		}
	}

	if (const FunctionDeclarationNode* direct_decl = lookup_function(context.symbols, function_name_handle)) {
		return direct_decl;
	}

	if (context.global_symbols && context.global_symbols != context.symbols) {
		if (call_expr.has_qualified_name()) {
			if (const FunctionDeclarationNode* qualified_decl = lookup_function(
					context.global_symbols,
					StringTable::getOrInternStringHandle(call_expr.qualified_name()))) {
				return qualified_decl;
			}
		}

		if (const FunctionDeclarationNode* global_decl = lookup_function(context.global_symbols, function_name_handle)) {
			return global_decl;
		}
	}

	return nullptr;
}

EvalResult Evaluator::evaluate_resolved_function_call(
	const FunctionDeclarationNode& func_decl,
	const ChunkedVector<ASTNode>& arguments,
	EvaluationContext& context,
	const std::unordered_map<std::string_view, EvalResult>* outer_bindings /*no default*/) {
	std::string_view func_name = func_decl.decl_node().identifier_token().value();
	if (std::optional<EvalResult> builtin_result =
			try_evaluate_builtin_function_call(func_name, arguments, context)) {
		return *builtin_result;
	}

	const FunctionDeclarationNode* resolved_func = &func_decl;
	if (!resolved_func->get_definition().has_value() &&
		!resolved_func->parent_struct_name().empty()) {
		StringHandle owner_name = StringTable::getOrInternStringHandle(resolved_func->parent_struct_name());
		const TypeInfo* context_owner_type = nullptr;
		if (context.struct_info != nullptr && context.struct_info->own_type_index_.has_value()) {
			context_owner_type = tryGetTypeInfo(*context.struct_info->own_type_index_);
		}
		StringHandle concrete_owner_name = concreteTemplateMemberFunctionOwnerName(owner_name, context_owner_type);
		if (!concrete_owner_name.isValid() && context.struct_type_index.is_valid()) {
			concrete_owner_name = concreteTemplateMemberFunctionOwnerName(owner_name, tryGetTypeInfo(context.struct_type_index));
		}
		if (concrete_owner_name.isValid()) {
			owner_name = concrete_owner_name;
		}
		if (std::optional<ASTNode> materialized = context.semanticAnalysis().ensureMemberFunctionMaterialized(owner_name, *resolved_func);
			materialized.has_value() && materialized->is<FunctionDeclarationNode>()) {
			resolved_func = &materialized->as<FunctionDeclarationNode>();
		}
	}

	if (!resolved_func->is_constexpr() && !resolved_func->is_consteval() &&
		context.storage_duration != ConstExpr::StorageDuration::Static) {
		return EvalResult::error(
			"Function in constant expression must be constexpr or consteval: " + std::string(func_name),
			EvalErrorType::NotConstantExpression,
			DiagnosticId::ConstantExpressionNonConstexprCall);
	}

	const auto& definition = resolved_func->get_definition();
	if (!definition.has_value()) {
		return EvalResult::error("Constexpr function has no body: " + std::string(func_name),
			EvalErrorType::NotConstantExpression, DiagnosticId::ConstantExpressionNonConstexprCall);
	}

	const size_t parameter_count = resolved_func->parameter_nodes().size();
	const size_t min_required = countMinRequiredArgs(*resolved_func);
	if (arguments.size() < min_required || arguments.size() > parameter_count) {
		return EvalResult::error("Function argument count mismatch in constant expression");
	}

	if (outer_bindings) {
		return evaluate_function_call_with_bindings(*resolved_func, arguments, *outer_bindings, context, nullptr);
	}

	std::unordered_map<std::string_view, EvalResult> empty_bindings;
	return evaluate_function_call_with_template_context(*resolved_func, arguments, empty_bindings, context);
}

bool Evaluator::is_expression_noexcept(const ExpressionNode& expr, EvaluationContext& context) {
	if (context.current_depth >= context.max_recursion_depth) {
		return false;
	}

	struct NoexceptDepthGuard {
		EvaluationContext& context;

		explicit NoexceptDepthGuard(EvaluationContext& eval_context)
			: context(eval_context) {
			++context.current_depth;
		}

		~NoexceptDepthGuard() {
			--context.current_depth;
		}
	} depth_guard(context);

	if (std::holds_alternative<BoolLiteralNode>(expr) ||
		std::holds_alternative<NumericLiteralNode>(expr) ||
		std::holds_alternative<StringLiteralNode>(expr)) {
		return true;
	}

	if (std::holds_alternative<IdentifierNode>(expr) ||
		std::holds_alternative<QualifiedIdentifierNode>(expr) ||
		std::holds_alternative<TemplateParameterReferenceNode>(expr) ||
		std::holds_alternative<MemberAccessNode>(expr) ||
		std::holds_alternative<TypeTraitExprNode>(expr) ||
		std::holds_alternative<LambdaExpressionNode>(expr) ||
		std::holds_alternative<NoexceptExprNode>(expr) ||
		std::holds_alternative<SizeofExprNode>(expr) ||
		std::holds_alternative<SizeofPackNode>(expr) ||
		std::holds_alternative<AlignofExprNode>(expr) ||
		std::holds_alternative<OffsetofExprNode>(expr)) {
		return true;
	}

	// Pseudo-destructor calls: noexcept iff the type's destructor is noexcept.
	if (const auto* pseudo_dtor = std::get_if<PseudoDestructorCallNode>(&expr)) {
		if (context.symbols) {
			return isPseudoDestructorCallNoexcept(*pseudo_dtor, *context.symbols);
		}
		return true; // No symbol table — assume noexcept (scalar types)
	}

	if (std::holds_alternative<BinaryOperatorNode>(expr)) {
		const auto& binop = std::get<BinaryOperatorNode>(expr);
		bool lhs_noexcept = !binop.get_lhs().is<ExpressionNode>() ||
							is_expression_noexcept(binop.get_lhs().as<ExpressionNode>(), context);
		bool rhs_noexcept = !binop.get_rhs().is<ExpressionNode>() ||
							is_expression_noexcept(binop.get_rhs().as<ExpressionNode>(), context);
		if (!lhs_noexcept || !rhs_noexcept) {
			return false;
		}
		// An overloaded operator call is only noexcept when its selected
		// declaration is; a built-in operator is noexcept ([expr.unary.noexcept]
		// covers operand evaluation, checked above).
		if (binop.has_resolved_member_operator_overload()) {
			const StructMemberFunction* overload = binop.resolved_member_operator_overload();
			return overload != nullptr && overload->is_noexcept;
		}
		if (binop.has_resolved_free_function_operator_overload()) {
			const FunctionDeclarationNode* overload = binop.resolved_free_function_operator_overload();
			return overload != nullptr && is_function_decl_noexcept(*overload, context);
		}
		return true;
	}

	if (const auto* unary = std::get_if<UnaryOperatorNode>(&expr)) {
		return !unary->get_operand().is<ExpressionNode>() ||
			   is_expression_noexcept(unary->get_operand().as<ExpressionNode>(), context);
	}

	if (std::holds_alternative<TernaryOperatorNode>(expr)) {
		const auto& ternary = std::get<TernaryOperatorNode>(expr);
		bool cond_noexcept = !ternary.condition().is<ExpressionNode>() ||
							 is_expression_noexcept(ternary.condition().as<ExpressionNode>(), context);
		bool true_noexcept = !ternary.true_expr().is<ExpressionNode>() ||
							 is_expression_noexcept(ternary.true_expr().as<ExpressionNode>(), context);
		bool false_noexcept = !ternary.false_expr().is<ExpressionNode>() ||
							  is_expression_noexcept(ternary.false_expr().as<ExpressionNode>(), context);
		return cond_noexcept && true_noexcept && false_noexcept;
	}

	if (const auto* call_expr = std::get_if<CallExprNode>(&expr)) {
		auto trySelectFunctionTemplateSpecialization = [&]() -> const FunctionDeclarationNode* {
			auto tryBuildNoexceptCallArgType = [&](const ASTNode& argument) -> std::optional<TypeSpecifierNode> {
				if (!argument.is<ExpressionNode>()) {
					return std::nullopt;
				}
				const ExpressionNode& argument_expr = argument.as<ExpressionNode>();
				if (const auto* cast = std::get_if<StaticCastNode>(&argument_expr)) {
					return cast->target_type();
				}
				if (const auto* identifier = std::get_if<IdentifierNode>(&argument_expr)) {
					if (context.symbols == nullptr) {
						return std::nullopt;
					}
					std::optional<ASTNode> symbol = context.symbols->lookup(identifier->name());
					if (!symbol.has_value()) {
						return std::nullopt;
					}
					const DeclarationNode* declaration = get_decl_from_symbol(*symbol);
					if (declaration == nullptr) {
						return std::nullopt;
					}
					TypeSpecifierNode type = declaration->type_specifier_node();
					if (!type.is_reference()) {
						type.set_reference_qualifier(ReferenceQualifier::LValueReference);
					}
					return type;
				}
				return std::nullopt;
			};
			OverloadResolutionArgTypeVector arg_types;
			for (const ASTNode& argument : call_expr->arguments()) {
				std::optional<TypeSpecifierNode> arg_type = context.semanticAnalysis().getOverloadResolutionArgType(argument);
				if (!arg_type.has_value()) {
					arg_type = tryBuildNoexceptCallArgType(argument);
				}
				if (!arg_type.has_value()) {
					return nullptr;
				}
				arg_types.push_back(*arg_type);
			}
			if (call_expr->has_qualified_name()) {
				if (std::optional<ASTNode> instantiated = context.parser.templateEngine().tryInstantiateTemplate(call_expr->qualified_name(), arg_types);
					instantiated.has_value()) {
					if (const FunctionDeclarationNode* function_decl =
							get_function_decl_node(*instantiated);
						function_decl != nullptr) {
						return function_decl;
					}
				}
			}
			const std::string_view callee_name =
				call_expr->callee().declaration().identifier_token().value();
			if (callee_name.empty()) {
				return nullptr;
			}
			if (std::optional<ASTNode> instantiated = context.parser.templateEngine().tryInstantiateTemplate(callee_name, arg_types);
				instantiated.has_value()) {
				return get_function_decl_node(*instantiated);
			}
			return nullptr;
		};
		auto tryEvaluateInstantiatedExceptionSpecification = [&]() -> std::optional<bool> {
			auto lookup_template = [&]() -> std::optional<ASTNode> {
				if (call_expr->has_qualified_name()) {
					if (std::optional<ASTNode> templ =
							gTemplateRegistry.lookupTemplate(call_expr->qualified_name());
						templ.has_value()) {
						return templ;
					}
				}
				const std::string_view callee_name =
					call_expr->callee().declaration().identifier_token().value();
				if (callee_name.empty()) {
					return std::nullopt;
				}
				return gTemplateRegistry.lookupTemplate(callee_name);
			};
			std::optional<ASTNode> template_node = lookup_template();
			const TemplateFunctionDeclarationNode* template_func = nullptr;
			const FunctionDeclarationNode* func_decl_ptr = nullptr;
			TemplateParameterVector inferred_template_params;
			if (template_node.has_value() &&
				template_node->is<TemplateFunctionDeclarationNode>()) {
				template_func = &template_node->as<TemplateFunctionDeclarationNode>();
				func_decl_ptr = &template_func->function_decl_node();
			} else if (const FunctionDeclarationNode* parser_target =
					call_expr->callee().function_declaration_or_null();
				parser_target != nullptr) {
				func_decl_ptr = parser_target;
				for (const ASTNode& param_node : parser_target->parameter_nodes()) {
					if (!param_node.is<DeclarationNode>()) {
						continue;
					}
					const TypeSpecifierNode& param_type =
						param_node.as<DeclarationNode>().type_specifier_node();
					StringHandle param_type_name = param_type.token().handle();
					if (!param_type_name.isValid()) {
						continue;
					}
					const bool already_added = std::ranges::any_of(
						inferred_template_params,
						[param_type_name](const TemplateParameterNode& existing) {
							return existing.nameHandle() == param_type_name;
						});
					if (already_added) {
						continue;
					}
					Token param_token(
						Token::Type::Identifier,
						StringTable::getStringView(param_type_name),
						param_type.token().line(),
						param_type.token().column(),
						param_type.token().file_index());
					inferred_template_params.push_back(
						TemplateParameterNode(param_type_name, param_token));
				}
			}
			if (func_decl_ptr == nullptr) {
				return std::nullopt;
			}
			const FunctionDeclarationNode& func_decl = *func_decl_ptr;
			const std::span<const TemplateParameterNode> template_params =
				template_func != nullptr
					? std::span<const TemplateParameterNode>(
						template_func->template_parameters().data(),
						template_func->template_parameters().size())
					: std::span<const TemplateParameterNode>(
						inferred_template_params.data(),
						inferred_template_params.size());
			if (!func_decl.has_noexcept_expression() ||
				func_decl.parameter_nodes().size() != call_expr->arguments().size()) {
				return std::nullopt;
			}
			TemplateArgumentVector deduced_args;
			deduced_args.resize(template_params.size());
			std::vector<bool> deduced(template_params.size(), false);
			for (size_t arg_index = 0; arg_index < call_expr->arguments().size(); ++arg_index) {
				const ASTNode& param_node = func_decl.parameter_nodes()[arg_index];
				if (!param_node.is<DeclarationNode>()) {
					continue;
				}
				const TypeSpecifierNode& param_type =
					param_node.as<DeclarationNode>().type_specifier_node();
				StringHandle param_type_name = param_type.token().handle();
				if (!param_type_name.isValid()) {
					continue;
				}
				size_t template_param_index = SIZE_MAX;
				for (size_t i = 0; i < template_params.size(); ++i) {
					if (template_params[i].nameHandle() == param_type_name) {
						template_param_index = i;
						break;
					}
				}
				if (template_param_index == SIZE_MAX) {
					continue;
				}
				std::optional<TypeSpecifierNode> arg_type;
				arg_type = context.semanticAnalysis().getOverloadResolutionArgType(call_expr->arguments()[arg_index]);

				if (!arg_type.has_value()) {
					const ASTNode& argument = call_expr->arguments()[arg_index];
					if (argument.is<ExpressionNode>()) {
						const ExpressionNode& argument_expr = argument.as<ExpressionNode>();
						if (const auto* cast = std::get_if<StaticCastNode>(&argument_expr)) {
							arg_type = cast->target_type();
						} else if (const auto* identifier = std::get_if<IdentifierNode>(&argument_expr)) {
							if (context.symbols != nullptr) {
								std::optional<ASTNode> symbol = context.symbols->lookup(identifier->name());
								if (symbol.has_value()) {
									if (const DeclarationNode* declaration = get_decl_from_symbol(*symbol)) {
										TypeSpecifierNode type = declaration->type_specifier_node();
										if (!type.is_reference()) {
											type.set_reference_qualifier(ReferenceQualifier::LValueReference);
										}
										arg_type = type;
									}
								}
							}
						}
					}
				}
				if (!arg_type.has_value()) {
					return std::nullopt;
				}
				TypeSpecifierNode deduced_type = *arg_type;
				if (param_type.is_reference()) {
					deduced_type.set_reference_qualifier(ReferenceQualifier::None);
				}
				deduced_args[template_param_index] = TemplateTypeArg(deduced_type);
				deduced[template_param_index] = true;
			}
			if (std::ranges::any_of(deduced, [](bool value) { return !value; })) {
				return std::nullopt;
			}
			ASTNode substituted_noexcept = context.parser.templateEngine().substituteTemplateParameters(
				func_decl.noexcept_expression()->node(),
				template_params,
				std::span<const TemplateTypeArg>(deduced_args.data(), deduced_args.size()));
			auto eval_result = evaluate(substituted_noexcept, context);
			if (!eval_result.success()) {
				return std::nullopt;
			}
			return eval_result.as_bool();
		};
		// A member call on a class-template specialization can keep the pattern
		// member as its callee. Resolve that pattern to the instantiated member
		// through the receiver's type so its noexcept answer is authoritative.
		auto tryResolveReceiverMemberNoexcept = [&]() -> std::optional<bool> {
			const CallInfo call_info = CallInfo::from(*call_expr);
			const std::optional<TypeSpecifierNode> receiver_type = publishedConstantOverloadArgType(call_info.receiver, context);
			return tryResolveInstantiatedMemberNoexcept(call_info, receiver_type);
		};
		if (std::optional<bool> template_noexcept =
				tryEvaluateInstantiatedExceptionSpecification();
			template_noexcept.has_value()) {
			return *template_noexcept;
		}
		if (const FunctionDeclarationNode* function_decl =
				trySelectFunctionTemplateSpecialization();
			function_decl != nullptr) {
			return is_function_decl_noexcept(*function_decl, context);
		}
		if (const FunctionDeclarationNode* function_decl = getParserStoredDirectCallTarget(*call_expr)) {
			if (function_decl->has_noexcept_expression()) {
				if (std::optional<bool> member_noexcept = tryResolveReceiverMemberNoexcept();
					member_noexcept.has_value()) {
					return *member_noexcept;
				}
			}
			return is_function_decl_noexcept(*function_decl, context);
		}
		if (call_expr->has_definition_lookup_record()) {
			const FunctionCallDefinitionLookupRecord& record =
				call_expr->definition_lookup_record().value();
			if (record.resolved_function != nullptr) {
				return is_function_decl_noexcept(*record.resolved_function, context);
			}
			OverloadResolutionArgTypeVector arg_types;
			bool collected_arg_types = true;
			for (const ASTNode& argument : call_expr->arguments()) {
				std::optional<TypeSpecifierNode> arg_type = context.semanticAnalysis().getOverloadResolutionArgType(argument);
				if (!arg_type.has_value()) {
					collected_arg_types = false;
					break;
				}
				arg_types.push_back(*arg_type);
			}
			if (collected_arg_types) {
				if (auto resolved_target = context.parser.templateEngine().resolveDefinitionBoundOrdinaryCall(record, arg_types, call_expr->arguments());
					resolved_target.has_value()) {
					if (const FunctionDeclarationNode* function_decl = get_function_decl_node(*resolved_target);
						function_decl != nullptr) {
						return is_function_decl_noexcept(*function_decl, context);
					}
				}
			}
		}
		if (const FunctionDeclarationNode* function_decl = resolve_function_call_decl(*call_expr, context);
			function_decl != nullptr && function_decl->has_noexcept_expression()) {
			if (std::optional<bool> member_noexcept = tryResolveReceiverMemberNoexcept();
				member_noexcept.has_value()) {
				return *member_noexcept;
			}
		}
		const FunctionDeclarationNode* function_decl = resolve_function_call_decl(*call_expr, context);
		return function_decl && is_function_decl_noexcept(*function_decl, context);
	}

	if (const auto* subscript = std::get_if<ArraySubscriptNode>(&expr)) {
		return !subscript->index_expr().is<ExpressionNode>() ||
			   is_expression_noexcept(subscript->index_expr().as<ExpressionNode>(), context);
	}

	if (const auto* cast = std::get_if<StaticCastNode>(&expr)) {
		if (!cast->expr().is<ExpressionNode>()) {
			return true;
		}
		const ExpressionNode& operand = cast->expr().as<ExpressionNode>();
		if (!is_expression_noexcept(operand, context)) {
			return false;
		}
		// A class operand converted to the target type runs a user-defined
		// conversion function whose exception specification decides the result.
		std::optional<TypeSpecifierNode> operand_type = publishedConstantOverloadArgType(cast->expr(), context);
		if (operand_type.has_value()) {
			operand_type->limit_pointer_depth(0);
			operand_type->set_reference_qualifier(ReferenceQualifier::None);
			if (const StructTypeInfo* struct_info = tryGetStructTypeInfo(operand_type->type_index())) {
				const TypeIndex target = getCanonicalConversionTargetType(cast->target_type());
				const StructMemberFunction* conversion = nullptr;
				for (const StructMemberFunction& member : struct_info->member_functions) {
					if (!member.is_conversion_operator() || member.conversion_target_type != target) {
						continue;
					}
					if (conversion != nullptr) {
						conversion = nullptr;  // ambiguous: fall back break;
					}
					conversion = &member;
				}
				if (conversion != nullptr) {
					return conversion->is_noexcept;
				}
			}
		}

		return true;
	}

	if (const auto* cast = std::get_if<ConstCastNode>(&expr)) {
		return !cast->expr().is<ExpressionNode>() ||
			   is_expression_noexcept(cast->expr().as<ExpressionNode>(), context);
	}

	if (const auto* cast = std::get_if<ReinterpretCastNode>(&expr)) {
		return !cast->expr().is<ExpressionNode>() ||
			   is_expression_noexcept(cast->expr().as<ExpressionNode>(), context);
	}

	if (const auto* constructor_call = std::get_if<ConstructorCallNode>(&expr)) {
		// A class constructor call runs the selected constructor; a functional
		// cast to a non-class type is a no-op conversion. Argument evaluation is
		// not counted here (see the call branch).
		if (const ConstructorDeclarationNode* selected = constructor_call->resolved_constructor()) {
			return selected->is_noexcept();
		}
		const TypeSpecifierNode& target = constructor_call->type_node();
		if (!is_struct_type(target.category())) {
			return true;
		}
		if (const StructTypeInfo* struct_info = tryGetStructTypeInfo(target.type_index())) {
			if (constructor_call->arguments().empty()) {
				if (const StructMemberFunction* default_constructor = struct_info->findDefaultConstructor()) {
					return default_constructor->is_noexcept;
				}
				return false;
			}
			// Argument-bearing: prefer the unique user-provided same-arity
			// constructor (the implicit copy/move constructors share its arity);
			// otherwise a sole same-arity constructor, else stay conservative.
			const size_t argument_count = constructor_call->arguments().size();
			const ConstructorDeclarationNode* user_match = nullptr;
			size_t user_count = 0;
			const ConstructorDeclarationNode* sole_match = nullptr;
			size_t total_count = 0;
			for (const StructMemberFunction& member : struct_info->member_functions) {
				if (!member.is_constructor || !member.function_decl.is<ConstructorDeclarationNode>()) {
					continue;
				}
				const ConstructorDeclarationNode& candidate = member.function_decl.as<ConstructorDeclarationNode>();
				if (candidate.parameter_nodes().size() != argument_count) {
					continue;
				}
				total_count++;
				sole_match = &candidate;
				if (!candidate.is_implicit() && !candidate.is_explicitly_defaulted()) {
					user_count++;
					user_match = &candidate;
				}
			}
			if (user_count == 1) {
				return user_match->is_noexcept();
			}
			if (total_count == 1) {
				return sole_match->is_noexcept();
			}
		}
		return false;
	}

	if (std::holds_alternative<DynamicCastNode>(expr) ||
		std::holds_alternative<TypeidNode>(expr) ||
		std::holds_alternative<NewExpressionNode>(expr) ||
		std::holds_alternative<DeleteExpressionNode>(expr) ||
		std::holds_alternative<FoldExpressionNode>(expr) ||
		std::holds_alternative<ThrowExpressionNode>(expr)) {
		return false;
	}

	return false;
}

EvalResult Evaluator::evaluate_constructor_call(const ConstructorCallNode& ctor_call, EvaluationContext& context) {
	// Constructor calls like float(3.14), int(100), double(2.718), or type_identity<int>{}
	// These are essentially type conversions/casts in constant expressions
	// Get the argument(s)
	const auto& args = ctor_call.arguments();

	// Get the target type
	const TypeSpecifierNode& type_spec = ctor_call.type_node();

	// Handle empty constructor calls (default/value initialization): Type{}
	if (args.size() == 0) {
		if (type_spec.runtime_pointer_depth() > 0) {
			EvalResult result = EvalResult::from_uint(0);
			result.set_exact_type(type_spec);
			return result;
		}
		if (is_struct_type(type_spec.category())) {
			return materialize_constructor_object_value(ctor_call, context);
		}
		if (type_spec.category() == TypeCategory::TypeAlias) {
			if (const TypeInfo* alias_info = tryGetTypeInfo(type_spec.type_index())) {
				if (const StructTypeInfo* struct_info = alias_info->getStructInfo()) {
					auto ctor_result = try_materialize_struct_from_ctor_args(
						struct_info,
						type_spec.type_index(),
						ctor_call.arguments(),
						context,
						false,
						nullptr,
						nullptr,
						false);
					if (ctor_result.has_value()) {
						return *ctor_result;
					}
				}
			}
		}

		// For struct types, this is valid - it's default initialization
		// Return a success result with default value (0 for integers, false for bool, etc.)
		// This allows the constructor call to be used for template argument deduction
		switch (type_spec.category()) {
		case TypeCategory::Bool: {
			EvalResult result = EvalResult::from_bool(false);
			result.set_exact_type(type_spec);
			return result;
		}
		case TypeCategory::Char:
		case TypeCategory::Short:
		case TypeCategory::Int:
		case TypeCategory::Long:
		case TypeCategory::LongLong: {
			EvalResult result = EvalResult::from_int(0);
			result.set_exact_type(type_spec);
			return result;
		}
		case TypeCategory::UnsignedChar:
		case TypeCategory::UnsignedShort:
		case TypeCategory::UnsignedInt:
		case TypeCategory::UnsignedLong:
		case TypeCategory::UnsignedLongLong: {
			EvalResult result = EvalResult::from_uint(0);
			result.set_exact_type(type_spec);
			return result;
		}
		case TypeCategory::Char8:
		case TypeCategory::Char16:
		case TypeCategory::Char32: {
			EvalResult result = EvalResult::from_uint(0);
			result.set_exact_type(type_spec);
			return result;
		}
		case TypeCategory::WChar: {
			// wchar_t is signed on LP64, unsigned on LLP64
			EvalResult result = (g_target_data_model == TargetDataModel::LLP64)
									? EvalResult::from_uint(0)
									: EvalResult::from_int(0);
			result.set_exact_type(type_spec);
			return result;
		}
		case TypeCategory::Float:
		case TypeCategory::Double:
		case TypeCategory::LongDouble: {
			EvalResult result = EvalResult::from_double(0.0);
			result.set_exact_type(type_spec);
			return result;
		}
		case TypeCategory::Struct:
		case TypeCategory::UserDefined: {
			return EvalResult::error("Failed to materialize default-constructed struct object");
		}
		case TypeCategory::TypeAlias: {
			// Resolve the alias to determine the correct zero-init representation.
			// An alias to an unsigned type (e.g., using size_type = unsigned long long)
			// should produce from_uint(0), not from_int(0).
			TypeIndex ti = type_spec.type_index();
			if (const TypeInfo* alias_info = tryGetTypeInfo(ti)) {
				TypeCategory resolved = alias_info->category();
				if (resolved == TypeCategory::Struct || resolved == TypeCategory::UserDefined) {
					return EvalResult::error("Failed to materialize default-constructed aliased struct object");
				}
				if (is_unsigned_integer_type(resolved)) {
					EvalResult result = EvalResult::from_uint(0);
					result.set_exact_type(type_spec);
					return result;
				}
				if (isFloatingPointType(resolved)) {
					EvalResult result = EvalResult::from_double(0.0);
					result.set_exact_type(type_spec);
					return result;
				}
				if (resolved == TypeCategory::Bool) {
					EvalResult result = EvalResult::from_bool(false);
					result.set_exact_type(type_spec);
					return result;
				}
			}
			// Unresolvable alias — fall back to signed zero with exact type metadata
			EvalResult result = EvalResult::from_int(0);
			result.set_exact_type(type_spec);
			return result;
		}
		default:
			return EvalResult::error("Unsupported type for default construction in constant expression");
		}
	}

	// Handle struct types with arguments: delegate to materialize_constructor_object_value
	// which first attempts user-defined constructor matching and falls back to aggregate
	// initialization only when no matching constructor is found.
	if (is_struct_type(type_spec.category()) && type_spec.runtime_pointer_depth() == 0) {
		return materialize_constructor_object_value(ctor_call, context);
	}

	// For basic type conversions with 1 argument: Type(value)
	if (args.size() != 1) {
		return EvalResult::error("Constructor call must have 0 or 1 arguments for constant evaluation");
	}

	EvalResult arg_result = evaluate(args[0], context);
	if (!arg_result.success()) {
		return arg_result;
	}

	if (BuiltinListInitNarrowing::isBraceConstructedBuiltin(ctor_call)) {
		TypeCategory source_category = BuiltinListInitNarrowing::effectiveScalarCategory(arg_result);
		TypeCategory target_category = BuiltinListInitNarrowing::effectiveScalarCategory(type_spec);
		if (BuiltinListInitNarrowing::isNarrowingConversion(source_category, target_category, arg_result)) {
			return EvalResult::error(
				"Narrowing conversion in direct-list-initialization",
				EvalErrorType::NotConstantExpression,
				DiagnosticId::ConstantExpressionNarrowingConversion);
		}
	}

	return convertEvalResultToTargetType(
		type_spec,
		arg_result,
		"Unsupported type in constructor call for constant evaluation");
}

bool Evaluator::typesMatchIgnoringCvAndRef(const TypeSpecifierNode& lhs, const TypeSpecifierNode& rhs) {
	CanonicalTypeTable& table = requireFrontendContext().canonicalTypes();
	// A probe: both operands import inside one rolled-back transaction, because a
	// similarity question must not publish nodes of its own.
	CanonicalTypeTransaction transaction(table);
	const CanonicalTypeImport left = importCanonicalType(table, lhs);
	const CanonicalTypeImport right = importCanonicalType(table, rhs);
	const bool both_imported = left.status == CanonicalTypeImportStatus::Supported && right.status == CanonicalTypeImportStatus::Supported;
	// A shape the importer leaves unmigrated has no canonical TypeId yet, so the
	// same rule runs over its publication-independent identity structure.
	bool matched;
	if (both_imported) {
		matched = canonicalSimilarIgnoringCvAndRef(table, left.type, right.type);
	} else {
		matched = FlashCpp::canonicalTypeSpecifierSimilarIgnoringCvAndRef(lhs, rhs);
	}
	transaction.rollback();
	return matched;
}

std::optional<TypeSpecifierNode> Evaluator::tryGetExpressionType(
	const EvalResult& result,
	const ASTNode& expr,
	EvaluationContext& context) {
	if (result.exact_type.has_value()) {
		return result.exact_type;
	}
	return tryQueryExpressionType(expr, context);
}

std::optional<TypeSpecifierNode> Evaluator::tryQueryExpressionType(
	const ASTNode& expr,
	EvaluationContext& context) {
	return publishedConstantOperandType(expr, context);
}

EvalResult Evaluator::evaluate_static_cast(const StaticCastNode& cast_node, EvaluationContext& context) {
	// Evaluate static_cast<Type>(expr) and C-style casts in constant expressions

	// Get the target type
	const TypeSpecifierNode& type_spec = cast_node.target_type();

	EvalResult result = evaluate(cast_node.expr(), context);
	if (!result.success()) {
		return result;
	}

	if (auto source_type = tryGetExpressionType(result, cast_node.expr(), context);
		source_type.has_value()) {
		if (typesMatchIgnoringCvAndRef(type_spec, *source_type)) {
			maybe_set_exact_type(result, type_spec);
			return result;
		}
		// A class-to-scalar/enum/pointer static_cast is a user-defined conversion.
		// This evaluator does not fold conversion operators, so report the operand
		// as non-constant and let expression lowering call the selected operator.
		if (source_type->category() == TypeCategory::Struct &&
			type_spec.category() != TypeCategory::Struct) {
			return EvalResult::error(
				"class-type static_cast is not a constant expression",
				EvalErrorType::NotConstantExpression);
		}
	}

	return convertEvalResultToTargetType(type_spec, result, "Unsupported type in static_cast for constant evaluation");
}

EvalResult Evaluator::evaluate_const_cast(const ConstCastNode& cast_node, EvaluationContext& context) {
	// Evaluate const_cast<Type>(expr) in constant expressions.
	// Constexpr evaluation preserves the underlying value/pointer/object identity;
	// only the target cv/reference-qualified type metadata changes.
	const TypeSpecifierNode& target_type = cast_node.target_type();
	EvalResult result = evaluate(cast_node.expr(), context);
	if (!result.success()) {
		return result;
	}

	if (auto source_type = tryGetExpressionType(result, cast_node.expr(), context);
		source_type.has_value() &&
		!typesMatchIgnoringCvAndRef(target_type, *source_type)) {
		return EvalResult::error(
			"const_cast in constant expression may only change cv-qualification",
			EvalErrorType::NotConstantExpression,
			DiagnosticId::ConstantExpressionConstCastTypeChange);
	}

	maybe_set_exact_type(result, target_type);
	return result;
}

// Helper: default-initialize a value of the given type (used by new-expression evaluation).
static EvalResult make_default_init(const TypeSpecifierNode& type_spec) {
	if (type_spec.category() == TypeCategory::Bool) {
		EvalResult r = EvalResult::from_bool(false);
		r.set_exact_type(type_spec);
		return r;
	}
	if (is_unsigned_integer_type(type_spec.category())) {
		EvalResult r = EvalResult::from_uint(0);
		r.set_exact_type(type_spec);
		return r;
	}
	if (type_spec.category() == TypeCategory::Float || type_spec.category() == TypeCategory::Double ||
		type_spec.category() == TypeCategory::LongDouble) {
		EvalResult r = EvalResult::from_double(0.0);
		r.set_exact_type(type_spec);
		return r;
	}
	EvalResult r = EvalResult::from_int(0);
	r.set_exact_type(type_spec);
	return r;
}

static TypeSpecifierNode make_member_type_spec(const StructMember& member) {
	TypeSpecifierNode type_spec(
		member.type_index,
		TypeQualifier::None,
		SizeInBits{static_cast<int>(member.size * 8)},
		Token{},
		CVQualifier::None);
	type_spec.set_reference_qualifier(member.reference_qualifier);
	type_spec.add_pointer_levels(member.pointer_depth);
	if (member.pointee_array_declarator) {
		// C++20 [dcl.ptr]/1: the bounds belong to the pointee; the member
		// object is a scalar pointer.
		type_spec.set_pointee_array_declarator(true);
		type_spec.set_pointee_array_dimensions(member.array_dimensions);
	} else if (member.is_array) {
		type_spec.set_array_dimensions(member.array_dimensions);
	}
	if (member.function_signature.has_value()) {
		type_spec.set_function_signature(*member.function_signature);
	}
	return type_spec;
}

static EvalResult make_local_default_init(const TypeSpecifierNode& type_spec, EvaluationContext& context) {
	if (type_spec.is_array()) {
		std::vector<size_t> extent_storage;
		const std::span<const size_t> dims = copyRequiredArrayExtents(requireFrontendContext().canonicalTypes(), type_spec, extent_storage);
		if (dims.empty()) {
			return EvalResult::error("Default-initialized local array is missing dimensions in constexpr evaluation");
		}

		// Container result; the actual element state is stored in array_elements below.
		EvalResult array_result = EvalResult::from_int(0LL);
		array_result.is_array = true;
		array_result.is_indeterminate = false;
		array_result.set_exact_type(type_spec);

		TypeSpecifierNode element_type = type_spec;
		if (dims.size() <= 1) {
			element_type.set_array_dimensions({});
		} else {
			element_type.set_array_dimensions(std::vector<size_t>(dims.begin() + 1, dims.end()));
		}

		array_result.array_elements.reserve(dims[0]);
		for (size_t i = 0; i < dims[0]; ++i) {
			EvalResult element_result = make_local_default_init(element_type, context);
			if (!element_result.success()) {
				return element_result;
			}
			array_result.is_indeterminate = array_result.is_indeterminate || element_result.is_indeterminate;
			array_result.array_elements.push_back(std::move(element_result));
		}

		return array_result;
	}

	if (is_struct_type(type_spec.category())) {
		const TypeInfo* type_info = tryGetTypeInfo(type_spec.type_index());
		if (!type_info) {
			return EvalResult::error("Invalid struct type in constexpr local default initialization");
		}

		const StructTypeInfo* struct_info = type_info->getStructInfo();
		if (!struct_info) {
			return EvalResult::error("Struct type info not found in constexpr local default initialization");
		}

		if (struct_info->hasUserDefinedConstructor()) {
			ChunkedVector<ASTNode> empty_args;
			auto ctor_result = Evaluator::try_materialize_struct_from_ctor_args(
				struct_info,
				type_spec.type_index(),
				empty_args,
				context,
				true,
				nullptr,
				nullptr,
				false);
			if (!ctor_result.has_value()) {
				return EvalResult::error(
					"No matching default constructor for '" +
					std::string(StringTable::getStringView(struct_info->getName())) +
					"' in constexpr evaluation",
					EvalErrorType::NotConstantExpression,
					DiagnosticId::ConstantExpressionNoMatchingConstructor);
			}
			return *ctor_result;
		}

		// Container result; the actual object state is stored in object_member_bindings below.
		EvalResult object_result = EvalResult::from_int(0LL);
		object_result.object_type_index = type_spec.type_index();
		object_result.is_indeterminate = false;
		object_result.set_exact_type(type_spec);

		for (const auto& member : struct_info->members) {
			std::string_view member_name = StringTable::getStringView(member.getName());
			EvalResult member_result;
			if (member.default_initializer.has_value()) {
				member_result = Evaluator::evaluate(*member.default_initializer, context);
			} else {
				member_result = make_local_default_init(make_member_type_spec(member), context);
			}
			if (!member_result.success()) {
				return member_result;
			}
			object_result.is_indeterminate = object_result.is_indeterminate || member_result.is_indeterminate;
			object_result.object_member_bindings[member_name] = std::move(member_result);
		}
		Evaluator::applyDefaultUnionSelections(struct_info, object_result.object_member_bindings, false);

		return object_result;
	}

	EvalResult result = EvalResult::indeterminate();
	result.set_exact_type(type_spec);
	return result;
}

EvalResult Evaluator::evaluate_with_optional_bindings(
	const ASTNode& expr_node,
	EvaluationContext& context,
	const std::unordered_map<std::string_view, EvalResult>* bindings,
	std::unordered_map<std::string_view, EvalResult>* mutable_bindings) {
	if (mutable_bindings) {
		return evaluate_expression_with_bindings(expr_node, *mutable_bindings, context);
	}
	if (bindings) {
		return evaluate_expression_with_bindings_const(expr_node, *bindings, context);
	}
	return evaluate(expr_node, context);
}

// C++20 constexpr new: allocate an object on the constexpr heap and return a pointer to it.
// `bindings` may be non-null when evaluating inside a constexpr function body (for
// evaluating constructor arguments that reference local variables).
EvalResult Evaluator::evaluate_new_expression(
	const NewExpressionNode& new_expr,
	EvaluationContext& context,
	const std::unordered_map<std::string_view, EvalResult>* bindings,
	std::unordered_map<std::string_view, EvalResult>* mutable_bindings) {

	if (!new_expr.type_node().is<TypeSpecifierNode>()) {
		return EvalResult::error("new-expression: expected TypeSpecifierNode for allocated type");
	}
	const TypeSpecifierNode& type_spec = new_expr.type_node().as<TypeSpecifierNode>();

	auto eval_arg = [&](const ASTNode& arg_node) -> EvalResult {
		return evaluate_with_optional_bindings(arg_node, context, bindings, mutable_bindings);
	};

	if (new_expr.is_array()) {
		// new T[n]: allocate an array of elements according to the selected initialization form
		if (!new_expr.size_expr().has_value()) {
			return EvalResult::error("new[]: missing array size expression");
		}
		auto size_result = eval_arg(*new_expr.size_expr());
		if (!size_result.success())
			return size_result;
		int64_t n = size_result.as_int();
		if (n < 0) {
			return EvalResult::error("new[]: negative array size in constant expression");
		}
		if (static_cast<size_t>(n) > context.max_steps) {
			return EvalResult::error(
				"new[]: array size exceeds constexpr evaluation limit",
				EvalErrorType::NotConstantExpression,
				DiagnosticId::ConstantExpressionEvaluationLimit);
		}
		EvalResult array_result = EvalResult::from_int(0LL);
		array_result.is_array = true;
		array_result.array_elements.reserve(static_cast<size_t>(n));
		if (is_struct_type(type_spec.category())) {
			// Struct/class arrays must carry full object state so member calls and
			// delete[] destructor dispatch can operate on real object bindings.
			// Reuse local default-init materialization for each element.
			for (int64_t i = 0; i < n; ++i) {
				EvalResult element_result = make_local_default_init(type_spec, context);
				if (!element_result.success()) {
					return element_result;
				}
				array_result.array_elements.push_back(std::move(element_result));
			}
		} else {
			EvalResult element_init;
			if (new_expr.has_value_init()) {
				element_init = make_default_init(type_spec);
			} else {
				element_init = EvalResult::indeterminate();
				element_init.set_exact_type(type_spec);
			}
			array_result.array_elements.assign(static_cast<size_t>(n), element_init);
		}
		StringHandle heap_key = context.alloc_heap_slot();
		context.constexpr_heap[heap_key] = {std::move(array_result), false, true};
		return EvalResult::from_pointer(heap_key);
	}

	// Non-array new: new T or new T(args)
	const auto& ctor_args = new_expr.constructor_args();

	// Handle struct/class types via the constructor materialization path.
	if (is_struct_type(type_spec.category())) {
		TypeIndex type_index = type_spec.type_index();
		const TypeInfo* type_info = tryGetTypeInfo(type_index);
		if (!type_info) {
			return EvalResult::error("new-expression: invalid struct type index");
		}
		const StructTypeInfo* struct_info = type_info->getStructInfo();
		if (!struct_info) {
			return EvalResult::error("new-expression: type is not a struct/class");
		}

		EvalResult object_result = EvalResult::from_int(0LL);
		object_result.object_type_index = type_index;
		auto make_zero_member_value = [](TypeCategory member_type) -> EvalResult {
			if (isFloatingPointType(member_type)) {
				return EvalResult::from_double(0.0);
			}
			if (member_type == TypeCategory::Bool) {
				return EvalResult::from_bool(false);
			}
			if (isUnsignedIntegralType(member_type)) {
				return EvalResult::from_uint(0ULL);
			}
			return EvalResult::from_int(0LL);
		};

		if (!ctor_args.empty()) {
			// Copy args into a ChunkedVector<ASTNode> to satisfy the existing API
			// (NewExpressionNode uses different ChunkedVector template params).
			ChunkedVector<ASTNode> args_copy;
			for (const auto& arg : ctor_args) {
				args_copy.push_back(arg);
			}
			auto try_materialize_aggregate_new = [&]() -> std::optional<EvalResult> {
				if (struct_info->hasUserDeclaredConstructor()) {
					return std::nullopt;
				}

				InitializerListNode init_list;
				for (size_t i = 0; i < ctor_args.size(); ++i) {
					init_list.add_initializer(ctor_args[i]);
				}
				return materialize_aggregate_object_value(
					struct_info,
					type_index,
					init_list,
					context,
					mutable_bindings ? mutable_bindings : bindings);
			};
			if (mutable_bindings) {
				const std::unordered_map<std::string_view, EvalResult>* const_bindings_for_match =
					mutable_bindings;
				const ConstructorDeclarationNode* matching_ctor =
					find_matching_constructor(
						struct_info, args_copy, context, false, const_bindings_for_match);
				if (!matching_ctor) {
					auto aggregate_result = try_materialize_aggregate_new();
					if (!aggregate_result.has_value()) {
						return EvalResult::error("new-expression: no matching constructor found for struct type");
					}
					if (!aggregate_result->success()) {
						return *aggregate_result;
					}
					object_result = std::move(*aggregate_result);
				} else {
					std::vector<EvalResult> evaluated_ctor_args;
					evaluated_ctor_args.reserve(ctor_args.size());
					for (const auto& arg : ctor_args) {
						auto arg_result = eval_arg(arg);
						if (!arg_result.success()) {
							return arg_result;
						}
						evaluated_ctor_args.push_back(std::move(arg_result));
					}

					std::unordered_map<std::string_view, EvalResult> ctor_param_bindings;
					auto bind_result = bind_pre_evaluated_arguments(
						matching_ctor->parameter_nodes(),
						evaluated_ctor_args,
						ctor_param_bindings,
						context,
						"Invalid parameter in constexpr struct construction",
						true);
					if (!bind_result.success()) {
						return bind_result;
					}

					auto materialize_result = materialize_members_from_constructor(
						struct_info,
						*matching_ctor,
						ctor_param_bindings,
						object_result.object_member_bindings,
						context,
						false,
						&object_result.object_base_values);
					if (!materialize_result.success()) {
						return materialize_result;
					}
				}
			} else {
				auto ctor_result = try_materialize_struct_from_ctor_args(
					struct_info, type_index, args_copy, context, false, bindings, nullptr, false);
				if (!ctor_result.has_value()) {
					auto aggregate_result = try_materialize_aggregate_new();
					if (!aggregate_result.has_value()) {
						return EvalResult::error("new-expression: no matching constructor found for struct type");
					}
					if (!aggregate_result->success()) {
						return *aggregate_result;
					}
					object_result = std::move(*aggregate_result);
				} else {
					if (!ctor_result->success()) {
						return *ctor_result;
					}
					object_result = std::move(*ctor_result);
				}
			}
		} else {
			// Default initialization with empty args: new T or new T().
			// Per C++20, a type with user-defined constructors is not an aggregate,
			// so we must try the default constructor first and reject aggregate init
			// if the type has user-defined constructors but no default constructor.
			bool has_user_defined_ctor = struct_info->hasUserDefinedConstructor();
			if (has_user_defined_ctor) {
				ChunkedVector<ASTNode> empty_args;
				auto ctor_result = try_materialize_struct_from_ctor_args(
					struct_info, type_index, empty_args, context, true, bindings, nullptr, false);
				if (ctor_result.has_value()) {
					if (!ctor_result->success()) {
						return *ctor_result;
					}
					object_result = std::move(*ctor_result);
				} else {
					return EvalResult::error(
						"new-expression: no matching default constructor for '" +
						std::string(StringTable::getStringView(struct_info->getName())) +
						"' (type has user-defined constructors and is not an aggregate)",
						EvalErrorType::NotConstantExpression,
						DiagnosticId::ConstantExpressionNoMatchingConstructor);
				}
			} else {
				// True aggregate or implicit-only constructors:
				// - bare new T default-initializes members, leaving those without default
				//   member initializers indeterminate
				// - new T() / new T{} value-initializes, zeroing those members instead
				const bool value_initializes_members = new_expr.has_value_init();
				for (const auto& member : struct_info->members) {
					std::string_view mname = StringTable::getStringView(member.getName());
					if (member.default_initializer.has_value()) {
						auto def_result = evaluate(*member.default_initializer, context);
						object_result.object_member_bindings[mname] =
							def_result.success() ? std::move(def_result) : make_zero_member_value(member.memberType());
					} else if (value_initializes_members) {
						object_result.object_member_bindings[mname] = make_zero_member_value(member.memberType());
					} else {
						object_result.object_member_bindings[mname] = EvalResult::indeterminate();
					}
				}
				Evaluator::applyDefaultUnionSelections(struct_info, object_result.object_member_bindings, value_initializes_members);
			}
		}

		StringHandle heap_key = context.alloc_heap_slot();
		context.constexpr_heap[heap_key] = {std::move(object_result), false, false};
		return EvalResult::from_pointer(heap_key);
	}

	// Fundamental-type new: new T or new T(single_arg)
	EvalResult init_val;
	if (ctor_args.empty()) {
		if (new_expr.has_value_init()) {
			init_val = make_default_init(type_spec);
		} else {
			init_val = EvalResult::indeterminate();
			init_val.set_exact_type(type_spec);
		}
	} else if (ctor_args.size() == 1) {
		auto arg_result = eval_arg(ctor_args[0]);
		if (!arg_result.success())
			return arg_result;
		if (new_expr.is_brace_init()) {
			TypeCategory source_category = BuiltinListInitNarrowing::effectiveScalarCategory(arg_result);
			TypeCategory target_category = BuiltinListInitNarrowing::effectiveScalarCategory(type_spec);
			if (BuiltinListInitNarrowing::isNarrowingConversion(source_category, target_category, arg_result)) {
				return EvalResult::error(
					"Narrowing conversion in direct-list-initialization",
					EvalErrorType::NotConstantExpression,
					DiagnosticId::ConstantExpressionNarrowingConversion);
			}
		}
		// Apply the type conversion to the evaluated value.
		switch (type_spec.category()) {
		case TypeCategory::Bool:
			init_val = EvalResult::from_bool(arg_result.as_bool());
			break;
		case TypeCategory::Char:
		case TypeCategory::Short:
		case TypeCategory::Int:
		case TypeCategory::Long:
		case TypeCategory::LongLong:
			init_val = EvalResult::from_int(arg_result.as_int());
			break;
		case TypeCategory::UnsignedChar:
		case TypeCategory::UnsignedShort:
		case TypeCategory::UnsignedInt:
		case TypeCategory::UnsignedLong:
		case TypeCategory::UnsignedLongLong:
		case TypeCategory::Char8:
		case TypeCategory::Char16:
		case TypeCategory::Char32:
			init_val = EvalResult::from_uint(arg_result.as_uint_raw());
			break;
		case TypeCategory::WChar:
			init_val = (g_target_data_model == TargetDataModel::LLP64)
						   ? EvalResult::from_uint(arg_result.as_uint_raw())
						   : EvalResult::from_int(arg_result.as_int());
			break;
		case TypeCategory::Float:
		case TypeCategory::Double:
		case TypeCategory::LongDouble:
			init_val = EvalResult::from_double(arg_result.as_double());
			break;
		default:
			return EvalResult::error("new-expression: unsupported fundamental type");
		}
		init_val.set_exact_type(type_spec);
	} else {
		return EvalResult::error("new-expression: fundamental types can only be constructed with 0 or 1 argument");
	}

	StringHandle heap_key = context.alloc_heap_slot();
	context.constexpr_heap[heap_key] = {std::move(init_val), false, false};
	return EvalResult::from_pointer(heap_key);
}

// C++20 constexpr delete: mark a heap allocation as freed.
// Evaluates the pointer expression (with local bindings when available) and removes
// the corresponding entry from the constexpr heap.
EvalResult Evaluator::evaluate_delete_expression(
	const DeleteExpressionNode& del_expr,
	EvaluationContext& context,
	const std::unordered_map<std::string_view, EvalResult>* bindings,
	std::unordered_map<std::string_view, EvalResult>* mutable_bindings) {

	// Evaluate the pointer expression.
	EvalResult ptr_result =
		evaluate_with_optional_bindings(del_expr.expr(), context, bindings, mutable_bindings);
	if (!ptr_result.success())
		return ptr_result;

	if (!ptr_result.pointer_to_var.isValid()) {
		return EvalResult::error("delete-expression: operand is not a pointer in constant expression");
	}

	StringHandle heap_key = ptr_result.pointer_to_var;
	if (ptr_result.pointer_offset != 0) {
		return EvalResult::error("delete-expression: pointer is not the original allocation "
								 "(has non-zero offset " +
								 std::to_string(ptr_result.pointer_offset) + "); "
																			 "only the pointer returned by 'new' can be deleted in a constant expression");
	}
	auto heap_it = context.constexpr_heap.find(heap_key);
	if (heap_it == context.constexpr_heap.end()) {
		return EvalResult::error("delete-expression: pointer does not refer to a constexpr heap allocation "
								 "(only memory allocated with `new` in a constexpr context can be deleted at compile time)");
	}
	if (heap_it->second.freed) {
		return EvalResult::error("delete-expression: double-free in constant expression: '" +
								 std::string(StringTable::getStringView(heap_key)) + "'");
	}
	if (del_expr.is_array() != heap_it->second.is_array) {
		return EvalResult::error(del_expr.is_array()
									 ? "delete[]: non-array pointer (use plain `delete`)"
									 : "delete: array pointer (use `delete[]`)");
	}
	// Invoke constexpr destructor(s) before marking the allocation freed.
	if (del_expr.is_array()) {
		EvalResult& heap_value = heap_it->second.value;
		if (heap_value.is_array && !heap_value.array_elements.empty()) {
			// C++ [expr.delete]: delete[] destroys array elements in reverse order.
			for (size_t i = heap_value.array_elements.size(); i-- > 0;) {
				EvalResult& element = heap_value.array_elements[i];
				if (!element.object_type_index.is_valid()) {
					continue;
				}
				auto dtor_result = invoke_constexpr_destructor(element, context);
				if (!dtor_result.success() && !isStatementExecutedWithoutReturn(dtor_result))
					return dtor_result;
			}
		}
	} else if (heap_it->second.value.object_type_index.is_valid()) {
		auto dtor_result = invoke_constexpr_destructor(heap_it->second.value, context);
		if (!dtor_result.success() && !isStatementExecutedWithoutReturn(dtor_result))
			return dtor_result;
	}
	heap_it->second.freed = true;
	// delete-expression yields void; return a sentinel success value.
	return EvalResult::from_int(0LL);
}

EvalResult Evaluator::evaluate_expr_node(const TypeSpecifierNode& target_type, const ASTNode& expr, EvaluationContext& context, const char* invalidTypeErrorStr) {
	auto expr_result = evaluate(expr, context);
	if (!expr_result.success()) {
		return expr_result;
	}

	return convertEvalResultToTargetType(target_type, expr_result, invalidTypeErrorStr);
}

EvalResult Evaluator::evaluate_identifier(const IdentifierNode& identifier, EvaluationContext& context) {
	std::string_view var_name = identifier.name();
	if (!context.force_global_lookup) {
		if (const EvalResult* local = findLocalBinding(var_name, context)) {
			return *local;
		}
	}

	// Look up the identifier in the symbol table
	if (!context.symbols) {
		return EvalResult::error("Cannot evaluate variable reference: no symbol table provided");
	}

	StringHandle name_handle = identifier.getOrInternNameHandle();

	if (const TemplateTypeArg* arg = findTemplateValueParameterBinding(name_handle, context)) {
		if (arg->is_dependent) {
			return EvalResult::error(
				"Template parameter in constant expression: " + std::string(var_name),
				EvalErrorType::TemplateDependentExpression);
		}
		if (auto resolved = tryResolveTemplateValueParameter(*arg)) {
			return *resolved;
		}
		if (arg->is_value) {
			return EvalResult::error(
				"Unsupported non-type template parameter category '" +
					std::string(TemplateRegistry::typeToString(arg->category())) +
					"' in constant expression: " + std::string(var_name),
				EvalErrorType::Other);
		}
	}

	auto try_materialize_current_struct_static = [&](
		ResolvedCurrentStructStaticInitializer& resolved_static_initializer,
		CurrentStructStaticLookupMode lookup_mode) -> std::optional<EvalResult> {
		if (!resolved_static_initializer.found || !resolved_static_initializer.static_member) {
			return std::nullopt;
		}

		if (resolved_static_initializer.static_member->normalized_init.has_value() &&
			resolved_static_initializer.static_member->normalized_init->isConstant()) {
			return materializeFromConstantBytes(
				resolved_static_initializer.static_member->normalized_init->constant_bytes,
				resolved_static_initializer.static_member->type_index,
				resolved_static_initializer.static_member->array_dimensions);
		}

		if ((!resolved_static_initializer.initializer || !resolved_static_initializer.initializer->has_value()) &&
			context.struct_info &&
			context.semanticAnalysis().parserSemanticServices().tryInstantiateLazyStaticMember(context.struct_info->name, name_handle)) {
			context.normalizePendingSemanticRoots();
			resolved_static_initializer = resolve_current_struct_static_initializer(
				&identifier,
				context,
				lookup_mode);
			if (resolved_static_initializer.static_member &&
				resolved_static_initializer.static_member->normalized_init.has_value() &&
				resolved_static_initializer.static_member->normalized_init->isConstant()) {
				return materializeFromConstantBytes(
					resolved_static_initializer.static_member->normalized_init->constant_bytes,
					resolved_static_initializer.static_member->type_index,
					resolved_static_initializer.static_member->array_dimensions);
			}
		}

		return std::nullopt;
	};
	auto evaluate_current_struct_static_initializer = [&](
		const ResolvedCurrentStructStaticInitializer& resolved_static_initializer) -> std::optional<EvalResult> {
		if (!resolved_static_initializer.found ||
			!resolved_static_initializer.initializer ||
			!resolved_static_initializer.initializer->has_value()) {
			return std::nullopt;
		}

		const ASTNode& initializer = resolved_static_initializer.initializer->value();
		if (initializer.is<ConstructorCallNode>()) {
			return evaluate_constructor_call(initializer.as<ConstructorCallNode>(), context);
		}

		if (initializer.is<InitializerListNode>() && resolved_static_initializer.static_member) {
			auto try_evaluate_qualified_static_member = [&]() -> std::optional<EvalResult> {
				if (!context.struct_info || !context.symbols) {
					return std::nullopt;
				}

				auto try_lookup_qualified_variable = [&](StringHandle qualified_handle) -> std::optional<EvalResult> {
					auto qualified_symbol = context.symbols->lookup(qualified_handle);
					if (!qualified_symbol.has_value() && context.global_symbols) {
						qualified_symbol = context.global_symbols->lookup(qualified_handle);
					}
					if (!qualified_symbol.has_value() || !qualified_symbol->is<VariableDeclarationNode>()) {
						return std::nullopt;
					}

					const VariableDeclarationNode& qualified_var = qualified_symbol->as<VariableDeclarationNode>();
					if (!qualified_var.is_constexpr() || !qualified_var.initializer().has_value()) {
						return std::nullopt;
					}

					const ASTNode& qualified_initializer = qualified_var.initializer().value();
					if (qualified_initializer.is<InitializerListNode>()) {
						const auto& qualified_init_list = qualified_initializer.as<InitializerListNode>();
						if (qualified_var.declaration().is_array()) {
							return materialize_array_value_with_spec(
								qualified_var.declaration().type_specifier_node(),
								qualified_init_list,
								context);
						}

						const auto& type_spec = qualified_var.declaration().type_specifier_node();
						if (is_struct_type(type_spec.category())) {
							if (const TypeInfo* type_info = tryGetTypeInfo(type_spec.type_index());
								const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr) {
								return materialize_aggregate_object_value(
									struct_info,
									type_spec.type_index(),
									qualified_init_list,
									context);
							}
							return std::nullopt;
						}
					}

					return evaluate(qualified_initializer, context);
				};

				if (identifier.resolved_name().isValid()) {
					if (auto resolved_eval = try_lookup_qualified_variable(identifier.resolved_name())) {
						return resolved_eval;
					}
				}

				auto [static_member, owner_struct] = context.struct_info->findStaticMemberRecursive(name_handle);
				if (static_member == nullptr || owner_struct == nullptr) {
					return std::nullopt;
				}

				StringHandle qualified_handle = StringTable::getOrInternStringHandle(
					StringBuilder().append(owner_struct->getName()).append("::"sv).append(name_handle).commit());
				return try_lookup_qualified_variable(qualified_handle);
			};

			if (auto qualified_eval = try_evaluate_qualified_static_member()) {
				return qualified_eval;
			}

			const auto& init_list = initializer.as<InitializerListNode>();
			const StructStaticMember& static_member = *resolved_static_initializer.static_member;
			if (static_member.is_array) {
				return materialize_array_value(static_member.type_index, init_list, context, nullptr);
			}
			if (is_struct_type(static_member.type_index.category())) {
				if (const TypeInfo* type_info = tryGetTypeInfo(static_member.type_index);
					const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr) {
					return materialize_aggregate_object_value(
						struct_info,
						static_member.type_index,
						init_list,
						context);
				}
				return std::nullopt;
			}
		}

		if (!resolved_static_initializer.static_member) {
			return evaluate(initializer, context);
		}

		const StructStaticMember* static_member = resolved_static_initializer.static_member;
		if (gEvaluatingStaticMembers.contains(static_member)) {
			return EvalResult::error("Circular dependency between static member initializers");
		}
		if (context.current_depth >= context.max_recursion_depth) {
			return EvalResult::error("Constexpr recursion depth limit exceeded");
		}
		StaticMemberEvaluationGuard guard(static_member);
		context.current_depth++;
		EvalResult result = evaluate(initializer, context);
		context.current_depth--;
		return result;
	};

	std::optional<ASTNode> symbol_opt;
	std::optional<NamespaceHandle> symbol_namespace;
	auto lookup_in_declaration_namespace = [&](const SymbolTable& symbols) -> std::optional<ASTNode> {
		auto found = symbols.lookup_in_namespace_chain(context.lookup_namespace, name_handle);
		if (!found.has_value()) {
			return std::nullopt;
		}
		symbol_namespace = found->namespace_handle;
		return std::move(found->symbol);
	};
	if (identifier.binding() == IdentifierBinding::StaticMember) {
		auto bound_static_initializer = resolve_current_struct_static_initializer(
			&identifier,
			context,
			CurrentStructStaticLookupMode::BoundOnly);
		bool found_bound_static_member = bound_static_initializer.found;

		if (auto materialized = try_materialize_current_struct_static(
				bound_static_initializer,
				CurrentStructStaticLookupMode::BoundOnly)) {
			return *materialized;
		}

		if (auto evaluated_static_initializer = evaluate_current_struct_static_initializer(bound_static_initializer)) {
			return *evaluated_static_initializer;
		}

		if (identifier.resolved_name().isValid()) {
			symbol_opt = context.symbols->lookup(identifier.resolved_name());
		}

		if (!symbol_opt.has_value()) {
			if (found_bound_static_member) {
				return EvalResult::error("Static member has no initializer: " + std::string(var_name));
			}
			return EvalResult::error("Bound static member not found in constant expression: " + std::string(var_name));
		}
	} else if (context.force_global_lookup) {
		if (context.lookup_namespace.isValid() && !context.lookup_namespace.isGlobal()) {
			symbol_opt = lookup_in_declaration_namespace(*context.symbols);
		}
		if (!symbol_opt.has_value()) {
			symbol_opt = context.symbols->lookup(var_name, ScopeHandle{.scope_level = 1});
		}
		if (!symbol_opt.has_value() && context.global_symbols && context.global_symbols != context.symbols) {
			if (context.lookup_namespace.isValid() && !context.lookup_namespace.isGlobal()) {
				symbol_opt = lookup_in_declaration_namespace(*context.global_symbols);
			}
			if (!symbol_opt.has_value()) {
				symbol_opt = context.global_symbols->lookup(var_name, ScopeHandle{.scope_level = 1});
			}
		}
	} else {
		symbol_opt = lookup_identifier_symbol(&identifier, var_name, *context.symbols);
		// If not in local scope, also check global symbols for global constexpr variables
		if (!symbol_opt.has_value() && context.global_symbols && context.global_symbols != context.symbols) {
			symbol_opt = lookup_identifier_symbol(&identifier, var_name, *context.global_symbols);
		}
		// Lexical lookup wins; the declaration namespace chain is the fallback for
		// names not visible through the ambient scope stack.
		if (!symbol_opt.has_value() && context.lookup_namespace.isValid() && !context.lookup_namespace.isGlobal()) {
			symbol_opt = lookup_in_declaration_namespace(*context.symbols);
			if (!symbol_opt.has_value() && context.global_symbols && context.global_symbols != context.symbols) {
				symbol_opt = lookup_in_declaration_namespace(*context.global_symbols);
			}
		}
	}

	// If still not found, try namespace-qualified lookup using the struct's namespace.
	// This handles identifiers like enum enumerators ('denorm_absent') that live in the
	// same namespace as the enclosing struct but aren't visible at global scope.
	if (!symbol_opt.has_value() && context.struct_info != nullptr) {
		NamespaceHandle ns_handle = context.struct_info->getNamespaceHandle();
		if (ns_handle.isValid() && !ns_handle.isGlobal()) {
			symbol_opt = context.symbols->lookup_qualified(ns_handle, var_name);
			if (!symbol_opt.has_value() && context.global_symbols && context.global_symbols != context.symbols) {
				symbol_opt = context.global_symbols->lookup_qualified(ns_handle, var_name);
			}
		}
	}

	// If not found in symbol table, check for static members in the current struct
	if (!symbol_opt.has_value()) {
		auto preferred_static_initializer = resolve_current_struct_static_initializer(
			&identifier,
			context,
			CurrentStructStaticLookupMode::PreferCurrentStruct);
		if (preferred_static_initializer.found) {
			if (auto materialized = try_materialize_current_struct_static(
					preferred_static_initializer,
					CurrentStructStaticLookupMode::PreferCurrentStruct)) {
				return *materialized;
			}

			if (auto evaluated_static_initializer = evaluate_current_struct_static_initializer(preferred_static_initializer)) {
				return *evaluated_static_initializer;
			}
			return EvalResult::error("Static member has no initializer: " + std::string(var_name));
		}

		// Unknown identifiers can remain dependent until template substitution.
		return EvalResult::error("Template parameter or undefined variable in constant expression: " + std::string(var_name),
			EvalErrorType::TemplateDependentExpression);
	}

	const ASTNode& symbol_node = symbol_opt.value();

	// Check if it's a TemplateVariableDeclarationNode - these are template-dependent
	if (symbol_node.is<TemplateVariableDeclarationNode>()) {
		// Variable template references with template arguments are template-dependent
		// They need to be evaluated during template instantiation
		return EvalResult::error("Variable template in constant expression - instantiation required: " + std::string(var_name),
								 EvalErrorType::TemplateDependentExpression);
	}

	// Check if it's a DeclarationNode for an enum constant
	if (symbol_node.is<DeclarationNode>()) {
		const DeclarationNode& decl = symbol_node.as<DeclarationNode>();
		{
			const TypeSpecifierNode& type_spec = decl.type_specifier_node();
			if (type_spec.category() == TypeCategory::Enum) {
				// Look up the enumerator value from the type info
				auto type_index = type_spec.type_index();
				if (const TypeInfo* ti = tryGetTypeInfo(type_index)) {
					const EnumTypeInfo* enum_info = ti->getEnumInfo();
					if (enum_info) {
						const Enumerator* e = enum_info->findEnumerator(name_handle);
						if (e) {
							EvalResult result = EvalResult::from_int(static_cast<long long>(e->value));
							result.set_exact_type(type_spec);
							return result;
						}
					}
				}
				// Enum constant but value not found - not an error per se, just unknown
				return EvalResult::error("Enum constant value not found: " + std::string(var_name));
			}
		}
	}

	// Check if it's a VariableDeclarationNode
	if (!symbol_node.is<VariableDeclarationNode>()) {
		return EvalResult::error("Identifier in constant expression is not a variable: " + std::string(var_name));
	}

	const VariableDeclarationNode& var_decl = symbol_node.as<VariableDeclarationNode>();

	// Check if it's a constexpr variable
	if (!var_decl.is_constexpr()) {
		// A non-constexpr array of static storage duration still has a constant
		// address. Its name decays to a pointer to the first element
		// ([conv.array]), which lets a namespace-scope pointer initializer take
		// the array's address without reading any array element.
		if (var_decl.declaration().type_specifier_node().is_array_object()) {
			EvalResult result = EvalResult::from_pointer(name_handle, 0);
			result.source_declaration = &var_decl;
			return result;
		}
		return EvalResult::error("Variable in constant expression must be constexpr: " + std::string(var_name));
	}

	// Get the initializer
	const auto& initializer = var_decl.initializer();
	if (!initializer.has_value()) {
		return EvalResult::error("Constexpr variable has no initializer: " + std::string(var_name));
	}

	// Check if the initializer is an InitializerListNode (for arrays)
	if (initializer->is<InitializerListNode>()) {
		const InitializerListNode& init_list = initializer->as<InitializerListNode>();
		if (var_decl.declaration().is_array()) {
			const TypeSpecifierNode& type_spec = var_decl.declaration().type_specifier_node();
			// Use the spec-aware overload so multi-dimensional arrays (e.g., int[2][3])
			// are materialized with the correct inner dimensions.
			EvalResult array_result = materialize_array_value_with_spec(type_spec, init_list, context);
			if (array_result.success()) {
				array_result.array_origin_var = name_handle;
				array_result.source_declaration = &var_decl;
			}
			return array_result;
		}
	}

	// Recursively evaluate the initializer
	auto evaluateIdentifierInitializer = [&]() -> EvalResult {
		if (initializer->is<ConstructorCallNode>()) {
			return evaluate_constructor_call(initializer->as<ConstructorCallNode>(), context);
		}

		if (initializer->is<InitializerListNode>()) {
			const TypeSpecifierNode& type_spec = var_decl.declaration().type_specifier_node();
			if (is_struct_type(type_spec.category())) {
				const TypeInfo* type_info = tryGetTypeInfo(type_spec.type_index());
				if (const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr) {
					return materialize_aggregate_object_value(
						struct_info,
						type_spec.type_index(),
						initializer->as<InitializerListNode>(),
						context);
				}
			}
		}

		return evaluate(initializer.value(), context);
	};

	const std::optional<ScopeType> declaration_scope = context.symbols->get_scope_type_of_symbol(var_name);
	const bool initializer_has_static_storage = symbol_namespace.has_value() ||
		(declaration_scope.has_value() && (*declaration_scope == ScopeType::Global || *declaration_scope == ScopeType::Namespace));
	const bool saved_force_global_lookup = context.force_global_lookup;
	const NamespaceHandle saved_initializer_namespace = context.lookup_namespace;
	ScopeGuard restore_global_lookup([&]() {
		context.force_global_lookup = saved_force_global_lookup;
		context.lookup_namespace = saved_initializer_namespace;
	});
	if (initializer_has_static_storage) {
		context.force_global_lookup = true;
	}
	if (symbol_namespace.has_value()) {
		context.lookup_namespace = *symbol_namespace;
	}

	return finalize_variable_initialization(var_decl, var_name, initializer.value(), evaluateIdentifierInitializer(), context);
}

EvalResult Evaluator::evaluate_ternary_operator(const TernaryOperatorNode& ternary, EvaluationContext& context) {
	// Evaluate the condition
	auto cond_result = evaluate(ternary.condition(), context);
	if (!cond_result.success()) {
		return cond_result;
	}

	// Evaluate the appropriate branch based on the condition.
	// A valid constexpr pointer (pointer_to_var.isValid()) is always non-null (truthy).
	if (cond_result.pointer_to_var.isValid() ? true : cond_result.as_bool()) {
		return evaluate(ternary.true_expr(), context);
	} else {
		return evaluate(ternary.false_expr(), context);
	}
}

// Helper to extract a LambdaExpressionNode from a variable's initializer
// Returns nullptr if the initializer is not a lambda
const LambdaExpressionNode* Evaluator::extract_lambda_from_initializer(const std::optional<ASTNode>& initializer) {
	if (!initializer.has_value()) {
		return nullptr;
	}

	// Check for lambda expression (direct)
	if (initializer->is<LambdaExpressionNode>()) {
		return &initializer->as<LambdaExpressionNode>();
	}

	// Check for lambda expression (wrapped in ExpressionNode)
	if (initializer->is<ExpressionNode>()) {
		const ExpressionNode& expr = initializer->as<ExpressionNode>();
		if (const auto* lambda_expression = std::get_if<LambdaExpressionNode>(&expr)) {
			return lambda_expression;
		}
	}

	return nullptr;
}

std::optional<Evaluator::ExtractedIdentifier> Evaluator::extract_identifier_from_expression(const ASTNode& object_expr) {
	if (const IdentifierNode* id_node = tryGetIdentifier(object_expr)) {
		return ExtractedIdentifier{id_node, id_node->name()};
	}
	return std::nullopt;
}

EvalResult Evaluator::materialize_lambda_value(
	const LambdaExpressionNode& lambda,
	EvaluationContext& context,
	const std::unordered_map<std::string_view, EvalResult>* outer_bindings) {
	EvalResult callable_result = EvalResult::from_lambda(lambda);
	auto capture_result = evaluate_lambda_captures(lambda.captures(), callable_result.callable_bindings, context, outer_bindings);
	if (!capture_result.success()) {
		return capture_result;
	}
	return callable_result;
}

const ConstructorCallNode* Evaluator::extract_constructor_call(const std::optional<ASTNode>& initializer) {
	if (!initializer.has_value())
		return nullptr;
	if (initializer->is<ConstructorCallNode>())
		return &initializer->as<ConstructorCallNode>();
	if (initializer->is<ExpressionNode>()) {
		const ExpressionNode& expr = initializer->as<ExpressionNode>();
		if (const auto* constructor_call = std::get_if<ConstructorCallNode>(&expr))
			return constructor_call;
	}
	return nullptr;
}

EvalResult Evaluator::evaluate_lambda_captures(
	std::span<const LambdaCaptureNode> captures,
	std::unordered_map<std::string_view, EvalResult>& bindings,
	EvaluationContext& context,
	const std::unordered_map<std::string_view, EvalResult>* outer_bindings,
	const std::unordered_map<std::string_view, EvalResult>* stored_capture_bindings) {

	for (const auto& capture : captures) {
		using CaptureKind = LambdaCaptureNode::CaptureKind;

		switch (capture.kind()) {
		case CaptureKind::ByValue:
		case CaptureKind::ByReference: {
			// Named capture: [x] or [&x]
			std::string_view var_name = capture.identifier_name();
			if (capture.kind() == CaptureKind::ByValue && stored_capture_bindings) {
				auto stored_it = stored_capture_bindings->find(var_name);
				if (stored_it != stored_capture_bindings->end()) {
					bindings[var_name] = stored_it->second;
					break;
				}
			}

			// Check for init-capture: [x = expr]
			if (capture.has_initializer()) {
				auto init_result = (outer_bindings && capture.initializer().value().is<ExpressionNode>())
									   ? evaluate_expression_with_bindings_const(capture.initializer().value(), *outer_bindings, context)
									   : evaluate(capture.initializer().value(), context);
				if (!init_result.success()) {
					return EvalResult::error("Failed to evaluate init-capture '" +
											 std::string(var_name) + "': " + init_result.error_message);
				}
				bindings[var_name] = init_result;
			} else {
				if (outer_bindings) {
					auto outer_it = outer_bindings->find(var_name);
					if (outer_it != outer_bindings->end()) {
						bindings[var_name] = outer_it->second;
						break;
					}
				}

				// For ByReference captures, if outer_bindings didn't have the variable,
				// fall back to stored_capture_bindings (this handles indirect lambda capture
				// chains, e.g. twice([&inc]) calls inc([&x]) where x isn't in twice's bindings
				// but is in inc's stored callable_bindings from the outer constexpr frame).
				if (capture.kind() == CaptureKind::ByReference && stored_capture_bindings) {
					auto stored_it = stored_capture_bindings->find(var_name);
					if (stored_it != stored_capture_bindings->end()) {
						bindings[var_name] = stored_it->second;
						break;
					}
				}

				// Look up the variable in the symbol table
				if (!context.symbols) {
					return EvalResult::error("Cannot evaluate capture: no symbol table provided");
				}

				auto symbol_opt = context.symbols->lookup(var_name);
				if (!symbol_opt.has_value()) {
					return EvalResult::error("Captured variable not found: " + std::string(var_name));
				}

				const ASTNode& symbol_node = symbol_opt.value();
				if (!symbol_node.is<VariableDeclarationNode>()) {
					return EvalResult::error("Captured identifier is not a variable: " + std::string(var_name));
				}

				const VariableDeclarationNode& var_decl = symbol_node.as<VariableDeclarationNode>();

				// For constexpr evaluation, the captured variable must be constexpr
				if (!var_decl.is_constexpr()) {
					return EvalResult::error("Captured variable must be constexpr in constant expression: " +
											 std::string(var_name));
				}

				// Evaluate the variable's initializer
				if (!var_decl.initializer().has_value()) {
					return EvalResult::error("Captured constexpr variable has no initializer: " +
											 std::string(var_name));
				}

				auto var_result = evaluate(var_decl.initializer().value(), context);
				if (!var_result.success()) {
					return EvalResult::error("Failed to evaluate captured variable '" +
											 std::string(var_name) + "': " + var_result.error_message);
				}
				bindings[var_name] = var_result;
			}
			break;
		}

		case CaptureKind::AllByValue:
		case CaptureKind::AllByReference:
			// [=] or [&] - implicit capture
			// In constexpr context, we don't know which variables are used without analyzing the body
			// For now, this is a limitation - we'd need body analysis to support this
			return EvalResult::error("Implicit capture [=] or [&] not supported in constexpr lambdas - use explicit captures");

		case CaptureKind::This:
		case CaptureKind::CopyThis:
			// [this] or [*this] - materialize the enclosing object's constexpr members.
			// Stored closures for both capture kinds may be re-entered outside the
			// original member-function context, so restore the saved synthetic state
			// directly when no current struct context is available.
			if (stored_capture_bindings && !context.struct_info) {
				for (const auto& [member_name, member_value] : *stored_capture_bindings) {
					bindings[member_name] = member_value;
				}
				break;
			}
			if (!outer_bindings) {
				return EvalResult::error("Capture of 'this' requires outer constexpr bindings");
			}
			if (!context.struct_info) {
				return EvalResult::error("Capture of 'this' requires constexpr member function context");
			}

			EvalResult this_binding = EvalResult::from_int(0LL);
			this_binding.object_type_index = context.struct_type_index;
			for (const auto& member : context.struct_info->members) {
				std::string_view member_name = StringTable::getStringView(member.getName());
				if (capture.kind() == CaptureKind::CopyThis && stored_capture_bindings) {
					auto stored_it = stored_capture_bindings->find(member_name);
					if (stored_it != stored_capture_bindings->end()) {
						bindings[member_name] = stored_it->second;
						this_binding.object_member_bindings[member_name] = stored_it->second;
						continue;
					}
				}
				auto outer_it = outer_bindings->find(member_name);
				if (outer_it != outer_bindings->end()) {
					bindings[member_name] = outer_it->second;
					this_binding.object_member_bindings[member_name] = outer_it->second;
				}
			}
			bindings["this"] = std::move(this_binding);
			break;
		}
	}

	// Success - all captures evaluated
	EvalResult success;
	success.error_type = EvalErrorType::None;
	success.value = 0LL; // Dummy value, not used
	return success;
}

// Evaluate a callable object (lambda or user-defined functor with operator())
EvalResult Evaluator::evaluate_callable_object(
	const VariableDeclarationNode& var_decl,
	const ChunkedVector<ASTNode>& arguments,
	EvaluationContext& context,
	const std::unordered_map<std::string_view, EvalResult>* outer_bindings,
	std::unordered_map<std::string_view, EvalResult>* mutable_outer_bindings,
	EvalResult* callable_state,
	const FunctionDeclarationNode* resolved_call_operator) {

	// Check for lambda
	const LambdaExpressionNode* lambda = extract_lambda_from_initializer(var_decl.initializer());
	if (lambda) {
		const auto* stored_capture_bindings = callable_state ? &callable_state->callable_bindings : nullptr;
		auto* mutable_stored_capture_bindings = callable_state ? &callable_state->callable_bindings : nullptr;
		return evaluate_lambda_call(*lambda, arguments, context, outer_bindings, mutable_outer_bindings,
									stored_capture_bindings, mutable_stored_capture_bindings);
	}

	// Check for ConstructorCallNode (user-defined functor), handling both direct storage
	// and ExpressionNode-wrapping (e.g., Add() parsed as ExpressionNode(ConstructorCallNode(...))).
	const auto& initializer = var_decl.initializer();
	const ConstructorCallNode* ctor_call_ptr = extract_constructor_call(initializer);
	auto is_constexpr_callable = [](const FunctionDeclarationNode* function_decl) {
		return function_decl && (function_decl->is_constexpr() || function_decl->is_consteval());
	};
	auto try_resolve_call_operator = [&](const StructTypeInfo* struct_info) -> const FunctionDeclarationNode* {
		if (!struct_info || !resolved_call_operator) {
			return nullptr;
		}

		std::string_view resolved_name = resolved_call_operator->decl_node().identifier_token().value();
		if (overloadableOperatorFromFunctionName(resolved_name) != OverloadableOperator::Call) {
			return nullptr;
		}

		const size_t parameter_count = resolved_call_operator->parameter_nodes().size();
		const size_t min_required = countMinRequiredArgs(*resolved_call_operator);
		if (arguments.size() < min_required || arguments.size() > parameter_count) {
			return nullptr;
		}

		for (const auto& member_func : struct_info->member_functions) {
			if (member_func.operator_kind != OverloadableOperator::Call ||
				!member_func.function_decl.is<FunctionDeclarationNode>()) {
				continue;
			}

			const auto& candidate = member_func.function_decl.as<FunctionDeclarationNode>();
			if (&candidate.decl_node() == &resolved_call_operator->decl_node()) {
				return &candidate;
			}
			if (candidate.has_mangled_name() && resolved_call_operator->has_mangled_name() &&
				candidate.mangled_name() == resolved_call_operator->mangled_name()) {
				return &candidate;
			}
		}

		if (is_constexpr_callable(resolved_call_operator) &&
			resolved_call_operator->is_materialized()) {
			return resolved_call_operator;
		}

		return nullptr;
	};

	if (ctor_call_ptr) {
		const ConstructorCallNode& ctor_call = *ctor_call_ptr;
		const TypeSpecifierNode& type_spec = ctor_call.type_node();
		const StructTypeInfo* struct_info = get_struct_info_from_type(type_spec);
		if (!struct_info) {
			return EvalResult::error("Callable object is not a struct/class type");
		}

		const FunctionDeclarationNode* call_operator = try_resolve_call_operator(struct_info);
		if (!call_operator) {
			auto call_operator_match = find_call_operator_candidate(struct_info, arguments.size(), true);
			if (call_operator_match.ambiguous) {
				return EvalResult::error("Ambiguous operator() overload: multiple candidates with same arity");
			}
			call_operator = call_operator_match.function;
		}

		if (!call_operator) {
			return EvalResult::error("Callable object has no matching operator()");
		}

		if (!is_constexpr_callable(call_operator)) {
			return EvalResult::error("Callable object operator() in constant expression must be constexpr");
		}

		const auto& definition = call_operator->get_definition();
		if (!definition.has_value()) {
			return EvalResult::error("Callable object operator() has no body");
		}
		if (context.current_depth >= context.max_recursion_depth) {
			return EvalResult::error("Constexpr recursion depth limit exceeded in callable object call");
		}

		// Build object member bindings from the full constructor materialization path.
		std::unordered_map<std::string_view, EvalResult> evaluation_bindings;
		EvalResult ctor_object;
		if (ctor_call.isAggregateInitialization()) {
			ctor_object = materialize_constructor_object_value(ctor_call, context, outer_bindings);
		} else {
			const auto& ctor_args = ctor_call.arguments();
			auto ctor_result = try_materialize_struct_from_ctor_args(
				struct_info,
				type_spec.type_index(),
				ctor_args,
				context,
				false,
				outer_bindings,
				ctor_call.resolved_constructor(),
				false);
			if (!ctor_result.has_value()) {
				return EvalResult::error("No matching constructor found for callable object");
			}
			ctor_object = std::move(*ctor_result);
		}
		if (!ctor_object.success()) {
			return ctor_object;
		}
		evaluation_bindings = std::move(ctor_object.object_member_bindings);

		const auto& parameters = call_operator->parameter_nodes();
		auto call_bind_result = bind_evaluated_arguments(
			parameters,
			arguments,
			evaluation_bindings,
			context,
			"Invalid parameter node in callable object operator()",
			outer_bindings,
			false);
		if (!call_bind_result.success()) {
			return call_bind_result;
		}

		if (context.current_depth >= context.max_recursion_depth) {
			return EvalResult::error("Constexpr recursion depth limit exceeded in callable object call");
		}
		auto saved_struct_info = context.struct_info;
		auto saved_struct_type_index = context.struct_type_index;
		context.struct_info = struct_info;
		context.struct_type_index = type_spec.type_index();
		ScopedFunctionLookupContext callable_lookup_context(
			context, struct_info != nullptr ? struct_info->getNamespaceHandle() : NamespaceHandle{});
		context.current_depth++;
		auto result = evaluate_block_with_bindings(
			definition.value(),
			evaluation_bindings,
			context,
			"Callable object operator() body is not a block",
			"Constexpr callable object operator() did not return a value");
		context.current_depth--;
		context.struct_info = saved_struct_info;
		context.struct_type_index = saved_struct_type_index;
		return result;
	}

	// Handle brace-initialized callable objects: constexpr Add add{args...}
	// The initializer is an InitializerListNode; get the struct type from the variable's type.
	if (initializer.has_value() && initializer->is<InitializerListNode>()) {
		const DeclarationNode& decl = var_decl.declaration();
		const TypeSpecifierNode& type_spec = decl.type_specifier_node();
		const StructTypeInfo* struct_info = get_struct_info_from_type(type_spec);
		if (!struct_info) {
			return EvalResult::error("Brace-initialized callable object is not a struct/class type");
		}

		// Find operator()
		const FunctionDeclarationNode* call_operator = try_resolve_call_operator(struct_info);
		if (!call_operator) {
			auto call_operator_match = find_call_operator_candidate(struct_info, arguments.size(), true);
			if (call_operator_match.ambiguous)
				return EvalResult::error("Ambiguous operator() overload in brace-initialized callable object");
			call_operator = call_operator_match.function;
		}
		if (!call_operator)
			return EvalResult::error("Brace-initialized callable object has no matching operator()");
		if (!is_constexpr_callable(call_operator))
			return EvalResult::error("operator() in brace-initialized callable object must be constexpr");
		const auto& definition = call_operator->get_definition();
		if (!definition.has_value())
			return EvalResult::error("operator() in brace-initialized callable object has no body");

		// Build member bindings from the InitializerListNode (aggregate initialization).
		const InitializerListNode& init_list = initializer->as<InitializerListNode>();
		const AggregateInitialization::BasePartition partition = partitionConstexprAggregateBases(*struct_info, init_list, context);
		std::unordered_map<std::string_view, EvalResult> evaluation_bindings;
		auto member_bind_result = bind_members_from_initializer_list(struct_info, init_list, evaluation_bindings, context, nullptr, partition);
		if (!member_bind_result.success())
			return member_bind_result;

		// Bind call arguments to operator() parameters.
		const auto& parameters = call_operator->parameter_nodes();
		auto bind_result = bind_evaluated_arguments(
			parameters,
			arguments,
			evaluation_bindings,
			context,
			"Invalid parameter node in brace-initialized callable object operator()",
			outer_bindings,
			true);
		if (!bind_result.success())
			return bind_result;

		if (context.current_depth >= context.max_recursion_depth) {
			return EvalResult::error("Constexpr recursion depth limit exceeded");
		}
		auto saved_struct_info = context.struct_info;
		auto saved_struct_type_index = context.struct_type_index;
		context.struct_info = struct_info;
		context.struct_type_index = type_spec.type_index();
		ScopedFunctionLookupContext callable_lookup_context(
			context, struct_info != nullptr ? struct_info->getNamespaceHandle() : NamespaceHandle{});
		context.current_depth++;
		auto result = evaluate_block_with_bindings(
			definition.value(),
			evaluation_bindings,
			context,
			"operator() body in brace-initialized callable is not a block",
			"Constexpr operator() in brace-initialized callable did not return a value");
		context.current_depth--;
		context.struct_info = saved_struct_info;
		context.struct_type_index = saved_struct_type_index;
		return result;
	}

	return EvalResult::error("Object is not callable in constant expression");
}

std::optional<EvalResult> Evaluator::try_evaluate_callable_initializer_for_call(
	const ASTNode& initializer_expr,
	const ChunkedVector<ASTNode>& arguments,
	EvaluationContext& context,
	const FunctionDeclarationNode* resolved_call_operator) {
	EvalResult callable_value = evaluate(initializer_expr, context);
	if (!callable_value.success() ||
		(callable_value.callable_var_decl == nullptr && callable_value.callable_lambda == nullptr)) {
		return std::nullopt;
	}

	if (callable_value.callable_var_decl) {
		return evaluate_callable_object(
			*callable_value.callable_var_decl,
			arguments,
			context,
			nullptr,
			nullptr,
			&callable_value,
			resolved_call_operator);
	}

	return evaluate_lambda_call(
		*callable_value.callable_lambda,
		arguments,
		context,
		nullptr,
		nullptr,
		&callable_value.callable_bindings,
		nullptr);
}

// Evaluate a lambda call
EvalResult Evaluator::evaluate_lambda_call(
	const LambdaExpressionNode& lambda,
	const ChunkedVector<ASTNode>& arguments,
	EvaluationContext& context,
	const std::unordered_map<std::string_view, EvalResult>* outer_bindings,
	std::unordered_map<std::string_view, EvalResult>* mutable_outer_bindings,
	const std::unordered_map<std::string_view, EvalResult>* stored_capture_bindings,
	std::unordered_map<std::string_view, EvalResult>* mutable_stored_capture_bindings) {

	// Check recursion depth
	if (context.current_depth >= context.max_recursion_depth) {
		return EvalResult::error("Constexpr recursion depth limit exceeded in lambda call");
	}

	// Get lambda parameters
	const auto& parameters = lambda.parameters();

	if (arguments.size() != parameters.size()) {
		return EvalResult::error("Lambda argument count mismatch in constant expression");
	}

	// Build parameter bindings
	std::unordered_map<std::string_view, EvalResult> bindings;
	auto bind_result = bind_evaluated_arguments(
		parameters,
		arguments,
		bindings,
		context,
		"Invalid parameter node in constexpr lambda",
		outer_bindings);
	if (!bind_result.success()) {
		return bind_result;
	}

	// Handle captures - evaluate each captured variable and add to bindings
	const auto& captures = lambda.captures();
	auto capture_result = evaluate_lambda_captures(captures, bindings, context, outer_bindings, stored_capture_bindings);
	if (!capture_result.success()) {
		return capture_result;
	}

	bool captures_this_by_reference = false;
	bool captures_copy_this = false;
	std::vector<std::string_view> by_reference_capture_names;
	struct ByReferenceInitCaptureAlias {
		std::string_view capture_name;
		const ASTNode* alias_expr = nullptr;
	};
	std::vector<ByReferenceInitCaptureAlias> by_reference_init_capture_aliases;
	std::vector<std::string_view> by_value_capture_names;
	for (const auto& capture : captures) {
		if (capture.kind() == LambdaCaptureNode::CaptureKind::This) {
			captures_this_by_reference = true;
			continue;
		}
		if (capture.kind() == LambdaCaptureNode::CaptureKind::CopyThis) {
			captures_copy_this = true;
			continue;
		}
		if (capture.kind() == LambdaCaptureNode::CaptureKind::ByValue) {
			by_value_capture_names.push_back(capture.identifier_name());
			continue;
		}
		if (capture.kind() == LambdaCaptureNode::CaptureKind::ByReference) {
			if (!capture.has_initializer()) {
				by_reference_capture_names.push_back(capture.identifier_name());
				continue;
			}
			by_reference_init_capture_aliases.push_back(
				ByReferenceInitCaptureAlias{capture.identifier_name(), &capture.initializer().value()});
		}
	}

	// Increase recursion depth
	context.current_depth++;
	const StructTypeInfo* saved_struct_info = context.struct_info;
	TypeIndex saved_struct_type_index = context.struct_type_index;
	auto* saved_local_bindings = context.local_bindings;
	context.local_bindings = &bindings;
	auto this_it = bindings.find("this");
	if (this_it != bindings.end() && this_it->second.object_type_index.is_valid()) {
		context.struct_type_index = this_it->second.object_type_index;
		if (const TypeInfo* this_type_info = tryGetTypeInfo(this_it->second.object_type_index)) {
			context.struct_info = this_type_info->getStructInfo();
		}
	}

	// Evaluate the lambda body
	const ASTNode& body_node = lambda.body();

	EvalResult result;
	if (body_node.is<BlockNode>()) {
		result = evaluate_block_with_bindings(
			body_node,
			bindings,
			context,
			"Constexpr lambda body is not a block",
			kLambdaDidNotReturnValue);
	} else if (body_node.is<ExpressionNode>()) {
		// Expression body (implicit return)
		result = evaluate_expression_with_bindings(body_node, bindings, context);
	} else {
		context.current_depth--;
		return EvalResult::error("Invalid lambda body in constant expression");
	}

	context.current_depth--;
	context.local_bindings = saved_local_bindings;
	context.struct_info = saved_struct_info;
	context.struct_type_index = saved_struct_type_index;
	// Void lambda support: reaching end-of-body without a return statement, or
	// an explicit "return;" (no expression), is valid for void lambdas.  Convert
	// those sentinel errors to a void success so that by-reference capture
	// writebacks below can still propagate the mutated bindings to the caller.
	// This mirrors the same handling in evaluate_function_call for free functions
	// and evaluate_member_function for member functions.
	if (!result.success() &&
		(result.error_message == kLambdaDidNotReturnValue ||
		 result.error_message == kReturnStatementNoExpression)) {
		// Only convert if the lambda has no explicit non-void return type.
		bool is_void = !lambda.return_type().has_value();
		if (!is_void) {
			const ASTNode& ret_type_node = lambda.return_type().value();
			if (ret_type_node.is<TypeSpecifierNode>()) {
				const TypeSpecifierNode& ret_spec = ret_type_node.as<TypeSpecifierNode>();
				is_void = (ret_spec.category() == TypeCategory::Void);
			} else {
				// Unable to determine return type; conservatively treat as void.
				is_void = true;
			}
		}
		if (is_void) {
			result = EvalResult::from_int(0LL);
		}
	}
	if (result.success() && mutable_stored_capture_bindings) {
		for (std::string_view capture_name : by_value_capture_names) {
			auto binding_it = bindings.find(capture_name);
			if (binding_it != bindings.end()) {
				(*mutable_stored_capture_bindings)[capture_name] = binding_it->second;
			}
		}
		// Fix 2a writeback: by-reference captures that were loaded from stored_capture_bindings
		// (because they weren't in outer_bindings) must be written back to mutable_stored_capture_bindings.
		// This is the case when a lambda is called from inside another lambda that doesn't have
		// the captured variable directly (e.g. twice([&inc]) calls inc([&x]) where x is not in
		// twice's bindings but lives in inc's callable_bindings).
		for (std::string_view capture_name : by_reference_capture_names) {
			bool not_in_outer = !outer_bindings ||
				outer_bindings->find(capture_name) == outer_bindings->end();
			bool in_stored = stored_capture_bindings &&
				stored_capture_bindings->find(capture_name) != stored_capture_bindings->end();
			if (not_in_outer && in_stored) {
				auto binding_it = bindings.find(capture_name);
				if (binding_it != bindings.end()) {
					(*mutable_stored_capture_bindings)[capture_name] = binding_it->second;
				}
			}
		}
		if (captures_copy_this) {
			if (context.struct_info) {
				for (const auto& member : context.struct_info->members) {
					std::string_view member_name = StringTable::getStringView(member.getName());
					auto binding_it = bindings.find(member_name);
					if (binding_it != bindings.end()) {
						(*mutable_stored_capture_bindings)[member_name] = binding_it->second;
					}
				}
			} else {
				for (auto& [member_name, member_value] : *mutable_stored_capture_bindings) {
					auto binding_it = bindings.find(member_name);
					if (binding_it != bindings.end()) {
						member_value = binding_it->second;
					}
				}
			}
		}
	}
	if (result.success() && mutable_outer_bindings) {
		for (std::string_view capture_name : by_reference_capture_names) {
			auto binding_it = bindings.find(capture_name);
			if (binding_it != bindings.end()) {
				// Only UPDATE an existing entry — never INSERT a new key.
				// Variables that were loaded from stored_capture_bindings (because they
				// were not present in outer_bindings) must not be injected into the outer
				// scope.  If we did insert them, a subsequent call to the same lambda
				// would find the variable in outer_bindings and skip the Fix-2a
				// stored-writeback path, causing the stored copy to fall out of sync and
				// the second call to produce a stale value.
				auto outer_existing = mutable_outer_bindings->find(capture_name);
				if (outer_existing == mutable_outer_bindings->end()) {
					continue;
				}
				outer_existing->second = binding_it->second;
				// Fix 2b: For lambda values captured by reference, also propagate their
				// inner by-reference captures back to the outer scope.  This handles
				// indirect capture chains such as:
				//   auto inc = [&x]() { x++; };
				//   auto twice = [&inc]() { inc(); inc(); };
				// After twice() writes inc back, inc.callable_bindings["x"] has the
				// updated x that must also be reflected in the outer frame's x.
				// Lambdas may be stored as either callable_lambda or callable_var_decl
				// (when declared as a named variable); handle both cases.
				// Propagate inner by-reference captures from the written-back lambda to the
				// outer scope iteratively, handling N-hop chains (e.g., thrice->twice->inc->x).
				const EvalResult& written_back = binding_it->second;
				const LambdaExpressionNode* wb_lambda = written_back.callable_lambda;
				if (!wb_lambda && written_back.callable_var_decl) {
					wb_lambda = extract_lambda_from_initializer(
						written_back.callable_var_decl->initializer());
				}
				if (wb_lambda) {
					using WorkItem = std::pair<const LambdaExpressionNode*, const std::unordered_map<std::string_view, EvalResult>*>;
					std::vector<WorkItem> worklist;
					worklist.push_back({wb_lambda, &written_back.callable_bindings});
					while (!worklist.empty()) {
						auto [cur_lambda, cur_bindings] = worklist.back();
						worklist.pop_back();
						for (const auto& inner_capture : cur_lambda->captures()) {
							using InnerCaptureKind = LambdaCaptureNode::CaptureKind;
							if (inner_capture.kind() != InnerCaptureKind::ByReference ||
								inner_capture.has_initializer()) {
								continue;
							}
							std::string_view inner_var = inner_capture.identifier_name();
							auto inner_binding_it = cur_bindings->find(inner_var);
							if (inner_binding_it == cur_bindings->end()) {
								continue;
							}
							auto outer_var_it = mutable_outer_bindings->find(inner_var);
							if (outer_var_it != mutable_outer_bindings->end()) {
								outer_var_it->second = inner_binding_it->second;
							}
							// If the inner value is also a lambda, enqueue it to propagate its captures
							const EvalResult& inner_val = inner_binding_it->second;
							const LambdaExpressionNode* inner_lambda = inner_val.callable_lambda;
							if (!inner_lambda && inner_val.callable_var_decl) {
								inner_lambda = extract_lambda_from_initializer(
									inner_val.callable_var_decl->initializer());
							}
							if (inner_lambda) {
								worklist.push_back({inner_lambda, &inner_val.callable_bindings});
							}
						}
					}
				}
			}
		}
		for (const auto& alias : by_reference_init_capture_aliases) {
			if (alias.alias_expr == nullptr) {
				continue;
			}
			auto binding_it = bindings.find(alias.capture_name);
			if (binding_it != bindings.end()) {
				EvalResult writeback_result = write_value_to_bound_lvalue(
					*alias.alias_expr,
					binding_it->second,
					*mutable_outer_bindings,
					context);
				if (!writeback_result.success()) {
					return writeback_result;
				}
			}
		}
	}
	if (result.success() && captures_this_by_reference && mutable_outer_bindings && context.struct_info) {
		for (const auto& member : context.struct_info->members) {
			std::string_view member_name = StringTable::getStringView(member.getName());
			auto binding_it = bindings.find(member_name);
			if (binding_it != bindings.end()) {
				(*mutable_outer_bindings)[member_name] = binding_it->second;
			}
		}
	}
	return result;
}

// Evaluate compiler builtin functions at compile time
EvalResult Evaluator::evaluate_builtin_function(std::string_view func_name, const ChunkedVector<ASTNode>& arguments, EvaluationContext& context) {
	auto evaluateIntegralBuiltinArgument = [&](std::string_view builtin_name) -> std::variant<EvalResult, unsigned long long> {
		if (arguments.size() != 1) {
			return EvalResult::error(std::string(builtin_name) + " requires exactly 1 argument");
		}
		auto arg_result = evaluate(arguments[0], context);
		if (!arg_result.success()) {
			return arg_result;
		}
		if (std::get_if<bool>(&arg_result.value) ||
			std::get_if<long long>(&arg_result.value) ||
			std::get_if<unsigned long long>(&arg_result.value)) {
			return arg_result.as_uint_raw();
		}
		return EvalResult::error(std::string(builtin_name) + " argument must be an integer");
	};
	auto countLeadingZeros = [](unsigned long long value, int bit_width) {
		int count = 0;
		for (int bit = bit_width - 1; bit >= 0; --bit) {
			if (((value >> bit) & 1ULL) != 0) {
				break;
			}
			count++;
		}
		return count;
	};
	auto countTrailingZeros = [](unsigned long long value, int bit_width) {
		int count = 0;
		for (int bit = 0; bit < bit_width; ++bit) {
			if (((value >> bit) & 1ULL) != 0) {
				break;
			}
			count++;
		}
		return count;
	};
	auto countSetBits = [](unsigned long long value, int bit_width) {
		int count = 0;
		for (int bit = 0; bit < bit_width; ++bit) {
			count += static_cast<int>((value >> bit) & 1ULL);
		}
		return count;
	};
	auto findFirstSet = [](unsigned long long value, int bit_width) {
		for (int bit = 0; bit < bit_width; ++bit) {
			if (((value >> bit) & 1ULL) != 0) {
				return bit + 1;
			}
		}
		return 0;
	};
	auto evaluateBitBuiltin = [&](std::string_view builtin_name, int bit_width, auto operation) {
		auto value_result = evaluateIntegralBuiltinArgument(builtin_name);
		if (const auto* error_result = std::get_if<EvalResult>(&value_result)) {
			return *error_result;
		}
		const unsigned long long value = std::get<unsigned long long>(value_result);
		const unsigned long long mask =
			bit_width >= 64 ? ~0ULL :
			(bit_width <= 0 ? 0ULL : (~0ULL >> (64 - bit_width)));
		return EvalResult::from_int(static_cast<long long>(operation(value & mask, bit_width)));
	};
	constexpr int int_bit_width = static_cast<int>(sizeof(int) * CHAR_BIT);
	constexpr int long_bit_width = static_cast<int>(sizeof(long) * CHAR_BIT);
	constexpr int long_long_bit_width = static_cast<int>(sizeof(long long) * CHAR_BIT);

	if (func_name == "__builtin_clz") {
		return evaluateBitBuiltin(func_name, int_bit_width, countLeadingZeros);
	}
	if (func_name == "__builtin_clzl") {
		return evaluateBitBuiltin(func_name, long_bit_width, countLeadingZeros);
	}
	if (func_name == "__builtin_clzll") {
		return evaluateBitBuiltin(func_name, long_long_bit_width, countLeadingZeros);
	}
	if (func_name == "__builtin_ctz") {
		return evaluateBitBuiltin(func_name, int_bit_width, countTrailingZeros);
	}
	if (func_name == "__builtin_ctzl") {
		return evaluateBitBuiltin(func_name, long_bit_width, countTrailingZeros);
	}
	if (func_name == "__builtin_ctzll") {
		return evaluateBitBuiltin(func_name, long_long_bit_width, countTrailingZeros);
	}
	if (func_name == "__builtin_popcount") {
		return evaluateBitBuiltin(func_name, int_bit_width, countSetBits);
	}
	if (func_name == "__builtin_popcountl") {
		return evaluateBitBuiltin(func_name, long_bit_width, countSetBits);
	}
	if (func_name == "__builtin_popcountll") {
		return evaluateBitBuiltin(func_name, long_long_bit_width, countSetBits);
	}
	if (func_name == "__builtin_ffs") {
		return evaluateBitBuiltin(func_name, int_bit_width, findFirstSet);
	}
	if (func_name == "__builtin_ffsl") {
		return evaluateBitBuiltin(func_name, long_bit_width, findFirstSet);
	}
	if (func_name == "__builtin_ffsll") {
		return evaluateBitBuiltin(func_name, long_long_bit_width, findFirstSet);
	}

	// Handle __builtin_constant_p - check if argument is a compile-time constant
	if (func_name == "__builtin_constant_p") {
		if (arguments.size() != 1) {
			return EvalResult::error("__builtin_constant_p requires exactly 1 argument");
		}
		// In a constexpr context, if we can evaluate the argument, it's a constant
		auto arg_result = evaluate(arguments[0], context);
		return EvalResult::from_int(arg_result.success() ? 1LL : 0LL);
	}

	// Handle __builtin_abs, __builtin_labs, __builtin_llabs
	if (func_name == "__builtin_abs" || func_name == "__builtin_labs" || func_name == "__builtin_llabs") {
		if (arguments.size() != 1) {
			return EvalResult::error(std::string(func_name) + " requires exactly 1 argument");
		}
		auto arg_result = evaluate(arguments[0], context);
		if (!arg_result.success()) {
			return arg_result;
		}
		long long value = arg_result.as_int();
		// abs(LLONG_MIN) is undefined behavior (overflow when negating)
		if (value == LLONG_MIN) {
			return EvalResult::error(std::string(func_name) + "(LLONG_MIN) is undefined behavior");
		}
		return EvalResult::from_int(value < 0 ? -value : value);
	}

	// Floating-point infinity and NaN builtins
	auto signalingNan = [](auto tag) -> double {
		using T = decltype(tag);
		if constexpr (std::numeric_limits<T>::has_signaling_NaN) {
			return static_cast<double>(std::numeric_limits<T>::signaling_NaN());
		} else {
			return static_cast<double>(std::numeric_limits<T>::quiet_NaN());
		}
	};
	if (func_name == "__builtin_huge_valf" || func_name == "__builtin_huge_valf__") {
		return EvalResult::from_double(static_cast<double>(std::numeric_limits<float>::infinity()));
	}
	if (func_name == "__builtin_huge_val" || func_name == "__builtin_huge_val__") {
		return EvalResult::from_double(std::numeric_limits<double>::infinity());
	}
	if (func_name == "__builtin_huge_vall" || func_name == "__builtin_huge_vall__") {
		return EvalResult::from_double(static_cast<double>(std::numeric_limits<long double>::infinity()));
	}
	if (func_name == "__builtin_nanf" || func_name == "__builtin_nanf__") {
		return EvalResult::from_double(static_cast<double>(std::numeric_limits<float>::quiet_NaN()));
	}
	if (func_name == "__builtin_nan" || func_name == "__builtin_nan__") {
		return EvalResult::from_double(std::numeric_limits<double>::quiet_NaN());
	}
	if (func_name == "__builtin_nanl" || func_name == "__builtin_nanl__") {
		return EvalResult::from_double(static_cast<double>(std::numeric_limits<long double>::quiet_NaN()));
	}
	if (func_name == "__builtin_nansf" || func_name == "__builtin_nansf__") {
		return EvalResult::from_double(signalingNan(float{}));
	}
	if (func_name == "__builtin_nans" || func_name == "__builtin_nans__") {
		return EvalResult::from_double(signalingNan(double{}));
	}
	if (func_name == "__builtin_nansl" || func_name == "__builtin_nansl__") {
		return EvalResult::from_double(signalingNan((long double)0.0L));
	}

	// Not a known builtin function - return a special error that callers can check
	return EvalResult::error("Unknown builtin function: " + std::string(func_name));
}

std::optional<EvalResult> Evaluator::try_evaluate_builtin_function_call(
	std::string_view func_name,
	const ChunkedVector<ASTNode>& arguments,
	EvaluationContext& context) {
	if (!func_name.starts_with("__builtin")) {
		return std::nullopt;
	}
	EvalResult builtin_result = evaluate_builtin_function(func_name, arguments, context);
	if (builtin_result.success() ||
		!builtin_result.error_message.starts_with("Unknown builtin function: ")) {
		return builtin_result;
	}
	return std::nullopt;
}


EvalResult Evaluator::tryEvaluateAsVariableTemplate(std::string_view func_name, const CallExprNode& call_expr, EvaluationContext& context) {
	Parser& parser = context.parser;

	if (!call_expr.has_template_arguments()) {
		return EvalResult::error("No template arguments for variable template");
	}

	std::vector<StringHandle> template_param_name_handles;
	template_param_name_handles.reserve(context.template_param_names.size());
	for (std::string_view param_name : context.template_param_names) {
		template_param_name_handles.push_back(
			StringTable::getOrInternStringHandle(param_name));
	}

	std::vector<TemplateTypeArg> template_args;
	auto tryResolveDependentTemplateArgument = [&](const TemplateTypeArg& dependent_arg) -> std::optional<TemplateTypeArg> {
		if (!dependent_arg.is_dependent &&
			!dependent_arg.dependent_name.isValid() &&
			!typeIndexContainsDependentPlaceholder(dependent_arg.type_index)) {
			return std::nullopt;
		}

		auto tryResolveDependentArgByName = [&](StringHandle candidate_name) -> std::optional<TemplateTypeArg> {
			if (!candidate_name.isValid()) {
				return std::nullopt;
			}

			if (std::optional<TemplateTypeArg> resolved =
					resolveContextBinding(candidate_name, context.template_environment);
				resolved.has_value()) {
				return rebindDependentTemplateTypeArg(*resolved, dependent_arg);
			}

			std::string_view candidate_view = StringTable::getStringView(candidate_name);
			size_t scope_pos = candidate_view.rfind("::");
			if (scope_pos != std::string_view::npos && scope_pos + 2 < candidate_view.size()) {
				StringHandle tail_name =
					StringTable::getOrInternStringHandle(candidate_view.substr(scope_pos + 2));
				if (std::optional<TemplateTypeArg> resolved_tail =
						resolveContextBinding(tail_name, context.template_environment);
					resolved_tail.has_value()) {
					return rebindDependentTemplateTypeArg(*resolved_tail, dependent_arg);
				}
			}

			return std::nullopt;
		};

		if (dependent_arg.dependent_name.isValid()) {
			if (std::optional<TemplateTypeArg> resolved = tryResolveDependentArgByName(dependent_arg.dependent_name);
				resolved.has_value()) {
				return resolved;
			}
		}

		if (dependent_arg.type_index.is_valid()) {
			if (const TypeInfo* dependent_type_info = tryGetTypeInfo(dependent_arg.type_index);
				dependent_type_info != nullptr && dependent_type_info->name().isValid()) {
				if (std::optional<TemplateTypeArg> resolved = tryResolveDependentArgByName(dependent_type_info->name());
					resolved.has_value()) {
					return resolved;
				}
			}
		}

		if (!dependent_arg.dependent_name.isValid()) {
			return std::nullopt;
		}

		for (size_t i = 0; i < template_param_name_handles.size() && i < context.template_args.size(); ++i) {
			if (template_param_name_handles[i] == dependent_arg.dependent_name) {
				return rebindDependentTemplateTypeArg(context.template_args[i], dependent_arg);
			}
		}

		return std::nullopt;
	};

	for (const ASTNode& arg_node : call_expr.template_arguments()) {
		if (arg_node.is<TypeSpecifierNode>()) {
			TemplateTypeArg template_arg(arg_node.as<TypeSpecifierNode>());
			if (std::optional<TemplateTypeArg> resolved_arg = tryResolveDependentTemplateArgument(template_arg);
				resolved_arg.has_value()) {
				template_arg = *resolved_arg;
			}
			template_args.push_back(std::move(template_arg));
		} else if (arg_node.is<ExpressionNode>()) {
			const ExpressionNode& arg_expr = arg_node.as<ExpressionNode>();
			if (std::optional<TemplateTypeArg> type_arg =
					materializeTemplateTypeArgumentFromExpression(arg_expr)) {
				template_args.push_back(*type_arg);
				continue;
			}
			EvalResult arg_val = evaluate(arg_node, context);
			if (!arg_val.success()) {
				return EvalResult::error("Failed to evaluate non-type template argument: " + arg_val.error_message);
			}
			TypeCategory arg_type = TypeCategory::Int;
			if (std::holds_alternative<bool>(arg_val.value)) {
				arg_type = TypeCategory::Bool;
			} else if (arg_val.is_uint()) {
				arg_type = TypeCategory::UnsignedLongLong;
			}
			template_args.emplace_back(arg_val.as_int(), arg_type);
		} else {
			return EvalResult::error("Unsupported template argument type for variable template");
		}
	}

	if (template_args.empty()) {
		return EvalResult::error("No template arguments extracted for variable template");
	}

	std::optional<ASTNode> var_node;
	auto tryInstantiateVariableTemplateByName = [&](std::string_view candidate_name) {
		if (candidate_name.empty() || var_node.has_value()) {
			return;
		}
		var_node = parser.templateEngine().tryInstantiateVariableTemplate(candidate_name, template_args, nullptr);
		context.normalizePendingSemanticRoots();
	};

	static constexpr size_t kExpectedVariableTemplateCandidateCount = 10;
	std::vector<std::string_view> candidate_names;
	candidate_names.reserve(kExpectedVariableTemplateCandidateCount);
	std::unordered_set<std::string_view> seen_candidates;
	seen_candidates.reserve(kExpectedVariableTemplateCandidateCount);

	auto addCandidateName = [&](std::string_view candidate_name) {
		if (candidate_name.empty()) {
			return;
		}
		auto [it, inserted] = seen_candidates.insert(candidate_name);
		if (!inserted) {
			return;
		}
		candidate_names.push_back(candidate_name);
	};

	addCandidateName(func_name);
	if (call_expr.has_qualified_name()) {
		addCandidateName(call_expr.qualified_name());
	}

	auto addNamespaceChainNames = [&](NamespaceHandle start_namespace) {
		if (func_name.empty() || !start_namespace.isValid() || start_namespace.isGlobal()) {
			return;
		}
		StringHandle func_name_handle = StringTable::getOrInternStringHandle(func_name);
		for (NamespaceHandle probe = start_namespace; probe.isValid() && !probe.isGlobal();
			 probe = gNamespaceRegistry.getParent(probe)) {
			StringHandle qualified_name_handle =
				gNamespaceRegistry.buildQualifiedIdentifier(probe, func_name_handle);
			addCandidateName(StringTable::getStringView(qualified_name_handle));
		}
	};

	if (const FunctionDeclarationNode* callee_function_decl =
			call_expr.callee().function_declaration_or_null();
		callee_function_decl != nullptr) {
		addNamespaceChainNames(callee_function_decl->namespace_handle());
	}

	if (context.symbols != nullptr) {
		addNamespaceChainNames(context.symbols->get_current_namespace_handle());
	}

	for (std::string_view candidate_name : candidate_names) {
		tryInstantiateVariableTemplateByName(candidate_name);
		if (var_node.has_value()) {
			break;
		}
	}

	if (var_node.has_value() && var_node->is<VariableDeclarationNode>()) {
		const VariableDeclarationNode& var_decl = var_node->as<VariableDeclarationNode>();
		if (var_decl.initializer().has_value()) {
			return evaluate(var_decl.initializer().value(), context);
		}
	}

	return EvalResult::error("Variable template instantiation failed: " + std::string(func_name));
}

bool Evaluator::hasDependentTemplateArguments(const CallExprNode& call_expr, EvaluationContext& context) {
	if (!call_expr.has_template_arguments()) {
		return false;
	}
	for (const ASTNode& template_arg_node : call_expr.template_arguments()) {
		if (template_arg_node.is<TypeSpecifierNode>()) {
			const TypeSpecifierNode& type_spec = template_arg_node.as<TypeSpecifierNode>();
			const TemplateTypeArg type_arg(type_spec);
			if (typeSpecStillUsesDependentPlaceholder(type_spec) ||
				type_arg.is_dependent || type_arg.dependent_name.isValid()) {
				return true;
			}
			continue;
		}
		if (!template_arg_node.is<ExpressionNode>()) {
			continue;
		}
		EvalResult eval_template_arg = evaluate(template_arg_node, context);
		if (!eval_template_arg.success() &&
			eval_template_arg.error_type == EvalErrorType::TemplateDependentExpression) {
			return true;
		}
	}
	return false;
}

EvalResult Evaluator::evaluate_function_call(const CallExprNode& call_expr, EvaluationContext& context) {
	// Check recursion depth
	if (context.current_depth >= context.max_recursion_depth) {
		return EvalResult::error("Constexpr recursion depth limit exceeded");
	}

	// Get the function declaration
	const DeclarationNode& func_decl_node = call_expr.callee().declaration();

	// Look up the function in the symbol table to get the FunctionDeclarationNode
	if (!context.symbols) {
		return EvalResult::error("Cannot evaluate function call: no symbol table provided");
	}

	std::string_view func_name = func_decl_node.identifier_token().value();

	// First try to get the qualified source name (e.g., "std::__is_complete_or_unbounded")
	// This is set by the parser for qualified function calls
	std::string_view qualified_name = func_name;
	if (call_expr.has_qualified_name()) {
		qualified_name = call_expr.qualified_name();
		FLASH_LOG(Templates, Trace, "Using qualified name for template lookup: ", qualified_name);
	}

	if (auto helper_eval = tryEvaluateSimpleConstexprTypeHelperCall(call_expr, func_name, qualified_name)) {
		return *helper_eval;
	}

	if (call_expr.has_template_arguments()) {
		auto concept_opt = gConceptRegistry.lookupConcept(qualified_name);
		if (!concept_opt.has_value()) {
			concept_opt = gConceptRegistry.lookupConcept(func_name);
		}
		if (!concept_opt.has_value()) {
			concept_opt = gConceptRegistry.lookupConcept(
				getUnqualifiedFunctionName(qualified_name.empty() ? func_name : qualified_name));
		}
		if (concept_opt.has_value() && concept_opt->is<ConceptDeclarationNode>()) {
			std::optional<TemplateArgumentVector> concrete_args =
				context.parser.templateEngine().materializeConcreteCallTemplateArguments(call_expr.template_arguments());
			if (concrete_args.has_value()) {
				const ConstraintEvaluationResult constraint_result = evaluateConstraint(concept_opt->as<ConceptDeclarationNode>(), *concrete_args,
					context.parser);
				return EvalResult::from_bool(constraint_result.satisfied());
			}
		}
	}

	// If we have a struct context, prefer static member functions from the current struct.
	// This ensures that `helper()` in `static constexpr int value = helper()` resolves
	// to Box<T>::helper() rather than a global helper() when inside a struct definition.
	auto tryEvaluateCurrentStructStaticMemberFunction = [&]() -> std::optional<EvalResult> {
		const auto& arguments = call_expr.arguments();
		StringHandle func_name_handle = StringTable::getOrInternStringHandle(func_name);
		constexpr bool require_static_member = true;
		auto current_match = find_current_struct_member_function_candidate(
			func_name_handle,
			arguments.size(),
			context,
			MemberFunctionLookupMode::ConstexprEvaluable,
			require_static_member,
			true);
		if (current_match.ambiguous) {
			return EvalResult::error("Ambiguous static member function overload in constant expression");
		}

		const FunctionDeclarationNode* matched_function = current_match.function;

		if (!matched_function) {
			return std::nullopt;
		}

		std::unordered_map<std::string_view, EvalResult> empty_bindings;
		return evaluate_function_call_with_template_context(
			*matched_function,
			arguments,
			empty_bindings,
			context,
			nullptr,
			FunctionCallTemplateBindingLoadMode::ForceCurrentStructIfAvailable);
	};

	if (auto current_struct_result = tryEvaluateCurrentStructStaticMemberFunction()) {
		return *current_struct_result;
	}

	if (call_expr.has_dependent_unqualified_lookup_record()) {
		const DependentUnqualifiedCallLookupRecord& dependent_record =
			*call_expr.dependent_unqualified_lookup_record();
		if (dependent_record.point_of_instantiation_function != nullptr) {
			return evaluate_resolved_function_call(
				*dependent_record.point_of_instantiation_function,
				call_expr.arguments(),
				context,
				nullptr);
		}
		// Resolve point-of-instantiation queries through this context's semantic owner.
		SemanticAnalysis& sema_ref = context.semanticAnalysis();
		// The sema pass may have already resolved this call during annotation.
		// Consume that pre-resolved result directly instead of re-running POI lookup.
		auto sema_services = sema_ref.parserSemanticServices();
		ResolvedFunctionQueryResult sema_query =
			sema_services.getResolvedDirectCallQuery(&call_expr);
		switch (sema_query.state) {
		case ResolvedFunctionQueryResult::State::Available:
			if (sema_query.function == nullptr) {
				throw InternalError(
					"Dependent unqualified call query reported Available without a function");
			}
			return evaluate_resolved_function_call(
				*sema_query.function,
				call_expr.arguments(),
				context,
				nullptr);
		case ResolvedFunctionQueryResult::State::NotYetAnalyzed:
			if (sema_services.hasPostParseNormalizationStarted()) {
				throw InternalError("Normalized dependent unqualified direct-call query remained NotYetAnalyzed");
			}
			break;
		case ResolvedFunctionQueryResult::State::AnalyzedAbsent:
			break;
		}
		// Sema query was absent or not yet analyzed — fall back to parser POI lookup.
		Parser& parser = context.parser;
		std::vector<TypeSpecifierNode> arg_types;
		if (!parser.tryCollectFunctionCallArgTypes(call_expr.arguments(), arg_types)) {
			return EvalResult::error(
				"Dependent unqualified call argument types are not available at point of instantiation",
				EvalErrorType::TemplateDependentExpression);
		}
		std::optional<ASTNode> resolved_target =
			parser.resolveDependentUnqualifiedCallAtPointOfInstantiation(
				dependent_record,
				call_expr.arguments(),
				arg_types);
		if (!resolved_target.has_value()) {
			return EvalResult::error(
				"Dependent unqualified call could not be resolved at point of instantiation",
				EvalErrorType::TemplateDependentExpression);
		}
		if (const FunctionDeclarationNode* resolved_function =
				get_function_decl_node(*resolved_target);
			resolved_function != nullptr) {
			return evaluate_resolved_function_call(
				*resolved_function,
				call_expr.arguments(),
				context,
				nullptr);
		}
		return EvalResult::error(
			"Dependent unqualified call resolved to a non-function target",
			EvalErrorType::TemplateDependentExpression);
	}

	if (const FunctionDeclarationNode* resolved_function = getParserStoredDirectCallTarget(call_expr)) {
		return evaluate_resolved_function_call(*resolved_function, call_expr.arguments(), context, nullptr);
	}

	// Prefer the parser-stored exact call target before falling back to raw name lookup.
	auto symbol_opt = lookup_function_symbol(call_expr, func_name, *context.symbols);

	// If not found in local symbol table, try the global symbol table (for free functions declared at global scope)
	if (!symbol_opt.has_value() && context.global_symbols && context.global_symbols != context.symbols) {
		symbol_opt = lookup_function_symbol(call_expr, func_name, *context.global_symbols);
	}

	// If not found in symbol table, try the global template registry
	// This handles cases where a template function is defined but not yet instantiated
	if (!symbol_opt.has_value()) {
		Parser& parser = context.parser;
		auto lookup_template = [&parser](std::string_view lookup_name, TemplateNameLookupKind lookup_kind) -> std::optional<ASTNode> {
			const StringHandle lookup_name_handle = StringTable::getOrInternStringHandle(lookup_name);
			TemplateNameLookupRequest request = parser.buildFunctionTemplateLookupRequest(lookup_name_handle, lookup_kind, false);
			TemplateNameLookupResult lookup_result = gTemplateRegistry.lookupTemplateName(request);
			return lookup_result.firstDeclarationOfKind(TemplateDeclarationKind::FunctionTemplate);
		};

		// Try to find the template in the global registry with qualified name first
		auto template_opt = lookup_template(
			qualified_name,
			qualified_name.find("::") != std::string_view::npos
				? TemplateNameLookupKind::Qualified
				: TemplateNameLookupKind::Ordinary);

		// If not found with qualified name, try with simple name
		if (!template_opt.has_value() && qualified_name != func_name) {
			template_opt = lookup_template(func_name, TemplateNameLookupKind::Ordinary);
		}

		// If still not found with simple name, try with common namespace prefixes
		if (!template_opt.has_value()) {
			std::vector<std::string> name_candidates;
			name_candidates.push_back(std::string("std::") + std::string(func_name));
			name_candidates.push_back(std::string("__gnu_cxx::") + std::string(func_name));

			for (const auto& candidate_name : name_candidates) {
				template_opt = lookup_template(candidate_name, TemplateNameLookupKind::Qualified);
				if (template_opt.has_value()) {
					break;
				}
			}
		}

		// If we found the template, use it
		if (template_opt.has_value()) {
			symbol_opt = template_opt;
		}
	}

	// If simple lookup fails, try to find the function as a static member in struct types
	if (!symbol_opt.has_value()) {
		// Search all struct types for a static member function with this name
		// This handles cases like Point::static_sum where the parser creates a CallExprNode
		// but the function name is just "static_sum" without the qualifier

		// Note: This search will find both static and non-static member functions.
		// For non-static members, the evaluation will naturally fail when we try to call them
		// without an instance (parameter count mismatch or missing 'this' context).
		// Static member functions have no implicit 'this' parameter, so they work correctly.

		for (size_t i = 1; i < getTypeInfoCount(); ++i) {
			const TypeInfo& type_info = getTypeInfo(TypeIndex{i});
			if (!type_info.getStructInfo())
				continue;

			// Search member functions in this struct
			for (const auto& member_func : type_info.getStructInfo()->member_functions) {
				if (member_func.name == StringTable::getOrInternStringHandle(func_name)) {
					// Found a matching member function
					const ASTNode& func_node = member_func.function_decl;
					if (func_node.is<FunctionDeclarationNode>()) {
						const FunctionDeclarationNode& func_decl = func_node.as<FunctionDeclarationNode>();

						// For static storage duration, also try non-constexpr functions with simple bodies
						// (static initializers can call any function whose body is available)
						bool can_evaluate = func_decl.is_constexpr() || func_decl.is_consteval() ||
											(context.storage_duration == ConstExpr::StorageDuration::Static);
						if (can_evaluate) {
							// Get the function body
							const auto& definition = func_decl.get_definition();
							if (definition.has_value()) {
								// Evaluate arguments
								const auto& arguments = call_expr.arguments();
								const auto& parameters = func_decl.parameter_nodes();

								// Use range-based arity check to support trailing default arguments.
								// Non-static members are filtered out: they have no implicit 'this' in
								// parameter_nodes(), but the call has no receiver, so evaluate_function_call_with_bindings
								// will fail naturally if a non-static member is incorrectly matched.
								const size_t parameter_count = parameters.size();
								const size_t min_required = countMinRequiredArgs(func_decl);
								if (arguments.size() >= min_required && arguments.size() <= parameter_count) {
									std::unordered_map<std::string_view, EvalResult> empty_bindings;
									return evaluate_function_call_with_template_context(
										func_decl,
										arguments,
										empty_bindings,
										context,
										&type_info);
								}
							}
						}
					}
				}
			}
		}

		// Check if this is a compiler builtin function (starts with __builtin)
		if (func_name.starts_with("__builtin")) {
			auto builtin_result = evaluate_builtin_function(func_name, call_expr.arguments(), context);
			if (builtin_result.success()) {
				return builtin_result;
			}
			// Builtin evaluation failed - propagate the specific error
			// (e.g., "argument must be an integer", "LLONG_MIN is undefined")
			return builtin_result;
		}

		if (call_expr.has_qualified_name()) {
			context.normalizePendingSemanticRoots();

			const CallInfo call_info = CallInfo::from(call_expr);
			if (const FunctionDeclarationNode* resolved_qualified_target =
					context.semanticAnalysis().resolveSharedDirectCallTarget(call_info, nullptr, context.struct_type_index);
				resolved_qualified_target != nullptr) {
				return evaluate_resolved_function_call(*resolved_qualified_target, call_expr.arguments(), context, nullptr);
			}

			Parser& parser = context.parser;
			std::vector<TypeSpecifierNode> arg_types;
			if (parser.tryCollectFunctionCallArgTypes(call_expr.arguments(), arg_types)) {
				if (std::optional<ASTNode> resolved_template_call =
						parser.templateEngine().resolveDeferredQualifiedTemplateCall(
							call_expr.qualified_name(), call_expr.template_arguments(), call_expr.arguments(), arg_types);
					resolved_template_call.has_value()) {
					context.normalizePendingSemanticRoots();
					if (resolved_template_call->is<FunctionDeclarationNode>()) {
						return evaluate_resolved_function_call(resolved_template_call->as<FunctionDeclarationNode>(), call_expr.arguments(), context, nullptr);
					}
				}
			}
		}

		// Try variable template instantiation before giving up
		// Variable templates like __is_ratio_v<T> might not be in the symbol table
		// but can be instantiated from the template registry
		if (call_expr.has_template_arguments()) {
			auto var_template_result = tryEvaluateAsVariableTemplate(func_name, call_expr, context);
			if (var_template_result.success())
				return var_template_result;
		}

		if (hasDependentTemplateArguments(call_expr, context)) {
			return EvalResult::error(
				"Dependent function/variable template call in constant expression: " +
					std::string(func_name),
				EvalErrorType::TemplateDependentExpression);
		}

		return EvalResult::error("Undefined function in constant expression: " + std::string(func_name));
	}

	const ASTNode& symbol_node = symbol_opt.value();

	// Check if it's a TemplateVariableDeclarationNode (variable template like __is_ratio_v<T>)
	// These get parsed as CallExprNode expressions because identifier<args> looks like a function call
	if (symbol_node.is<TemplateVariableDeclarationNode>()) {
		auto result = tryEvaluateAsVariableTemplate(func_name, call_expr, context);
		if (result.success())
			return result;
		if (hasDependentTemplateArguments(call_expr, context)) {
			return EvalResult::error(
				"Dependent function/variable template call in constant expression: " +
					std::string(func_name),
				EvalErrorType::TemplateDependentExpression);
		}
		// If variable template instantiation failed, fall through to try other lookups
	}

	// Check if it's a FunctionDeclarationNode (regular function)
	if (symbol_node.is<FunctionDeclarationNode>()) {
		const FunctionDeclarationNode& func_decl = symbol_node.as<FunctionDeclarationNode>();
		return evaluate_resolved_function_call(
			func_decl,
			call_expr.arguments(),
			context,
			nullptr);
	}

	// Check if it's a TemplateFunctionDeclarationNode (template function)
	if (symbol_node.is<TemplateFunctionDeclarationNode>()) {
		const auto& arguments = call_expr.arguments();

		// Try to find or instantiate the function with the given arguments
		// First, try to find an already-instantiated version in the symbol table
		// Try both qualified and unqualified names
		std::vector<ASTNode> all_overloads = context.symbols->lookup_all(qualified_name);
		if (all_overloads.empty() && qualified_name != func_name) {
			all_overloads = context.symbols->lookup_all(func_name);
		}

		// Look for a constexpr FunctionDeclarationNode whose callable arity covers the
		// explicit argument count (default arguments may fill the rest).
		for (const auto& overload : all_overloads) {
			if (overload.is<FunctionDeclarationNode>()) {
				const FunctionDeclarationNode& candidate = overload.as<FunctionDeclarationNode>();
				const size_t parameter_count = candidate.parameter_nodes().size();
				const size_t min_required = countMinRequiredArgs(candidate);
				if ((candidate.is_constexpr() || candidate.is_consteval()) &&
					arguments.size() >= min_required &&
					arguments.size() <= parameter_count) {
					// Found a potential match - try to evaluate it
					std::unordered_map<std::string_view, EvalResult> empty_bindings;
					return evaluate_function_call_with_bindings(candidate, arguments, empty_bindings, context, nullptr);
				}
			}
		}

		// No pre-instantiated version found - on-demand instantiation requires parser-owned context.
		Parser& parser = context.parser;

		// When the call carries explicit template arguments (e.g. f<T1,T2>()) try
		// instantiation via try_instantiate_template_explicit first, before the
		// argument-type-deduction path (which cannot deduce type params from an
		// empty argument list).
		if (call_expr.has_template_arguments() && arguments.empty()) {
			std::vector<TemplateTypeArg> explicit_args;
			bool all_concrete = true;
			for (const ASTNode& arg_node : call_expr.template_arguments()) {
				if (arg_node.is<TypeSpecifierNode>()) {
					TemplateTypeArg targ(arg_node.as<TypeSpecifierNode>());
					if (targ.is_dependent) {
						all_concrete = false;
						break;
					}
					explicit_args.push_back(std::move(targ));
				} else if (arg_node.is<ExpressionNode>()) {
					EvalResult arg_val = evaluate(arg_node, context);
					if (!arg_val.success()) {
						all_concrete = false;
						break;
					}
					explicit_args.push_back(templateTypeArgFromEvalResult(arg_val));
				} else {
					all_concrete = false;
					break;
				}
			}
			if (all_concrete && !explicit_args.empty()) {
				std::optional<ASTNode> explicit_opt =
					parser.templateEngine().tryInstantiateTemplateExplicit(
						qualified_name, explicit_args, arguments.size());
				if (!explicit_opt.has_value() && qualified_name != func_name) {
					explicit_opt = parser.templateEngine().tryInstantiateTemplateExplicit(
						func_name, explicit_args, arguments.size());
				}
				if (explicit_opt.has_value()) {
					context.normalizePendingSemanticRoots();
				}
				if (explicit_opt.has_value() && explicit_opt->is<FunctionDeclarationNode>()) {
					const FunctionDeclarationNode& instantiated_func =
						explicit_opt->as<FunctionDeclarationNode>();
					return evaluate_resolved_function_call(
						instantiated_func, arguments, context, nullptr);
				}
			}
		}

		std::optional<ASTNode> instantiated_opt =
			parser.templateEngine().tryInstantiateTemplateFromCallArguments(
			qualified_name,
			func_name,
			arguments);
		if (instantiated_opt.has_value()) {
			context.normalizePendingSemanticRoots();
		}

		if (instantiated_opt.has_value() && instantiated_opt->is<FunctionDeclarationNode>()) {
			const FunctionDeclarationNode& instantiated_func = instantiated_opt->as<FunctionDeclarationNode>();
			return evaluate_resolved_function_call(instantiated_func, arguments, context, nullptr);
		} else if (instantiated_opt.has_value()) {
			FLASH_LOG(Templates, Trace, "Instantiation succeeded but result is not a FunctionDeclarationNode");
		}

		// No pre-instantiated version found and couldn't instantiate on-demand
		// Return a specific error indicating this is a template function issue
		return EvalResult::error("Template function in constant expression - instantiation required: " + std::string(qualified_name),
								 EvalErrorType::TemplateDependentExpression);
	}

	// Check if it's a VariableDeclarationNode (could be a lambda/functor callable object)
	if (symbol_node.is<VariableDeclarationNode>()) {
		const VariableDeclarationNode& var_decl = symbol_node.as<VariableDeclarationNode>();
		if (var_decl.initializer().has_value()) {
			if (auto callable_from_initializer = try_evaluate_callable_initializer_for_call(
					var_decl.initializer().value(),
					call_expr.arguments(),
					context,
					call_expr.callee().function_declaration_or_null())) {
				return *callable_from_initializer;
			}
		}
		return evaluate_callable_object(
			var_decl,
			call_expr.arguments(),
			context,
			nullptr,
			nullptr,
			nullptr,
			call_expr.callee().function_declaration_or_null());
	}

	return EvalResult::error("Identifier is not a function or callable object: " + std::string(func_name));
}

ScopedTemplateBindingsFromType::ScopedTemplateBindingsFromType(
	EvaluationContext& context, const TypeInfo* owner_type)
	: context_(context)
	, saved_param_names_(context.template_param_names)
	, saved_args_(context.template_args)
	, saved_environment_(context.template_environment) {
	if (owner_type != nullptr) {
		Evaluator::load_template_bindings_from_type(owner_type, context_);
	}
}

ScopedTemplateBindingsFromType::~ScopedTemplateBindingsFromType() {
	context_.template_param_names = std::move(saved_param_names_);
	context_.template_args = std::move(saved_args_);
	context_.template_environment = std::move(saved_environment_);
}

void Evaluator::load_template_bindings_from_type(const TypeInfo* source_type, EvaluationContext& context) {
	if (!source_type) {
		return;
	}

	// Prefer type-owned instantiation context — avoids registry-name lookups
	if (const auto* inst_ctx = source_type->instantiationContext()) {
		context.template_environment = buildTemplateEnvironment(*inst_ctx);
		context.template_param_names.clear();
		context.template_args.clear();
		context.template_param_names.reserve(inst_ctx->param_names.size());
		context.template_args.reserve(inst_ctx->param_args().size());
		for (StringHandle h : inst_ctx->param_names) {
			context.template_param_names.push_back(StringTable::getStringView(h));
		}
		for (const auto& arg_info : inst_ctx->param_args()) {
			context.template_args.push_back(toTemplateTypeArg(arg_info));
		}
		return;
	}

#ifndef NDEBUG
	if (source_type->isTemplateInstantiation()) {
		assert(false && "Template instantiation missing type-owned InstantiationContext; attach it during type creation");
	}
#endif
}

bool Evaluator::try_load_current_struct_template_bindings(EvaluationContext& context) {
	if (context.struct_info == nullptr) {
		return false;
	}

 // Prefer type-owned instantiation context when available (avoids name lookups)
	if (context.struct_info->own_type_index_.has_value()) {
		if (const TypeInfo* ti = tryGetTypeInfo(*context.struct_info->own_type_index_)) {
			if (ti->hasInstantiationContext()) {
				load_template_bindings_from_type(ti, context);
				return !context.template_param_names.empty() || !context.template_args.empty();
			}
		}
	}

	if (const LazyClassInstantiationInfo* lazy_class_info =
			LazyClassInstantiationRegistry::getInstance().getLazyClassInfo(context.struct_info->name)) {
		context.template_environment = buildTemplateEnvironment(
			std::span<const TemplateParameterNode>(lazy_class_info->template_params.data(), lazy_class_info->template_params.size()),
			std::span<const TemplateTypeArg>(lazy_class_info->template_args.data(), lazy_class_info->template_args.size()),
			nullptr);
		context.template_param_names.clear();
		context.template_args = lazy_class_info->template_args;
		context.template_param_names.reserve(lazy_class_info->template_params.size());
		for (const auto& template_param : lazy_class_info->template_params) {
			context.template_param_names.push_back(template_param.name());
		}
		return true;
	}

	auto current_struct_it = getTypesByNameMap().find(context.struct_info->name);
	if (current_struct_it == getTypesByNameMap().end()) {
		return false;
	}

	load_template_bindings_from_type(current_struct_it->second, context);
	return !context.template_param_names.empty() || !context.template_args.empty();
}

EvalResult Evaluator::evaluate_function_call_with_template_context(
	const FunctionDeclarationNode& func_decl,
	const ChunkedVector<ASTNode>& arguments,
	const std::unordered_map<std::string_view, EvalResult>& outer_bindings,
	EvaluationContext& context,
	const TypeInfo* fallback_template_type,
	FunctionCallTemplateBindingLoadMode binding_load_mode) {
	auto saved_template_param_names = context.template_param_names;
	auto saved_template_args = context.template_args;
	auto saved_template_environment = context.template_environment;
	auto restore_template_bindings = [&]() {
		context.template_param_names = std::move(saved_template_param_names);
		context.template_args = std::move(saved_template_args);
		context.template_environment = std::move(saved_template_environment);
	};

	if (binding_load_mode == FunctionCallTemplateBindingLoadMode::ForceCurrentStructIfAvailable) {
		try_load_current_struct_template_bindings(context);
	} else if (context.template_param_names.empty() && context.template_args.empty()) {
		try_load_current_struct_template_bindings(context);
	}
	if (context.template_param_names.empty() && context.template_args.empty() && fallback_template_type) {
		load_template_bindings_from_type(fallback_template_type, context);
	}

	EvalResult result = evaluate_function_call_with_bindings(func_decl, arguments, outer_bindings, context, nullptr);
	restore_template_bindings();
	return result;
}

EvalResult Evaluator::evaluate_function_call_with_bindings(
	const FunctionDeclarationNode& func_decl,
	const ChunkedVector<ASTNode>& arguments,
	const std::unordered_map<std::string_view, EvalResult>& outer_bindings,
	EvaluationContext& context,
	std::unordered_map<std::string_view, EvalResult>* mutable_outer_bindings) {

	// Check recursion depth
	if (context.current_depth >= context.max_recursion_depth) {
		return EvalResult::error("Constexpr recursion depth limit exceeded");
	}
	std::string_view func_name = func_decl.decl_node().identifier_token().value();
	if (!func_decl.is_constexpr() && !func_decl.is_consteval() &&
		context.storage_duration != ConstExpr::StorageDuration::Static) {
		return EvalResult::error(
			"Function in constant expression must be constexpr or consteval: " + std::string(func_name),
			EvalErrorType::NotConstantExpression,
			DiagnosticId::ConstantExpressionNonConstexprCall);
	}

	// Get the function body
	const auto& definition = func_decl.get_definition();
	if (!definition.has_value()) {
		return EvalResult::error("Constexpr function has no body", EvalErrorType::NotConstantExpression,
			DiagnosticId::ConstantExpressionNonConstexprCall);
	}

	// Evaluate arguments
	const auto& parameters = func_decl.parameter_nodes();

	const size_t parameter_count = parameters.size();
	const size_t min_required = countMinRequiredArgs(func_decl);
	if (arguments.size() < min_required || arguments.size() > parameter_count) {
		return EvalResult::error("Function argument count mismatch in constant expression");
	}

	// Create a new symbol table scope for the function
	// We'll use a simple map to bind parameters to their evaluated values
	std::unordered_map<std::string_view, EvalResult> param_bindings;
	auto bind_result = bind_evaluated_arguments(
		parameters,
		arguments,
		param_bindings,
		context,
		"Invalid parameter node",
		&outer_bindings);
	if (!bind_result.success()) {
		return bind_result;
	}
	std::vector<std::string_view> pointer_target_writebacks;
	std::vector<std::pair<std::string_view, EvalResult>> pointer_target_imports;
	for (const auto& [param_name, param_value] : param_bindings) {
		(void)param_name;
		if (!param_value.pointer_to_var.isValid()) {
			continue;
		}
		std::string_view target_name = StringTable::getStringView(param_value.pointer_to_var);
		if (param_bindings.find(target_name) != param_bindings.end()) {
			continue;
		}
		auto outer_it = outer_bindings.find(target_name);
		if (outer_it == outer_bindings.end()) {
			continue;
		}
		pointer_target_imports.push_back({target_name, outer_it->second});
		pointer_target_writebacks.push_back(target_name);
	}
	for (const auto& [target_name, target_value] : pointer_target_imports) {
		param_bindings[target_name] = target_value;
	}

	auto saved_template_param_names = context.template_param_names;
	auto saved_template_args = context.template_args;
	auto saved_template_environment = context.template_environment;
	auto restore_template_bindings = [&]() {
		context.template_param_names = std::move(saved_template_param_names);
		context.template_args = std::move(saved_template_args);
		context.template_environment = std::move(saved_template_environment);
	};

	if (func_decl.has_outer_template_bindings()) {
		context.template_environment = {};
		context.template_param_names.clear();
		context.template_args.clear();
		context.template_param_names.reserve(func_decl.outer_template_param_names().size());
		context.template_args.reserve(func_decl.outer_template_args().size());
		for (StringHandle param_name : func_decl.outer_template_param_names()) {
			context.template_param_names.push_back(StringTable::getStringView(param_name));
		}
		for (const auto& arg : func_decl.outer_template_args()) {
			context.template_args.push_back(toTemplateTypeArg(arg));
		}
		context.template_environment.bindings.reserve(context.template_param_names.size());
		for (size_t i = 0; i < context.template_param_names.size() && i < context.template_args.size(); ++i) {
			TemplateBinding binding;
			binding.name = StringTable::getOrInternStringHandle(context.template_param_names[i]);
			binding.kind = context.template_args[i].is_template_template_arg
				? TemplateParameterKind::Template
				: (context.template_args[i].is_value ? TemplateParameterKind::NonType : TemplateParameterKind::Type);
			binding.is_pack = false;
			binding.args.push_back(context.template_args[i]);
			context.template_environment.bindings.push_back(std::move(binding));
		}
	}

	// A function body resolves unqualified names in its declaration namespace,
	// not in the namespace that happened to trigger the evaluation.
	const NamespaceHandle declared_namespace = func_decl.namespace_handle();
	const NamespaceHandle function_declaration_namespace = declared_namespace.isValid()
		? declared_namespace
		: context.symbols->find_namespace_of_function(func_decl).value_or(NamespaceHandle{});
	ScopedFunctionLookupContext function_lookup_context(context, function_declaration_namespace);

	// Increase recursion depth
	context.current_depth++;

	// Record the function's return type so that aggregate-initializer returns
	// (e.g., return {0, 0} in a struct-returning function) can resolve member names.
	const TypeInfo* saved_return_type_info = context.return_type_info;
	context.return_type_info = nullptr;
	{
		const TypeSpecifierNode& ret_spec =
			func_decl.decl_node().type_specifier_node();
		TypeIndex ret_idx = ret_spec.type_index();
		if (const TypeInfo* return_type_info = tryGetTypeInfo(ret_idx))
			context.return_type_info = return_type_info;
	}

	std::unordered_map<std::string_view, EvalResult> local_bindings = param_bindings;
	auto* saved_local_bindings = context.local_bindings;
	context.local_bindings = &local_bindings;
	auto result = evaluate_block_with_bindings(
		definition.value(),
		local_bindings,
		context,
		"Function body is not a block",
		std::string(kFunctionDidNotReturnValue));
	context.local_bindings = saved_local_bindings;

	context.current_depth--;
	context.return_type_info = saved_return_type_info;
	restore_template_bindings();
	if (!result.success() && (result.error_message == kFunctionDidNotReturnValue ||
							  result.error_message == kReturnStatementNoExpression)) {
		const TypeSpecifierNode& ret_spec = func_decl.decl_node().type_specifier_node();
		if (ret_spec.category() == TypeCategory::Void) {
			result = EvalResult::from_int(0LL);
		}
	}
	if (result.success() && mutable_outer_bindings) {
		for (std::string_view target_name : pointer_target_writebacks) {
			auto local_it = local_bindings.find(target_name);
			if (local_it == local_bindings.end()) {
				continue;
			}
			(*mutable_outer_bindings)[target_name] = local_it->second;
		}
	}
	// Apply the function's declared return type to the result.
	// The body may internally produce a different type (e.g., sizeof(T) returns
	// unsigned long long while the function declares int), but callers observe the
	// declared return type. Without this, tryEvaluateAsConstExpr mis-tags the
	// result, causing a type-mismatch against the caller's return type.
	// For scalar primitive/enum types, also convert the stored payload so the
	// integer width, signedness and floating-point representation match the
	// declared type (C++20 value-truncation semantics).
	if (result.success() && !result.is_array && !result.object_type_index.is_valid() &&
		!result.pointer_to_var.isValid()) {
		const TypeSpecifierNode& ret_spec = func_decl.decl_node().type_specifier_node();
		const TypeCategory ret_cat = ret_spec.category();
		if (should_preserve_exact_type(ret_spec) &&
			ret_cat != TypeCategory::Void &&
			!is_struct_type(ret_cat)) {
			if (isIntegralType(ret_cat) || isFloatingPointType(ret_cat) || ret_cat == TypeCategory::Enum) {
				EvalResult converted = convertEvalResultToTargetType(
					ret_spec, result,
					"Unsupported return type conversion in constexpr function");
				if (converted.success()) {
					result = std::move(converted);
				}
			} else {
				result.set_exact_type(ret_spec);
			}
		}
	}
	// Per C++20 [expr.const]/p5, any allocation made with `new` during a
	// constant expression must be freed before the constant expression ends.
	// Check this at the outermost function call (depth returning to 0).
	if (result.success() && context.current_depth == 0 && context.has_unfreed_heap_allocations()) {
		return EvalResult::error("constexpr evaluation: memory allocated with 'new' was not freed "
								 "before the end of the constant expression (C++20 [expr.const]/p5)",
								 EvalErrorType::Other,
								 DiagnosticId::ConstantExpressionHeapAllocationLeak);
	}
	return result;
}

EvalResult Evaluator::bind_evaluated_arguments(
	std::span<const ASTNode> parameters,
	const ChunkedVector<ASTNode>& arguments,
	std::unordered_map<std::string_view, EvalResult>& bindings,
	EvaluationContext& context,
	std::string_view invalid_parameter_error,
	const std::unordered_map<std::string_view, EvalResult>* outer_bindings,
	bool skip_invalid_params) {
	for (size_t i = 0; i < parameters.size() && i < arguments.size(); ++i) {
		const ASTNode& param_node = parameters[i];
		if (!param_node.is<DeclarationNode>()) {
			if (skip_invalid_params) {
				continue;
			}
			return EvalResult::error(std::string(invalid_parameter_error));
		}

		EvalResult arg_result = outer_bindings
									? evaluate_expression_with_bindings_const(arguments[i], *outer_bindings, context)
									: evaluate(arguments[i], context);
		if (!arg_result.success()) {
			return arg_result;
		}

		const DeclarationNode& param_decl = param_node.as<DeclarationNode>();
		const TypeSpecifierNode& param_type = param_decl.type_specifier_node();
		if (param_type.is_reference() || param_type.is_rvalue_reference()) {
			std::string_view alias_target_name =
				getConstexprReferenceBindingTargetName(arguments[i]);
			if (!alias_target_name.empty()) {
				EvalResult reference_alias = EvalResult::from_pointer(alias_target_name);
				reference_alias.pointer_value_snapshot = {arg_result};
				arg_result = std::move(reference_alias);
			}
		}
		maybe_set_exact_type_from_declaration(arg_result, param_decl);
		apply_uint_init_narrowing(arg_result);
		bindings[param_decl.identifier_token().value()] = arg_result;
	}

	// Bind default values for parameters not covered by explicit arguments.
	for (size_t i = arguments.size(); i < parameters.size(); ++i) {
		const ASTNode& param_node = parameters[i];
		if (!param_node.is<DeclarationNode>()) {
			if (skip_invalid_params)
				continue;
			return EvalResult::error(std::string(invalid_parameter_error));
		}
		const DeclarationNode& param_decl = param_node.as<DeclarationNode>();
		if (!param_decl.has_default_value()) {
			if (skip_invalid_params)
				continue;
			return EvalResult::error("Missing required argument: " + std::string(param_decl.identifier_token().value()));
		}
		EvalResult default_result = evaluate(param_decl.default_value(), context);
		if (!default_result.success()) {
			return default_result;
		}
		maybe_set_exact_type_from_declaration(default_result, param_decl);
		apply_uint_init_narrowing(default_result);
		bindings[param_decl.identifier_token().value()] = default_result;
	}

	return EvalResult::from_bool(true);
}

EvalResult Evaluator::bind_pre_evaluated_arguments(
	std::span<const ASTNode> parameters,
	std::span<const EvalResult> evaluated_arguments,
	std::unordered_map<std::string_view, EvalResult>& bindings,
	EvaluationContext& context,
	std::string_view invalid_parameter_error,
	bool skip_invalid_params) {
	for (size_t i = 0; i < parameters.size() && i < evaluated_arguments.size(); ++i) {
		const ASTNode& param_node = parameters[i];
		if (!param_node.is<DeclarationNode>()) {
			if (skip_invalid_params) {
				continue;
			}
			return EvalResult::error(std::string(invalid_parameter_error));
		}

		const DeclarationNode& param_decl = param_node.as<DeclarationNode>();
		EvalResult arg_result = evaluated_arguments[i];
		maybe_set_exact_type_from_declaration(arg_result, param_decl);
		apply_uint_init_narrowing(arg_result);
		bindings[param_decl.identifier_token().value()] = std::move(arg_result);
	}

	for (size_t i = evaluated_arguments.size(); i < parameters.size(); ++i) {
		const ASTNode& param_node = parameters[i];
		if (!param_node.is<DeclarationNode>()) {
			if (skip_invalid_params) {
				continue;
			}
			return EvalResult::error(std::string(invalid_parameter_error));
		}

		const DeclarationNode& param_decl = param_node.as<DeclarationNode>();
		if (!param_decl.has_default_value()) {
			if (skip_invalid_params) {
				continue;
			}
			return EvalResult::error("Missing required argument: " + std::string(param_decl.identifier_token().value()));
		}

		EvalResult default_result = evaluate(param_decl.default_value(), context);
		if (!default_result.success()) {
			return default_result;
		}

		maybe_set_exact_type_from_declaration(default_result, param_decl);
		apply_uint_init_narrowing(default_result);
		bindings[param_decl.identifier_token().value()] = std::move(default_result);
	}

	return EvalResult::from_bool(true);
}

// Invoke the constexpr destructor of a single struct object.
// Follows the same pattern as call_constexpr_member_fn_on_object but is
// simplified for destructors: no parameters are bound and the result value
// is discarded (the object is being destroyed).  Returns success when the
// destructor is trivial/has no body, or after the body completes normally.
EvalResult Evaluator::invoke_constexpr_destructor(
	const EvalResult& object,
	EvaluationContext& context) {
	if (!object.object_type_index.is_valid())
		return EvalResult::from_int(0LL);  // No struct type — nothing to destroy.

	const TypeInfo* type_info = tryGetTypeInfo(object.object_type_index);
	if (!type_info)
		return EvalResult::from_int(0LL);

	const StructTypeInfo* struct_info = type_info->getStructInfo();
	if (!struct_info)
		return EvalResult::from_int(0LL);

	const StructMemberFunction* dtor_member = struct_info->findDestructor();
	if (!dtor_member)
		return EvalResult::from_int(0LL);

	const DestructorDeclarationNode& dtor_decl = dtor_member->function_decl.as<DestructorDeclarationNode>();

	// Only evaluate destructors declared constexpr.
	if (!dtor_decl.is_constexpr())
		return EvalResult::from_int(0LL);

	const std::optional<ASTNode>& body_opt = dtor_decl.get_definition();
	if (!body_opt.has_value())
		return EvalResult::from_int(0LL);  // Defaulted / declared only — trivial.

	// Trivially empty body — skip the overhead of creating bindings.
	if (body_opt->is<BlockNode>() && body_opt->as<BlockNode>().get_statements().empty())
		return EvalResult::from_int(0LL);

	if (context.current_depth >= context.max_recursion_depth)
		return EvalResult::error("Constexpr recursion depth limit exceeded in destructor");

	// Build member bindings from the object's current state.
	auto member_bindings = object.object_member_bindings;

	// Inject synthetic "this" binding so the destructor body can access members.
	EvalResult this_binding = EvalResult::from_int(0LL);
	this_binding.object_type_index = object.object_type_index;
	this_binding.object_member_bindings = member_bindings;
	member_bindings["this"] = std::move(this_binding);

	// Save and restore template bindings and context state.
	auto saved_template_param_names = context.template_param_names;
	auto saved_template_args = context.template_args;
	auto saved_template_environment = context.template_environment;
	auto saved_struct_info = context.struct_info;
	auto saved_struct_type_index = context.struct_type_index;
	const TypeInfo* saved_return_type_info = context.return_type_info;

	// Load template bindings from the struct type (handles both plain and instantiated types).
	// This is sufficient for destructors since they belong to the enclosing class scope.
	load_template_bindings_from_type(type_info, context);

	context.struct_info = struct_info;
	context.struct_type_index = object.object_type_index;
	context.return_type_info = nullptr;
	ScopedFunctionLookupContext destructor_lookup_context(
		context, struct_info != nullptr ? struct_info->getNamespaceHandle() : NamespaceHandle{});
	context.current_depth++;

	auto* saved_local_bindings = context.local_bindings;
	context.local_bindings = &member_bindings;

	auto result = evaluate_block_with_bindings(
		body_opt.value(),
		member_bindings,
		context,
		"Destructor body is not a block",
		kStatementExecutedWithoutReturn);

	context.local_bindings = saved_local_bindings;
	context.current_depth--;
	context.return_type_info = saved_return_type_info;
	context.struct_info = saved_struct_info;
	context.struct_type_index = saved_struct_type_index;
	context.template_param_names = std::move(saved_template_param_names);
	context.template_args = std::move(saved_template_args);
	context.template_environment = std::move(saved_template_environment);

	// A destructor has no return value; treat both success and "no return" as OK.
	if (result.success() || isStatementExecutedWithoutReturn(result))
		return EvalResult::from_int(0LL);
	return result;
}

// Invoke constexpr destructors for all struct-type variables registered in a
// BlockScopeTracker, in reverse declaration order (LIFO per C++ [class.dtor]/8).
EvalResult Evaluator::invoke_scope_destructors(
	const BlockScopeTracker& scope,
	std::unordered_map<std::string_view, EvalResult>& bindings,
	EvaluationContext& context) {
	// Iterate in reverse order — last-declared variable is destroyed first.
	const auto& entries = scope.destructor_entries;
	for (size_t n = entries.size(); n-- > 0;) {
		auto binding_it = bindings.find(entries[n].name);
		if (binding_it == bindings.end())
			continue;
		auto dtor_result = invoke_constexpr_destructor(binding_it->second, context);
		if (!dtor_result.success() && !isStatementExecutedWithoutReturn(dtor_result))
			return dtor_result;
	}
	return EvalResult::from_int(0LL);
}

EvalResult Evaluator::evaluate_block_with_bindings(
	const ASTNode& body_node,
	std::unordered_map<std::string_view, EvalResult>& bindings,
	EvaluationContext& context,
	std::string_view non_block_error,
	std::string_view no_return_error) {
	if (!body_node.is<BlockNode>()) {
		return EvalResult::error(std::string(non_block_error));
	}

	const BlockNode& body = body_node.as<BlockNode>();
	const auto& statements = body.get_statements();

	// Install a scope tracker for this block.  The guard automatically
	// removes newly-declared variables and restores any shadowed outer
	// values when it goes out of scope, even on early returns.
	// Use resolve_declaration_bindings so the guard targets the same map
	// that variable declarations are written to (important when
	// context.local_bindings is non-null, e.g. constructor body eval).
	auto& decl_bindings = context.resolve_declaration_bindings(bindings);
	BlockScopeGuard guard(decl_bindings, context.current_scope);
	// Keep destructor cleanup explicit at each early-exit point so break/continue
	// and error propagation paths all run the same scoped destruction logic.
	auto run_scope_destructors_if_needed = [&]() -> EvalResult {
		if (guard.scope.destructor_entries.empty()) {
			return EvalResult::from_int(0LL);
		}
		return invoke_scope_destructors(guard.scope, decl_bindings, context);
	};

	for (size_t i = 0; i < statements.size(); i++) {
		auto result = evaluate_statement_with_bindings(statements[i], bindings, context);
		if (result.success()) {
			// A return statement was executed.  Run scope destructors before
			// propagating the return value up through the call stack.
			auto dtor_result = run_scope_destructors_if_needed();
			if (!dtor_result.success() && !isStatementExecutedWithoutReturn(dtor_result))
				return dtor_result;
			return result;
		}
		if (isBreakExecuted(result) || isContinueExecuted(result)) {
			auto dtor_result = run_scope_destructors_if_needed();
			if (!dtor_result.success() && !isStatementExecutedWithoutReturn(dtor_result))
				return dtor_result;
			return result;
		}
		if (!isStatementExecutedWithoutReturn(result)) {
			auto dtor_result = run_scope_destructors_if_needed();
			if (!dtor_result.success() && !isStatementExecutedWithoutReturn(dtor_result))
				return dtor_result;
			return result;
		}
	}

	// Block fell off the end without a return statement.  Run scope destructors
	// before returning the "no return" sentinel to the caller.
	{
		auto dtor_result = run_scope_destructors_if_needed();
		if (!dtor_result.success() && !isStatementExecutedWithoutReturn(dtor_result))
			return dtor_result;
	}

	return EvalResult::error(std::string(no_return_error));
}

EvalResult Evaluator::evaluate_statement_with_bindings(
	const ASTNode& stmt_node,
	std::unordered_map<std::string_view, EvalResult>& bindings,
	EvaluationContext& context) {

	// Check if it's a return statement
	if (stmt_node.is<ReturnStatementNode>()) {
		const ReturnStatementNode& ret_stmt = stmt_node.as<ReturnStatementNode>();
		const auto& return_expr = ret_stmt.expression();

		if (!return_expr.has_value()) {
			return EvalResult::error(std::string(kReturnStatementNoExpression));
		}

		// Handle brace-init return: return {x, y, ...} in a struct-returning function.
		// evaluate_expression_with_bindings only accepts ExpressionNode; bypass it here.
		if (return_expr.value().is<InitializerListNode>() && context.return_type_info) {
			const StructTypeInfo* si = context.return_type_info->getStructInfo();
			if (si) {
				const InitializerListNode& init_list = return_expr.value().as<InitializerListNode>();
				TypeIndex return_type_index{};
				for (size_t i = 1; i < getTypeInfoCount(); ++i) {
					if (&getTypeInfo(TypeIndex{i}) == context.return_type_info) {
						return_type_index = TypeIndex{i};
						break;
					}
				}

				if (si->hasUserDeclaredConstructor()) {
					ChunkedVector<ASTNode> ctor_args;
					for (const auto& arg : init_list.initializers()) {
						ctor_args.push_back(arg);
					}
					const bool skip_implicit_constructors = init_list.initializers().empty();

					auto ctor_result = try_materialize_struct_from_ctor_args(
						si,
						return_type_index,
						ctor_args,
						context,
						skip_implicit_constructors,
						&bindings,
						nullptr,
						false);
					if (ctor_result.has_value()) {
						return *ctor_result;
					}

					return EvalResult::error(
						"No matching constructor for '" +
						std::string(StringTable::getStringView(si->getName())) +
						"' with " + std::to_string(init_list.size()) +
						" argument(s) in constexpr evaluation",
						EvalErrorType::NotConstantExpression,
						DiagnosticId::ConstantExpressionNoMatchingConstructor);
				}

				EvalResult result = EvalResult::from_int(0LL); // struct result; value is a placeholder
				result.object_type_index = return_type_index;
				// Use bind_members_from_initializer_list so that nested InitializerListNodes
				// (e.g., return {{1,2,3,4}} for an array member) are handled correctly.
				const AggregateInitialization::BasePartition partition = partitionConstexprAggregateBases(*si, init_list, context);
				auto bind_result = bind_members_from_initializer_list(
					si,
					init_list,
					result.object_member_bindings,
					context,
					&bindings,
					partition);
				if (!bind_result.success()) {
					return bind_result;
				}
				return result;
			}
		}

		return evaluate_expression_with_bindings(return_expr.value(), bindings, context);
	}

	// Handle variable declarations
	if (stmt_node.is<VariableDeclarationNode>()) {
		const VariableDeclarationNode& var_decl = stmt_node.as<VariableDeclarationNode>();
		const DeclarationNode& decl = var_decl.declaration_node().as<DeclarationNode>();
		std::string_view var_name = decl.identifier_token().value();
		auto& declaration_bindings = context.resolve_declaration_bindings(bindings);

		// Register this declaration with the current block scope tracker so it
		// can be cleaned up (or the shadowed outer value restored) on block exit.
		if (context.current_scope) {
			context.current_scope->on_declare(var_name, declaration_bindings);
		}

		// Helper: store a value into declaration_bindings[var_name] and register it
		// for destructor invocation on scope exit if it is a struct with a destructor.
		// Returns the "Statement executed (not a return)" sentinel on success.
		auto store_var = [&](EvalResult&& val) -> EvalResult {
			if (context.current_scope && val.object_type_index.is_valid()) {
				if (const TypeInfo* ti = tryGetTypeInfo(val.object_type_index)) {
					if (const StructTypeInfo* si = ti->getStructInfo()) {
						if (si->findDestructor())
							context.current_scope->destructor_entries.push_back({var_name, val.object_type_index});
					}
				}
			}
			declaration_bindings[var_name] = std::move(val);
			return EvalResult::error(std::string(kStatementExecutedWithoutReturn));
		};

		// Evaluate the initializer if present
		if (var_decl.initializer().has_value()) {
			const ASTNode& init_expr = var_decl.initializer().value();

			if (extract_lambda_from_initializer(var_decl.initializer())) {
				EvalResult callable_result = EvalResult::from_callable(var_decl);
				const LambdaExpressionNode* lambda = extract_lambda_from_initializer(var_decl.initializer());
				if (lambda) {
					std::unordered_map<std::string_view, EvalResult> merged_outer_bindings;
					const std::unordered_map<std::string_view, EvalResult>* capture_bindings = &bindings;
					if (context.local_bindings) {
						merged_outer_bindings = bindings;
						for (const auto& [name, value] : *context.local_bindings) {
							merged_outer_bindings[name] = value;
						}
						capture_bindings = &merged_outer_bindings;
					}
					auto capture_result = evaluate_lambda_captures(lambda->captures(), callable_result.callable_bindings, context, capture_bindings);
					if (!capture_result.success()) {
						return capture_result;
					}
				}
				return store_var(std::move(callable_result));
			}

			const TypeSpecifierNode& decl_type_spec = decl.type_specifier_node();
			if (decl_type_spec.reference_qualifier() != ReferenceQualifier::None) {
				std::string_view alias_target_name = getIdentifierNameFromAstNode(init_expr);
				if (init_expr.is<ExpressionNode>()) {
					const ExpressionNode& init_expression = init_expr.as<ExpressionNode>();
					if (const auto* member_access = std::get_if<MemberAccessNode>(&init_expression)) {
						if (const IdentifierNode* object_id = tryGetIdentifier(member_access->object())) {
							if (object_id->name() == "this" && !member_access->is_arrow()) {
								alias_target_name = member_access->member_name();
							}
						}
						if (alias_target_name.empty()) {
							alias_target_name = member_access->member_name();
						}
					}
				}

				if (!alias_target_name.empty()) {
					const EvalResult* alias_target = nullptr;
					if (context.local_bindings) {
						auto local_it = context.local_bindings->find(alias_target_name);
						if (local_it != context.local_bindings->end()) {
							alias_target = &local_it->second;
						}
					}
					if (!alias_target) {
						auto decl_it = declaration_bindings.find(alias_target_name);
						if (decl_it != declaration_bindings.end()) {
							alias_target = &decl_it->second;
						}
					}
					if (!alias_target) {
						auto outer_it = bindings.find(alias_target_name);
						if (outer_it != bindings.end()) {
							alias_target = &outer_it->second;
						}
					}
					if (!alias_target && context.struct_info) {
						auto emplace_result = declaration_bindings.emplace(alias_target_name, EvalResult::indeterminate());
						alias_target = &emplace_result.first->second;
					}
					if (alias_target) {
						EvalResult reference_alias = EvalResult::from_pointer(alias_target_name);
						reference_alias.pointer_value_snapshot = {*alias_target};
						maybe_set_binding_result_exact_type(reference_alias, decl, &init_expr, context);
						return store_var(std::move(reference_alias));
					}
				}
			}

			// Handle InitializerListNode initializers that the parser preserves for arrays
			// and aggregate/object brace-init. Scalar brace-init (e.g. int x{5} / int x = {5})
			// is normalized by parse_brace_initializer() into the contained expression and
			// should not reach this branch as an InitializerListNode.
			if (init_expr.is<InitializerListNode>()) {
				const InitializerListNode& init_list = init_expr.as<InitializerListNode>();
				if (decl.is_array()) {
					const TypeSpecifierNode& type_spec = decl.type_specifier_node();
					// Use the spec-aware overload so multi-dimensional arrays (e.g., int[2][3])
					// are materialized with correct inner dimensions and proper zero-padding.
					auto array_result = materialize_array_value_with_spec(type_spec, init_list, context, &bindings);
					if (!array_result.success()) {
						return array_result;
					}
					maybe_set_binding_result_exact_type(array_result, decl, &init_expr, context);
					return store_var(std::move(array_result));
				}

				{
					const TypeSpecifierNode& type_spec = decl.type_specifier_node();
					if (is_struct_type(type_spec.category())) {
						const TypeInfo* type_info = tryGetTypeInfo(type_spec.type_index());
						if (const StructTypeInfo* struct_info = type_info ? type_info->getStructInfo() : nullptr) {
							// C++ copy-list-initialization shortcut:
							//   T dst{src};
							// where src already evaluates to T.
							// Preserve the fully-materialized member bindings by reusing the
							// evaluated source object directly instead of forcing aggregate-member
							// binding (which is for {member1, member2, ...} forms).
							// Keep this before constructor/aggregate materialization so implicit
							// copy paths do not drop nested binding metadata.
							if (const ASTNode* single_initializer =
									tryGetSingleExpressionInitializer(init_list.initializers())) {
								EvalResult single_result = evaluate_expression_with_bindings(*single_initializer, bindings, context);
								if (!single_result.success()) {
									return single_result;
								}
								if (canReuseConstexprSameTypeObjectValue(single_result, type_spec.type_index())) {
									maybe_set_binding_result_exact_type(single_result, decl, &init_expr, context);
									apply_uint_init_narrowing(single_result);
									return store_var(std::move(single_result));
								}
							}
							// Block-scope `Type o(a, b)` is parsed as InitializerListNode{a, b}.
							// Prefer a matching user-defined constructor over aggregate init.
							// FlashCpp generates implicit default/copy constructors for every struct,
							// so we check for non-implicit constructors to identify user-defined ones.
							bool has_user_declared_ctor = struct_info->hasUserDeclaredConstructor();
							if (has_user_declared_ctor) {
								ChunkedVector<ASTNode> ctor_args;
								for (const auto& arg : init_list.initializers()) {
									ctor_args.push_back(arg);
								}
								const bool skip_implicit_constructors =
									has_user_declared_ctor && init_list.initializers().empty();
								auto ctor_result = try_materialize_struct_from_ctor_args(
									struct_info,
									type_spec.type_index(),
									ctor_args,
									context,
									skip_implicit_constructors,
									&bindings,
									nullptr,
									false);
								if (ctor_result.has_value()) {
									if (!ctor_result->success()) {
										return *ctor_result;
									}
									maybe_set_binding_result_exact_type(*ctor_result, decl, &init_expr, context);
									apply_uint_init_narrowing(*ctor_result);
									return store_var(std::move(*ctor_result));
								}
								// No matching constructor found for a type with user-defined
								// constructors: report a clear diagnostic instead of silently
								// trying aggregate initialization, which would produce a confusing
								// error or silently incorrect binding.
								// Per C++20, a type with user-defined constructors is not an
								// aggregate, so aggregate init is ill-formed regardless of
								// whether the init list is empty or not.
								return EvalResult::error(
									"No matching constructor for '" +
									std::string(StringTable::getStringView(struct_info->getName())) +
									"' with " + std::to_string(init_list.size()) +
									" argument(s) in constexpr evaluation",
									EvalErrorType::NotConstantExpression,
									DiagnosticId::ConstantExpressionNoMatchingConstructor);
							}
							auto object_result = materialize_aggregate_object_value(struct_info, type_spec.type_index(), init_list, context, &bindings);
							if (!object_result.success()) {
								return object_result;
							}
							maybe_set_binding_result_exact_type(object_result, decl, &init_expr, context);
							apply_uint_init_narrowing(object_result);
							return store_var(std::move(object_result));
						}
					}
				}
			}

			const ConstructorCallNode* ctor_call = nullptr;
			if (init_expr.is<ConstructorCallNode>()) {
				ctor_call = &init_expr.as<ConstructorCallNode>();
			} else if (init_expr.is<ExpressionNode>()) {
				const ExpressionNode& expr = init_expr.as<ExpressionNode>();
				if (const auto* constructor_call = std::get_if<ConstructorCallNode>(&expr)) {
					ctor_call = constructor_call;
				}
			}

			if (ctor_call) {
				const TypeSpecifierNode& type_spec = decl.type_specifier_node();
				if (is_struct_type(type_spec.category())) {
					auto object_result = materialize_constructor_object_value(*ctor_call, context, &bindings);
					if (!object_result.success()) {
						return object_result;
					}
					maybe_set_binding_result_exact_type(object_result, decl, &init_expr, context);
					apply_uint_init_narrowing(object_result);
					return store_var(std::move(object_result));
				}
			}

			// Regular expression initializer
			auto init_result = evaluate_expression_with_bindings(init_expr, bindings, context);
			if (!init_result.success()) {
				return init_result;
			}

			maybe_set_binding_result_exact_type(init_result, decl, &init_expr, context);
			// C++ array-to-pointer decay for local declarations like:
			//   T* p = arr;
			// When the initializer evaluates to an array value, materialize a pointer
			// to the array origin so later pointer operations/member access work.
			if (auto decayed_ptr = try_decay_array_initializer_to_pointer(init_result, init_expr, decl_type_spec, var_name)) {
				init_result = std::move(*decayed_ptr);
				if (!init_result.success()) {
					return init_result;
				}
				maybe_set_binding_result_exact_type(init_result, decl, &init_expr, context);
			}
			apply_uint_init_narrowing(init_result);

			// Add to bindings
			return store_var(std::move(init_result));
		}

		// Uninitialized variable — check if it's a struct/class type requiring default construction
		const TypeSpecifierNode& type_spec = decl.type_specifier_node();
		if (is_struct_type(type_spec.category())) {
			const TypeInfo* type_info = tryGetTypeInfo(type_spec.type_index());
			if (type_info && type_info->getStructInfo()) {
				EvalResult default_result = make_local_default_init(type_spec, context);
				if (!default_result.success()) {
					return default_result;
				}
				return store_var(std::move(default_result));
			}
		}

		EvalResult default_result = make_local_default_init(type_spec, context);
		if (!default_result.success()) {
			return default_result;
		}
		return store_var(std::move(default_result));
	}

	// Handle for loops (C++14 constexpr)
	if (stmt_node.is<ForStatementNode>()) {
		const ForStatementNode& for_stmt = stmt_node.as<ForStatementNode>();

		// The for-loop init variable (e.g. `int i = 0`) is scoped to the entire
		// loop (init + condition + body + update), not to the outer block.
		// The guard automatically cleans it up when the for-loop exits.
		BlockScopeGuard loop_guard(context.resolve_declaration_bindings(bindings), context.current_scope);

		// Execute init statement if present
		if (for_stmt.has_init()) {
			auto init_result = evaluate_statement_with_bindings(for_stmt.get_init_statement().value(), bindings, context);
			if (!isStatementExecutedWithoutReturn(init_result)) {
				return init_result;
			}
		}

		// Loop until condition is false
		while (true) {
			// Check complexity limit
			if (++context.step_count > context.max_steps) {
				return EvalResult::error("Constexpr evaluation exceeded complexity limit in for loop");
			}

			// Evaluate condition if present
			if (for_stmt.has_condition()) {
				auto cond_result = evaluate_expression_with_bindings(for_stmt.get_condition().value(), bindings, context);
				if (!cond_result.success()) {
					return cond_result;
				}
				if (!cond_result.as_bool()) {
					break; // Exit loop when condition is false
				}
			}

			auto body_result = evaluate_statement_with_bindings(for_stmt.get_body_statement(), bindings, context);
			if (body_result.success()) {
				return body_result;
			}
			if (isBreakExecuted(body_result)) {
				break; // break statement exits the loop
			}
			if (isContinueExecuted(body_result)) {
				// continue: skip to update expression, then next iteration
			} else if (!isStatementExecutedWithoutReturn(body_result)) {
				return body_result;
			}

			// Execute update expression if present
			if (for_stmt.has_update()) {
				evaluate_expression_with_bindings(for_stmt.get_update_expression().value(), bindings, context);
			}
		}

		return EvalResult::error("Statement executed (not a return)");
	}

	// Handle while loops (C++14 constexpr)
	if (stmt_node.is<WhileStatementNode>()) {
		const WhileStatementNode& while_stmt = stmt_node.as<WhileStatementNode>();

		while (true) {
			// Check complexity limit
			if (++context.step_count > context.max_steps) {
				return EvalResult::error("Constexpr evaluation exceeded complexity limit in while loop");
			}

			// Evaluate condition
			auto cond_result = evaluate_expression_with_bindings(while_stmt.get_condition(), bindings, context);
			if (!cond_result.success()) {
				return cond_result;
			}
			if (!cond_result.as_bool()) {
				break; // Exit loop when condition is false
			}

			auto body_result = evaluate_statement_with_bindings(while_stmt.get_body_statement(), bindings, context);
			if (body_result.success()) {
				return body_result;
			}
			if (isBreakExecuted(body_result)) {
				break; // break statement exits the loop
			}
			if (isContinueExecuted(body_result)) {
				continue; // continue: go to next iteration
			}
			if (!isStatementExecutedWithoutReturn(body_result)) {
				return body_result;
			}
		}

		return EvalResult::error("Statement executed (not a return)");
	}

	// Handle if statements (C++14 constexpr)
	if (stmt_node.is<IfStatementNode>()) {
		const IfStatementNode& if_stmt = stmt_node.as<IfStatementNode>();

		// The if-init variable (C++17: `if (int x = foo(); x > 0)`) is scoped to
		// the entire if statement (condition + then + else), not to the outer block.
		// Only create the scope guard when there is actually an init statement,
		// since the vast majority of if-statements have no C++17 init-statement
		// and the guard would just add overhead (default-constructing a
		// BlockScopeTracker with its std::vector and std::unordered_map).
		std::optional<BlockScopeGuard> if_guard;
		if (if_stmt.has_init()) {
			if_guard.emplace(context.resolve_declaration_bindings(bindings), context.current_scope);
			auto init_result = evaluate_statement_with_bindings(if_stmt.get_init_statement().value(), bindings, context);
			if (!isStatementExecutedWithoutReturn(init_result)) {
				return init_result;
			}
		}

		// Evaluate condition
		auto cond_result = evaluate_expression_with_bindings(if_stmt.get_condition(), bindings, context);
		if (!cond_result.success()) {
			return cond_result;
		}

		// Execute then or else branch.
		// Both success() and non-trivial errors propagate; only
		// kStatementExecutedWithoutReturn is silently absorbed (the if
		// statement itself "executed without a return").
		if (cond_result.as_bool()) {
			auto then_result = evaluate_statement_with_bindings(if_stmt.get_then_statement(), bindings, context);
			if (then_result.success() || !isStatementExecutedWithoutReturn(then_result)) {
				return then_result;
			}
		} else if (if_stmt.has_else()) {
			// Fix dangling reference warning by storing the value first
			std::optional<ASTNode> else_stmt_opt = if_stmt.get_else_statement();
			if (else_stmt_opt.has_value()) {
				auto else_result = evaluate_statement_with_bindings(*else_stmt_opt, bindings, context);
				if (else_result.success() || !isStatementExecutedWithoutReturn(else_result)) {
					return else_result;
				}
			}
		}

		return EvalResult::error("Statement executed (not a return)");
	}

	// Handle expression statements (assignments, increments, etc.)
	if (stmt_node.is<ExpressionNode>()) {
		// Evaluate the expression (which may have side effects like assignments)
		auto result = evaluate_expression_with_bindings(stmt_node, bindings, context);
		// Propagate evaluation errors (e.g., failed assignment RHS).
		// Successful results are discarded — expression statements don't produce
		// return values for the caller; only the side effects (bindings mutations) matter.
		if (!result.success()) {
			return result;
		}
		return EvalResult::error("Statement executed (not a return)");
	}

	// Handle block statements (nested blocks)
	if (stmt_node.is<BlockNode>()) {
		const BlockNode& block = stmt_node.as<BlockNode>();
		// Comma-separated declaration lists (int a = 7, b = 13;) are parsed
		// into a synthetic BlockNode with is_synthetic_decl_list() == true.
		// They must be evaluated in the CURRENT scope — do not create a child
		// scope, because the variables need to remain visible after the block.
		if (block.is_synthetic_decl_list()) {
			for (const auto& sub_stmt : block.get_statements()) {
				auto result = evaluate_statement_with_bindings(sub_stmt, bindings, context);
				if (!isStatementExecutedWithoutReturn(result)) {
					return result;
				}
			}
			return EvalResult::error(std::string(kStatementExecutedWithoutReturn));
		}
		return evaluate_block_with_bindings(
			stmt_node,
			bindings,
			context,
			"Constexpr block is not a block",
			kStatementExecutedWithoutReturn);
	}

	// Handle break statements
	if (stmt_node.is<BreakStatementNode>()) {
		return EvalResult::error(std::string(kBreakExecuted));
	}

	// Handle continue statements
	if (stmt_node.is<ContinueStatementNode>()) {
		return EvalResult::error(std::string(kContinueExecuted));
	}

	// Handle range-based for loops over arrays and objects with begin()/end() (C++11/C++14 constexpr)
	if (stmt_node.is<RangedForStatementNode>()) {
		const RangedForStatementNode& ranged_for = stmt_node.as<RangedForStatementNode>();

		// The loop variable and any C++20 init variable are scoped to the
		// range-for loop, not to the surrounding block.
		// The guard automatically cleans them up on any exit path.
		auto& range_decl_bindings = context.resolve_declaration_bindings(bindings);
		BlockScopeGuard loop_guard(range_decl_bindings, context.current_scope);

		// Execute optional init statement (C++20 feature)
		if (ranged_for.has_init_statement()) {
			auto init_result = evaluate_statement_with_bindings(*ranged_for.get_init_statement(), bindings, context);
			if (!isStatementExecutedWithoutReturn(init_result)) {
				return init_result;
			}
		}

		// Evaluate the range expression
		auto range_result = evaluate_expression_with_bindings(ranged_for.get_range_expression(), bindings, context);
		if (!range_result.success()) {
			return range_result;
		}

		// Get the loop variable name from the declaration
		const ASTNode& loop_var_decl_node = ranged_for.get_loop_variable_decl();
		std::string_view loop_var_name;
		if (loop_var_decl_node.is<VariableDeclarationNode>()) {
			const VariableDeclarationNode& var_decl = loop_var_decl_node.as<VariableDeclarationNode>();
			if (var_decl.declaration_node().is<DeclarationNode>()) {
				loop_var_name = var_decl.declaration_node().as<DeclarationNode>().identifier_token().value();
			}
		}
		if (loop_var_name.empty()) {
			return EvalResult::error("Range-based for: could not determine loop variable name");
		}

		// Register the loop variable with the scope guard so it is cleaned up
		// when the loop ends (also handles the shadowing case if the outer scope
		// already has a variable with the same name).
		loop_guard.scope.on_declare(loop_var_name, range_decl_bindings);

		// Helper lambda: execute the loop body with loop_var bound to element, handle break/continue.
		auto run_body = [&](const EvalResult& element) -> std::pair<bool, EvalResult> {
			// Returns {should_stop, result}: should_stop=true means exit the loop (return/break).
			if (++context.step_count > context.max_steps)
				return {true, EvalResult::error("Constexpr evaluation exceeded complexity limit in range-based for loop")};
			range_decl_bindings[loop_var_name] = element;
			auto body_result = evaluate_statement_with_bindings(ranged_for.get_body_statement(), range_decl_bindings, context);
			if (body_result.success())
				return {true, body_result}; // return statement
			if (isBreakExecuted(body_result))
				return {true, EvalResult::error(std::string(kStatementExecutedWithoutReturn))};
			if (isContinueExecuted(body_result))
				return {false, {}}; // continue: advance to next
			if (!isStatementExecutedWithoutReturn(body_result))
				return {true, body_result}; // error
			return {false, {}}; // normal body execution — continue loop
		};

		// --- Case 1: range is a plain array (existing behaviour) ---
		if (range_result.is_array) {
			for (const EvalResult& element : range_result.array_elements) {
				auto [stop, result] = run_body(element);
				if (stop)
					return result;
			}
			return EvalResult::error(std::string(kStatementExecutedWithoutReturn));
		}

		// --- Case 2: range is an object — try begin()/end() member functions ---
		if (range_result.object_type_index.is_valid()) {
			// Call begin() on the range object.
			auto begin_result = call_constexpr_member_fn_on_object(range_result, "begin", context);
			if (!begin_result.success()) {
				return EvalResult::error("Range-based for: failed to call begin() on range object: " + begin_result.error_message);
			}

			// Sub-case A: begin() returned an array — iterate over all its elements.
			if (begin_result.is_array) {
				// Default count is the full array size; end() may narrow it with a pointer offset.
				size_t end_count = begin_result.array_elements.size();
				auto end_result = call_constexpr_member_fn_on_object(range_result, "end", context);
				if (end_result.success() && end_result.pointer_to_var.isValid() &&
					end_result.pointer_offset >= 0 &&
					static_cast<size_t>(end_result.pointer_offset) <= begin_result.array_elements.size()) {
					// end() returned a pointer into the same array — honour its offset as count.
					// (begin() returned the whole array starting from element 0, so the count is end_offset.)
					end_count = static_cast<size_t>(end_result.pointer_offset);
				}
				for (size_t i = 0; i < end_count; i++) {
					auto [stop, result] = run_body(begin_result.array_elements[i]);
					if (stop)
						return result;
				}
				return EvalResult::error(std::string(kStatementExecutedWithoutReturn));
			}

			// Sub-case B: begin() returned a pointer — call end() and iterate by pointer offsets.
			if (begin_result.pointer_to_var.isValid()) {
				auto end_result = call_constexpr_member_fn_on_object(range_result, "end", context);
				if (!end_result.success() || !end_result.pointer_to_var.isValid()) {
					return EvalResult::error("Range-based for: begin() returned a pointer but end() did not return a valid pointer");
				}
				if (begin_result.pointer_to_var != end_result.pointer_to_var) {
					return EvalResult::error("Range-based for: begin() and end() point to different variables");
				}
				int64_t begin_off = begin_result.pointer_offset;
				int64_t end_off = end_result.pointer_offset;
				if (begin_off < 0 || end_off < begin_off) {
					return EvalResult::error("Range-based for: invalid begin/end pointer offsets");
				}
				// Resolve the backing array from the object's member bindings or outer bindings.
				std::string_view arr_name = StringTable::getStringView(begin_result.pointer_to_var);
				const EvalResult* arr_ptr = nullptr;
				{
					auto it = range_result.object_member_bindings.find(arr_name);
					if (it != range_result.object_member_bindings.end() && it->second.is_array) {
						arr_ptr = &it->second;
					}
				}
				if (!arr_ptr) {
					auto it = bindings.find(arr_name);
					if (it != bindings.end() && it->second.is_array) {
						arr_ptr = &it->second;
					}
				}
				const auto* pointer_snapshot = [&]() -> const std::vector<EvalResult>* {
					if (!begin_result.pointer_value_snapshot.empty()) {
						return &begin_result.pointer_value_snapshot;
					}
					if (!end_result.pointer_value_snapshot.empty()) {
						return &end_result.pointer_value_snapshot;
					}
					return nullptr;
				}();
				if (!arr_ptr && !pointer_snapshot) {
					return EvalResult::error("Range-based for: could not find backing array '" + std::string(arr_name) + "' for begin()/end() iteration");
				}
				assert(arr_ptr || pointer_snapshot);

				const size_t element_count = arr_ptr
					? arr_ptr->array_elements.size()
					: pointer_snapshot->size();
				if (end_off > static_cast<int64_t>(element_count)) {
					return EvalResult::error("Range-based for: end() offset exceeds array size");
				}
				for (int64_t i = begin_off; i < end_off; i++) {
					const EvalResult& element = arr_ptr
						? arr_ptr->array_elements[static_cast<size_t>(i)]
						: (*pointer_snapshot)[static_cast<size_t>(i)];
					auto [stop, result] = run_body(element);
					if (stop)
						return result;
				}
				return EvalResult::error(std::string(kStatementExecutedWithoutReturn));
			}

			return EvalResult::error("Range-based for: begin() returned neither array nor pointer; begin()/end() iteration requires constexpr begin() to return a member array or pointer");
		}

		return EvalResult::error("Range-based for: range expression is not an array or iterable object in constexpr context");
	}

	// Handle switch statements (C++14 constexpr)
	if (stmt_node.is<SwitchStatementNode>()) {
		const SwitchStatementNode& switch_stmt = stmt_node.as<SwitchStatementNode>();

		// Evaluate the switch condition
		auto cond_result = evaluate_expression_with_bindings(switch_stmt.get_condition(), bindings, context);
		if (!cond_result.success()) {
			return cond_result;
		}

		// Get the switch body (must be a BlockNode)
		const ASTNode& body_node = switch_stmt.get_body();
		if (!body_node.is<BlockNode>()) {
			return EvalResult::error("Switch body is not a block");
		}
		const BlockNode& body = body_node.as<BlockNode>();
		const auto& stmts = body.get_statements();
		const size_t num_stmts = stmts.size();

		// First pass: find the matching case index (or default index)
		size_t start_index = num_stmts; // No match found yet
		size_t default_index = num_stmts; // No default found yet

		auto to_long_long = [](const EvalResult& r) -> long long {
			return std::visit([](auto v) -> long long { return static_cast<long long>(v); }, r.value);
		};

		for (size_t i = 0; i < num_stmts; i++) {
			const ASTNode& s = stmts[i];
			if (s.is<CaseLabelNode>()) {
				const CaseLabelNode& case_node = s.as<CaseLabelNode>();
				auto case_val = evaluate_expression_with_bindings(case_node.get_case_value(), bindings, context);
				if (!case_val.success()) {
					return case_val;
				}
				// Compare condition with case value
				if (to_long_long(cond_result) == to_long_long(case_val) && start_index == num_stmts) {
					start_index = i;
				}
			} else if (s.is<DefaultLabelNode>()) {
				default_index = i;
			}
		}

		// If no case matched, use default (or skip if no default)
		if (start_index == num_stmts) {
			start_index = default_index;
		}

		if (start_index == num_stmts) {
			// No matching case or default — switch does nothing
			return EvalResult::error(std::string(kStatementExecutedWithoutReturn));
		}

		// Second pass: execute statements starting from the matching case
		for (size_t i = start_index; i < num_stmts; i++) {
			const ASTNode& s = stmts[i];
			ASTNode block_to_exec;
			if (s.is<CaseLabelNode>()) {
				const CaseLabelNode& case_node = s.as<CaseLabelNode>();
				if (!case_node.has_statement()) {
					continue; // Empty case label — fall through to next
				}
				block_to_exec = *case_node.get_statement();
			} else if (s.is<DefaultLabelNode>()) {
				const DefaultLabelNode& default_node = s.as<DefaultLabelNode>();
				if (!default_node.has_statement()) {
					continue; // Empty default label — fall through
				}
				block_to_exec = *default_node.get_statement();
			} else {
				// Standalone statement in switch body (e.g. between case labels in a flat-body switch)
				block_to_exec = s;
			}

			// Execute the block of statements for this case/default.
			// The parser normally wraps case bodies in a BlockNode, but
			// handle bare statements (e.g. a single ReturnStatementNode)
			// gracefully in case the AST representation ever changes.
			EvalResult block_result = block_to_exec.is<BlockNode>()
										  ? evaluate_block_with_bindings(
												block_to_exec,
												bindings,
												context,
												"Switch case body is not a block",
												kStatementExecutedWithoutReturn)
										  : evaluate_statement_with_bindings(block_to_exec, bindings, context);

			if (block_result.success()) {
				return block_result; // Propagate return value
			}
			if (isBreakExecuted(block_result)) {
				return EvalResult::error(std::string(kStatementExecutedWithoutReturn)); // break exits switch
			}
			if (!isStatementExecutedWithoutReturn(block_result)) {
				return block_result; // Propagate other errors
			}
			// Fall through to next case
		}

		return EvalResult::error(std::string(kStatementExecutedWithoutReturn));
	}

	// Handle try/catch statements (C++20 constexpr) [stmt.try]
	// Per C++20 [stmt.try]: try/catch blocks are permitted in constexpr functions.
	// The catch handler can never be entered during constant evaluation since throw
	// is rejected ([expr.const]/p5); evaluate only the try block and ignore catch clauses.
	if (stmt_node.is<TryStatementNode>()) {
		const TryStatementNode& try_stmt = stmt_node.as<TryStatementNode>();
		return evaluate_block_with_bindings(
			try_stmt.try_block(),
			bindings,
			context,
			"Constexpr try block is not a block",
			kStatementExecutedWithoutReturn);
	}

	return EvalResult::error("Unsupported statement type in constexpr function");
}

// Overload for mutable bindings (used in statements with side effects like assignments)

// Phase C: Extract scalar values from pre-packed constant bytes.
// For struct types, builds an EvalResult with object_member_bindings.
// For scalar types, returns a single scalar value.
EvalResult Evaluator::materializeFromConstantBytes(
	std::span<const char> bytes,
	TypeIndex type_index) {
	return materializeFromConstantBytes(bytes, type_index, {});
}

EvalResult Evaluator::materializeFromConstantBytes(
	std::span<const char> bytes,
	TypeIndex type_index,
	std::span<const size_t> array_dimensions) {
/* extractScalar removed: use local extractLeafScalar inside materializeLeaf for leaf byte extraction. */

	auto getElementByteSize = [](TypeIndex current_type_index) -> size_t {
		if (const TypeInfo* type_info = tryGetTypeInfo(current_type_index)) {
			SizeInBytes size = type_info->sizeInBytes();
			if (size.is_set())
				return toSizeT(size);
		}

		return static_cast<size_t>(get_type_size_bits(current_type_index.category()) / 8);
	};

	auto materializeLeaf = [&](std::span<const char> leaf_bytes) -> EvalResult {
		auto extractLeafScalar = [&leaf_bytes](size_t offset, size_t size, TypeCategory cat, const StructMember* bitfield) -> EvalResult {
			if (offset + size > leaf_bytes.size()) {
				return EvalResult::error("NormalizedInitializer: offset out of range");
			}
			unsigned long long raw = 0;
			for (size_t i = 0; i < size && i < 8; ++i) {
				raw |= static_cast<unsigned long long>(static_cast<unsigned char>(leaf_bytes[offset + i])) << (i * 8);
			}
			if (bitfield != nullptr && bitfield->bitfield_width.has_value()) {
				const size_t width = *bitfield->bitfield_width;
				if (width == 0 || width > 64 || bitfield->bitfield_bit_offset + width > size * 8) {
					return EvalResult::error("NormalizedInitializer: invalid bit-field range");
				}
				raw >>= bitfield->bitfield_bit_offset;
				raw = static_cast<unsigned long long>(
					normalizeStructuralBitfieldScalar(*bitfield, static_cast<int64_t>(raw)));
			}
			if (cat == TypeCategory::Float) {
				float f;
				uint32_t bits = static_cast<uint32_t>(raw);
				std::memcpy(&f, &bits, sizeof(float));
				return EvalResult::from_double(static_cast<double>(f));
			}
			if (cat == TypeCategory::Double || cat == TypeCategory::LongDouble) {
				double d;
				std::memcpy(&d, &raw, sizeof(double));
				return EvalResult::from_double(d);
			}
			if (cat == TypeCategory::Bool) {
				return EvalResult::from_bool(raw != 0);
			}
			if (is_signed_integer_type(cat)) {
				int bit_count = static_cast<int>(size * 8);
				long long signed_val = static_cast<long long>(raw);
				if (bit_count < 64 && (raw & (1ULL << (bit_count - 1)))) {
					signed_val |= ~((1LL << bit_count) - 1);
				}
				return EvalResult::from_int(signed_val);
			}
			return EvalResult::from_uint(raw);
		};

		if (is_struct_type(type_index.category())) {
			const StructTypeInfo* si = tryGetStructTypeInfo(type_index);
			if (!si) {
				return EvalResult::error("NormalizedInitializer: struct info not found");
			}
			EvalResult result = EvalResult::from_int(0);
			result.object_type_index = type_index;
			for (const auto& member : si->members) {
				if (member.isUnnamedOrZeroWidthBitfield() || member.is_array || is_struct_type(member.memberType())) {
					continue;
				}
				std::string_view member_name = StringTable::getStringView(member.getName());
				result.object_member_bindings[member_name] =
					extractLeafScalar(member.offset, member.size, member.memberType(), &member);
			}
			return result;
		}

		return extractLeafScalar(0, leaf_bytes.size(), type_index.category(), nullptr);
	};

	if (!array_dimensions.empty()) {
		const size_t element_size = getElementByteSize(type_index);
		if (element_size == 0) {
			return EvalResult::error("NormalizedInitializer: array element size is zero");
		}

		auto materializeArray =
			[&](const auto& self, size_t dim_index, size_t offset) -> EvalResult {
			EvalResult result = EvalResult::from_int(0);
			result.is_array = true;

			const size_t current_dim = array_dimensions[dim_index];
			result.array_elements.reserve(current_dim);

			size_t subobject_size = element_size;
			for (size_t next_dim = dim_index + 1; next_dim < array_dimensions.size(); ++next_dim) {
				subobject_size *= array_dimensions[next_dim];
			}

			std::vector<int64_t> array_values;
			bool all_scalar_elements = true;
			for (size_t i = 0; i < current_dim; ++i) {
				EvalResult element_result;
				size_t element_offset = offset + i * subobject_size;
				if (dim_index + 1 == array_dimensions.size()) {
					if (element_offset + element_size > bytes.size()) {
						return EvalResult::error("NormalizedInitializer: array element offset out of range");
					}

					std::vector<char> element_bytes(
						bytes.begin() + static_cast<std::ptrdiff_t>(element_offset),
						bytes.begin() + static_cast<std::ptrdiff_t>(element_offset + element_size));
					element_result = materializeLeaf(element_bytes);
				} else {
					element_result = self(self, dim_index + 1, element_offset);
				}

				if (!element_result.success()) {
					return element_result;
				}

				if (element_result.object_type_index.is_valid() || element_result.is_array ||
					element_result.callable_var_decl != nullptr || element_result.callable_lambda != nullptr) {
					all_scalar_elements = false;
				} else if (std::get_if<double>(&element_result.value) == nullptr) {
					array_values.push_back(element_result.as_int());
				}

				result.array_elements.push_back(std::move(element_result));
			}

			if (all_scalar_elements) {
				result.array_values = std::move(array_values);
			}

			return result;
		};

		return materializeArray(materializeArray, 0, 0);
	}

	return materializeLeaf(bytes);
}

} // namespace ConstExpr
